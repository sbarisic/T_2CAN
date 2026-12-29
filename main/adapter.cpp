#include "system.hpp"
#include "adapter.hpp"
#include "ble.h"
#include "lwip/sockets.h"
#include "nvs.h"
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
Time expires = 0;
nvs_handle_t store;
bool bootEnabled = false;
std::atomic<bool> listening{}, advertising{}, tcpClient{};
std::atomic<unsigned> transactions{};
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
    void reset() {
        parser = Elm{};
        idle = device.now() + 90000000;
    }
    bool process(SourceImpl &src, int fd, uint32_t ble, uint8_t *bytes, int n) {
        idle = device.now() + 90000000;
        for (int i = 0; i < n; ++i) {
            if (!parser.feed(bytes[i]))
                continue;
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
            if (ble) {
                if (!obd_ble_write(ble, parser.output, parser.size))
                    return false;
            } else if (!sendTcp(fd, parser.output, parser.size))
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
                    tcp->reset();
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
        }
        if (src.settings.ble) {
            uint32_t session = obd_ble_session();
            if (session != previous) {
                radio->reset();
                previous = session;
            }
            if (session) {
                advertising = false;
                int n = obd_ble_read(session, bytes);
                if (n > 0)
                    busy = true;
                if ((n > 0 && !radio->process(src, -1, session, bytes, n)) || now >= radio->idle)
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
    if (f.key.bus == cache.bus && openNow())
        cache.receive(f);
}
void adapterGap(int bus) {
    cache.gap(bus);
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
        if (o.mode != ElmMode::Virtual &&
            (!flag(b, "allowPhysical") || !device.enabled(o.bus) || cfg.bitrate[o.bus] != 500000))
            return error("physical queries require explicit permission and an active 500 kbit/s bus");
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
void setupAdapter() {
    Options saved;
    size_t len = sizeof saved;
    if (nvs_open_from_partition("gwcfg", "device", NVS_READWRITE, &store) == ESP_OK &&
        nvs_get_blob(store, "elm1", &saved, &len) == ESP_OK && len == sizeof saved && saved.persist &&
        valid(saved)) {
        bootEnabled = true;
        apply(saved, true);
    }
    if (!obd_ble_init())
        ESP_LOGE("OBD", "BLE unavailable");
    ESP_ERROR_CHECK(xTaskCreate(worker, "elm", 16384, nullptr, 5, nullptr) == pdPASS ? ESP_OK : ESP_FAIL);
}
