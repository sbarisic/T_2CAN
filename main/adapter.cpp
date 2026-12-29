#include "system.hpp"
#include "adapter.hpp"
#include "ble.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include <algorithm>
#include <cerrno>

namespace {
constexpr int port = 35000;
struct Options {
    uint16_t base = 0x600, ttl = 250;
    uint8_t bus = 0, version = 3, wifi = 1, ble = 1, dbc = 0, lua = 0, persist = 0;
    ElmMode mode = ElmMode::Virtual;
};
Options options;
Emu cache;
unsigned generation = 1;
constexpr unsigned monitorDepth = 512;
Frame *monitorFrames;
uint32_t monitorHead = 0, monitorGaps = 0;
nvs_handle_t store;
struct ProtocolMemory {
    uint8_t value = 0, stored = 0;
    Time due = 0;
    void change(int v) {
        if (value != v) {
            value = v;
            due = device.now() + 5000000;
        }
    }
    void flush(const char *key) {
        if (value == stored || !store || device.now() < due)
            return;
        if (nvs_set_u8(store, key, value) == ESP_OK && nvs_commit(store) == ESP_OK)
            stored = value;
        due = device.now() + 60000000;
    }
};
ProtocolMemory protocols[2];
Time expires = 0;

bool bootEnabled = false;
std::atomic<bool> listening{}, advertising{}, tcpClient{};
std::atomic<unsigned> transactions{};
// Only the adapter task publishes records. The HTTPS handler copies one at a
// time so JSON encoding never blocks the radio or CAN dispatcher.
constexpr unsigned logDepth = 128;
struct Record {
    Time at, elapsed;
    unsigned session, length, rxSize, adaptive, wait;
    bool ble, sent, allowLong;
    uint8_t rx[128];
    char tx[sizeof(Elm::output)];
};
Record *records;
std::recursive_mutex traceMutex;
unsigned traceHead = 0, traceId = 0, connectionId = 0;
bool valid(const Options &o) {
    return o.bus < 2 && o.base <= 0x7f8 && o.ttl && o.ttl <= 60000 && (o.version == 2 || o.version == 3) &&
           (o.ble || o.wifi) && o.ble <= 1 && o.wifi <= 1 && o.persist <= 1 && o.dbc <= 1 && o.lua <= 1 &&
           (!o.persist || (o.mode == ElmMode::Virtual && !o.lua));
}
void apply(const Options &o, bool enabled) {
    Guard g(core);
    options = o;
    cache = {};
    if (enabled) {
        cache.bus = o.bus;
        cache.v3 = o.version == 3;
        cache.dbc = o.dbc;
        cache.ttl = Time(o.ttl) * 1000;
        cache.base = o.base;
    }
    expires = !enabled ? 0 : o.persist ? INT64_MAX : device.now() + 3600000000LL;
    ++generation;
}
bool openNow() {
    return serviceReady && !pausedForUpdate && !restartPending && expires > device.now();
}
struct SourceImpl : ElmSource {
    unsigned epoch = 0;
    Options settings;
    int radio = 0;
    int rate() const override { return cfg.bitrate[settings.bus]; }
    bool silent() const override { return cfg.listen[settings.bus]; }
    bool counters(int &tx, int &rx) override { return canCounters(settings.bus, tx, rx); }
    int recall() const override { return protocols[radio].value; }
    void remember(int value) override { protocols[radio].change(value); }
    bool custom(uint16_t did, uint16_t &out) override {
        if (!settings.lua)
            return false;
        Guard g(control);
        return live && adapterAllowed(epoch) && live->readDid(did, out);
    }
    void query(Elm &elm, const uint8_t *request, int n) override {
        physicalQuery(elm, settings.bus, request, n, epoch);
    }
};
int listenTcp() {
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0)
        return -1;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(port);
    if (bind(s, (sockaddr *)&local, sizeof local) || listen(s, 1) || fcntl(s, F_SETFL, O_NONBLOCK) < 0) {
        close(s);
        return -1;
    }
    return s;
}
bool sendTcp(int fd, const char *p, int n) {
    while (n) {
        int sent = send(fd, p, n, 0);
        if (sent <= 0)
            return false;
        p += sent;
        n -= sent;
    }
    return true;
}
struct Session {
    Elm parser;
    Time idle = 0;
    unsigned id = 0, received = 0;
    uint8_t raw[128]{};
    void log(Time at, bool ble, bool sent) {
        if (records) {
            Guard g(traceMutex);
            auto &r = records[traceHead++ % logDepth];
            r.at = at;
            r.elapsed = device.now() - at;
            r.session = id;
            r.ble = ble;
            r.sent = sent;
            r.rxSize = received;
            r.length = parser.size;
            r.adaptive = parser.settings.adaptive;
            r.wait = parser.settings.waitMs();
            r.allowLong = parser.settings.allowLong;
            memcpy(r.rx, raw, std::min<size_t>(received, sizeof raw));
            memcpy(r.tx, parser.output, parser.size + 1);
        }
        received = 0;
    }
    uint32_t cursor = 0, gaps = 0;
    bool send(int fd, uint32_t ble) {
        return !parser.size || (ble ? obd_ble_write(ble, parser.output, parser.size)
                                    : sendTcp(fd, parser.output, parser.size));
    }
    // Drain bounded batches to keep stop commands and the other radio responsive.
    bool stream(SourceImpl &src, int fd, uint32_t ble, bool &busy) {
        if (!parser.monitoring)
            return true;
        parser.size = 0;
        parser.output[0] = 0;
        for (int i = 0; i < 32; ++i) {
            Frame f;
            {
                Guard g(core);
                if (!adapterAllowed(src.epoch))
                    return false;
                if (gaps != monitorGaps || monitorHead - cursor > monitorDepth) {
                    parser.stopMonitor(true);
                    break;
                }
                if (cursor == monitorHead)
                    break;
                f = monitorFrames[cursor++ % monitorDepth];
            }
            parser.monitorFrame(f);
            if (parser.size >= (ble ? 120U : 900U))
                break;
        }
        idle = device.now() + 90000000;
        if (!parser.size)
            return true;
        busy = true;
        const bool ok = send(fd, ble);
        if (!parser.monitoring)
            log(device.now(), ble != 0, ok);
        return ok;
    }
    void reset(SourceImpl &src, bool ble) {
        src.radio = ble;
        received = 0;
        id = ++connectionId;
        parser.reset(src);
        idle = device.now() + 90000000;
    }
    bool process(SourceImpl &src, int fd, uint32_t ble, uint8_t *bytes, int n) {
        idle = device.now() + 90000000;
        src.radio = ble != 0;
        for (int i = 0; i < n; ++i) {
            if (parser.monitoring) {
                if (parser.skipLf && bytes[i] == '\n') {
                    parser.skipLf = false;
                    continue;
                }
                const Time at = device.now();
                raw[0] = bytes[i];
                received = 1;
                parser.settings.activity = at;
                parser.stopMonitor();
                bool ok = send(fd, ble);
                log(at, ble != 0, ok);
                if (!ok)
                    return false;
                continue;
            }
            if (received < sizeof raw)
                raw[received] = bytes[i];
            if (received != UINT_MAX)
                ++received;
            if (!parser.feed(bytes[i]))
                continue;
            const Time at = device.now();
            Emu copy;
            {
                Guard g(core);
                if (!adapterAllowed(src.epoch))
                    return false;
                copy = cache;
            }
            parser.execute(src, copy, device.now(), src.settings.mode);
            if (!adapterAllowed(src.epoch))
                return false;
            transactions++;
            if (parser.monitoring) {
                Guard g(core);
                cursor = monitorHead;
                gaps = monitorGaps;
            }
            const bool sent = send(fd, ble);
            log(at, ble != 0, sent);
            if (!sent)
                return false;
        }
        return true;
    }
};
void worker(void *) {
    // Large, persistent response buffers live off the small task stack.
    auto tcp = std::make_unique<Session>();
    auto radio = std::make_unique<Session>();
    SourceImpl src;
    int listener = -1, client = -1;
    uint32_t previous = 0;
    bool running = false;
    Time nextTry = 0;
    auto disconnect = [&]() {
        if (client >= 0)
            close(client);
        client = -1;
        tcpClient = false;
    };
    for (;;) {
        unsigned epoch;
        bool on;
        {
            Guard g(core);
            epoch = generation;
            on = openNow();
            if (epoch != src.epoch)
                src.settings = options;
        }
        if (epoch != src.epoch || on != running) {
            disconnect();
            if (listener >= 0)
                close(listener);
            listener = -1;
            listening = false;
            advertising = obd_ble_advertise(false);
            if (obd_ble_session())
                obd_ble_drop();
            previous = 0;
            src.epoch = epoch;
            running = on;
            nextTry = 0;
        }
        protocols[0].flush("elmTcp");
        protocols[1].flush("elmBle");
        if (!on) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        Time now = device.now();
        if (src.settings.wifi && listener < 0 && now >= nextTry) {
            listener = listenTcp();
            listening = listener >= 0;
            nextTry = now + 2000000;
        }
        if (listener >= 0) {
            int fd = accept(listener, nullptr, nullptr);
            if (fd >= 0) {
                if (client >= 0)
                    close(fd);
                else {
                    timeval t{0, 300000};
                    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
                    int yes = 1;
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
                    client = fd;
                    tcpClient = true;
                    tcp->reset(src, false);
                }
            }
        }
        uint8_t bytes[256];
        bool busy = false;
        if (client >= 0) {
            int n = recv(client, bytes, sizeof bytes, MSG_DONTWAIT);
            if (n > 0) {
                busy = true;
                if (!tcp->process(src, client, 0, bytes, n))
                    disconnect();
            } else if (!n || (errno != EWOULDBLOCK && errno != EAGAIN) || now >= tcp->idle)
                disconnect();
            if (client >= 0 && !tcp->stream(src, client, 0, busy))
                disconnect();
        }
        if (src.settings.ble) {
            uint32_t session = obd_ble_session();
            if (session != previous) {
                radio->reset(src, true);
                previous = session;
            }
            if (session) {
                advertising = false;
                int n = obd_ble_read(session, bytes);
                if (n > 0)
                    busy = true;
                if ((n > 0 && !radio->process(src, -1, session, bytes, n)) || now >= radio->idle ||
                    !radio->stream(src, -1, session, busy))
                    obd_ble_drop();
            } else
                advertising = obd_ble_advertise(true);
        }
        vTaskDelay(pdMS_TO_TICKS(busy ? 1 : (client >= 0 || previous) ? 5 : 40));
    }
}
} // namespace
bool adapterAllowed(unsigned epoch) {
    Guard g(core);
    return epoch == generation && openNow();
}
void adapterRx(const Frame &f) {
    if (f.key.bus == cache.bus && openNow()) {
        cache.receive(f);
        monitorFrames[monitorHead++ % monitorDepth] = f;
    }
}
void adapterGap(int bus) {
    cache.gap(bus);
    if (bus == cache.bus)
        ++monitorGaps;
}
bool configureAdapter(cJSON *b, const char *&err) {
    Options o;
    auto error = [&](const char *why) {
        err = why;
        return false;
    };
    if (!cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(b, "enabled")))
        return error("enabled is required");
    bool enabled = flag(b, "enabled");
    if (enabled) {
        const char *mode = str(b, "mode", "virtual");
        if (!strcmp(mode, "physical"))
            o.mode = ElmMode::Physical;
        else if (!strcmp(mode, "hybrid"))
            o.mode = ElmMode::Hybrid;
        else if (strcmp(mode, "virtual"))
            return error("invalid ELM mode");
        auto integer = [&](const char *key, int low, int high, auto &dest) {
            auto *v = cJSON_GetObjectItemCaseSensitive(b, key);
            if (!v)
                return true;
            if (!cJSON_IsNumber(v) || !(v->valuedouble >= low && v->valuedouble <= high) ||
                v->valuedouble != v->valueint)
                return false;
            dest = v->valueint;
            return true;
        };
        if (!integer("bus", 0, 1, o.bus) || !integer("base", 0, 0x7f8, o.base) ||
            !integer("ttl", 1, 60000, o.ttl) || !integer("version", 2, 3, o.version))
            return error("invalid EMU configuration");
        for (auto key : {"wifi", "ble", "dbc", "lua", "persist", "allowPhysical"}) {
            auto v = cJSON_GetObjectItemCaseSensitive(b, key);
            if (v && !cJSON_IsBool(v))
                return error("expected boolean option");
        }
        o.wifi = flag(b, "wifi", true);
        o.ble = flag(b, "ble", true);
        o.dbc = flag(b, "dbc");
        o.lua = flag(b, "lua");
        o.persist = flag(b, "persist");
        if (!valid(o))
            return error("select Wi-Fi or BLE, automatic startup requires native virtual mode");
        if (o.ble && !obd_ble_ready())
            return error("BLE is not ready");
        if (o.mode != ElmMode::Virtual && (!flag(b, "allowPhysical") || !device.enabled(o.bus) ||
                                           (cfg.bitrate[o.bus] != 500000 && cfg.bitrate[o.bus] != 250000)))
            return error("physical queries require explicit permission and an active 250 or 500 kbit/s bus");
    }
    if (o.persist || bootEnabled) {
        if (!store || nvs_set_blob(store, "elm1", &o, sizeof o) != ESP_OK || nvs_commit(store) != ESP_OK)
            return error("could not save adapter settings");
        bootEnabled = o.persist;
    }
    apply(o, enabled);
    return true;
}
cJSON *adapterStatus() {
    Options o;
    bool on;
    int remaining;
    {
        Guard g(core);
        o = options;
        on = openNow();
        remaining = on && !o.persist ? int((expires - device.now() + 999999) / 1000000) : 0;
    }
    auto s = cJSON_CreateObject();
    cJSON_AddBoolToObject(s, "enabled", on);
    cJSON_AddStringToObject(s, "mode",
                            o.mode == ElmMode::Virtual  ? "virtual"
                            : o.mode == ElmMode::Hybrid ? "hybrid"
                                                        : "physical");
    cJSON_AddNumberToObject(s, "bus", o.bus);
    cJSON_AddNumberToObject(s, "base", o.base);
    cJSON_AddNumberToObject(s, "version", o.version);
    cJSON_AddNumberToObject(s, "ttl", o.ttl);
    cJSON_AddBoolToObject(s, "wifi", o.wifi);
    cJSON_AddBoolToObject(s, "ble", o.ble);
    cJSON_AddBoolToObject(s, "persist", o.persist);
    cJSON_AddBoolToObject(s, "lua", o.lua);
    cJSON_AddBoolToObject(s, "dbc", o.dbc);
    cJSON_AddNumberToObject(s, "remaining", remaining);
    cJSON_AddNumberToObject(s, "commands", transactions.load());
    cJSON_AddBoolToObject(s, "listening", listening.load());
    cJSON_AddBoolToObject(s, "tcpClient", tcpClient.load());
    cJSON_AddBoolToObject(s, "bleReady", obd_ble_ready());
    cJSON_AddBoolToObject(s, "advertising", advertising.load());
    cJSON_AddBoolToObject(s, "bleClient", obd_ble_session() != 0);
    cJSON_AddBoolToObject(s, "bleSubscribed", obd_ble_subscribed());
    return s;
}
cJSON *adapterLog(cJSON *b, const char *&err) {
    auto clear = cJSON_GetObjectItemCaseSensitive(b, "clear");
    auto cursor = cJSON_GetObjectItemCaseSensitive(b, "cursor");
    auto epoch = cJSON_GetObjectItemCaseSensitive(b, "epoch");
    if (!records || (clear && !cJSON_IsBool(clear)) ||
        (cursor && (!cJSON_IsNumber(cursor) || cursor->valuedouble < 0 || cursor->valuedouble > UINT_MAX ||
                    cursor->valuedouble != unsigned(cursor->valuedouble))) ||
        (epoch && !cJSON_IsNumber(epoch))) {
        err = records ? "invalid ELM log options" : "ELM log unavailable";
        return nullptr;
    }
    unsigned next = cursor ? unsigned(cursor->valuedouble) : 0, end, generationId, lost = 0;
    {
        Guard g(traceMutex);
        if (cJSON_IsTrue(clear)) {
            traceHead = 0;
            ++traceId;
        }
        generationId = traceId;
        end = traceHead;
        if ((epoch && epoch->valuedouble != traceId) || next > end)
            next = 0;
        if (end - next > logDepth) {
            lost = end - next - logDepth;
            next = end - logDepth;
        }
    }
    auto out = cJSON_CreateObject();
    auto rows = cJSON_AddArrayToObject(out, "rows");
    unsigned bytes = 0;
    for (unsigned count = 0; next < end && count < 64 && bytes < 12000; ++count) {
        Record r;
        {
            Guard g(traceMutex);
            if (generationId != traceId || traceHead - next > logDepth)
                break;
            r = records[next % logDepth];
        }
        auto item = cJSON_CreateObject();
        cJSON_AddItemToArray(rows, item);
        cJSON_AddNumberToObject(item, "seq", ++next);
        cJSON_AddNumberToObject(item, "session", r.session);
        cJSON_AddStringToObject(item, "transport", r.ble ? "BLE" : "TCP");
        cJSON_AddNumberToObject(item, "atUs", r.at);
        cJSON_AddNumberToObject(item, "elapsedUs", r.elapsed);
        cJSON_AddBoolToObject(item, "sent", r.sent);
        cJSON_AddNumberToObject(item, "adaptive", r.adaptive);
        cJSON_AddNumberToObject(item, "waitMs", r.wait);
        cJSON_AddBoolToObject(item, "allowLong", r.allowLong);
        // Hex keeps even invalid UTF-8, NULs and CR/LF boundaries unambiguous.
        char hexRx[2 * sizeof r.rx + 1];
        hex(r.rx, std::min<size_t>(sizeof r.rx, r.rxSize), hexRx);
        cJSON_AddStringToObject(item, "rxHex", hexRx);
        cJSON_AddNumberToObject(item, "rxBytes", r.rxSize);
        cJSON_AddStringToObject(item, "tx", r.tx);
        bytes += strlen(hexRx) + r.length;
    }
    cJSON_AddNumberToObject(out, "epoch", generationId);
    cJSON_AddNumberToObject(out, "cursor", next);
    cJSON_AddNumberToObject(out, "head", end);
    cJSON_AddNumberToObject(out, "lost", lost);
    return out;
}
void setupAdapter() {
    monitorFrames = new Frame[monitorDepth];
    traceId = esp_random();
    records = static_cast<Record *>(
        heap_caps_calloc(logDepth, sizeof(Record), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    Options saved;
    size_t len = sizeof saved;
    if (nvs_open_from_partition("gwcfg", "device", NVS_READWRITE, &store) == ESP_OK &&
        nvs_get_blob(store, "elm1", &saved, &len) == ESP_OK && len == sizeof saved && saved.persist &&
        valid(saved)) {
        bootEnabled = true;
        apply(saved, true);
    }
    if (store)
        for (int i = 0; i < 2; ++i) {
            uint8_t value = 0;
            if (nvs_get_u8(store, i ? "elmBle" : "elmTcp", &value) == ESP_OK)
                protocols[i].value = protocols[i].stored = value;
        }
    if (!obd_ble_init())
        ESP_LOGE("OBD", "BLE unavailable");
    ESP_ERROR_CHECK(xTaskCreate(worker, "elm", 16384, nullptr, 5, nullptr) == pdPASS ? ESP_OK : ESP_FAIL);
}
