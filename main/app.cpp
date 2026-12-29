#include "system.hpp"
#include "adapter.hpp"

#include <algorithm>
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include <unistd.h>
#include "esp_system.h"
#include "esp_psram.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "psa/crypto.h"

Device device;
std::atomic<bool> restartPending{};
namespace {
constexpr unsigned depth = 1024;
Entry *history;
std::recursive_mutex journal;
uint32_t head = 0, nextCommand = 0;
TaskHandle_t dispatcher, worker;
unsigned queuePeak = 0;
struct External : Sink {
    Transport tp{*this};
    ElmExchange phone;
    bool owns(Key k) const { return tp.owns(k) || phone.owns(k); }
    struct Result {
        uint32_t cmd;
        Key rx;
        char error[32];
        int n;
        uint8_t data[MaxPdu];
    } results[12]{};
    unsigned index = 0;
    bool output(Frame &f) override { return device.transmit(f, Source::Api); }
    void diagnostic(Link &l, const char *error, int n) override {
        Result &r = results[index++ % 12];
        r.cmd = l.command;
        r.rx = l.rx;
        r.n = n;
        if (n)
            memcpy(r.data, l.buf, n);
        snprintf(r.error, sizeof r.error, "%s", error ? error : "");
        char note[96];
        snprintf(note, sizeof note, "command %lu, %d bytes %s", (unsigned long)r.cmd, n, r.error);
        device.log(Source::Api, "isotp", note);
    }
};
External *external;
void dispatch(void *) {
    Time retry[2]{}, tick = 0, discardThrough[2]{};
    for (;;) {
        Frame frame;
        bool has = xQueueReceive(input, &frame, 1);
        unsigned batch = 0;
        do {
            Guard guard(core);
            auto now = device.now();
            queuePeak = std::max(queuePeak, unsigned(uxQueueMessagesWaiting(input)) + unsigned(has));
            if (has && !pausedForUpdate)
                captureRx(frame);
            auto gaps = gapMask.exchange(0);
            for (int i = 0; i < 2; i++) {
                if (gaps & (1U << i)) {
                    captureGap(i);
                    adapterGap(i);
                    if (live)
                        live->gap(i);
                    if (preview)
                        preview->gap(i);
                    external->tp.gap(i);
                    if (external->phone.active && external->phone.bus == i)
                        external->phone.failed = true;
                    discardThrough[i] = device.now();
                    device.log(Source::Active, "gap", i ? "CAN B" : "CAN A");
                }
                if (!status[i].ready && status[i].busOff && now >= retry[i]) {
                    recoverBoard(i);
                    retry[i] = now + 2000000;
                }
            }
            if (has && !pausedForUpdate && frame.at > discardThrough[frame.key.bus]) {
                device.log(Source::Active, "rx", "", &frame);
                adapterRx(frame);
                external->tp.receive(frame);
                external->phone.receive(frame);
                if (live)
                    live->receive(frame);
                if (preview)
                    preview->receive(frame);
            }
            if (now >= tick) {
                external->tp.tick(now);
                if (external->phone.active)
                    external->phone.tick(now, device);
                if (live)
                    live->tick(now);
                if (preview)
                    preview->tick(now);
                tick = now + 500;
            }
        } while (++batch < 96 && (has = xQueueReceive(input, &frame, 0)));
        if (batch >= 96)
            vTaskDelay(1);
    }
}
void scripts(void *) {
    for (;;) {
        lifecycle();
        vTaskDelay(1);
    }
}
void restartLater(void *) {
    vTaskDelay(1200);
    esp_restart();
}
bool settings(cJSON *b) {
    Config n = cfg;
    int a = val(b, "rateA", cfg.bitrate[0]), z = val(b, "rateB", cfg.bitrate[1]);
    int policy = val(b, "policy", cfg.policy), retries = val(b, "retries", cfg.retries),
        delay = val(b, "delay", cfg.delay);
    if (!validRate(0, a) || !validRate(1, z) || policy < 0 || policy > 2 || retries < 0 || retries > 10 ||
        delay < 1 || delay > 3600)
        return false;
    n.policy = policy;
    n.retries = retries;
    n.delay = delay;
    n.bitrate[0] = a;
    n.bitrate[1] = z;
    n.listen[0] = flag(b, "listenA", cfg.listen[0]);
    n.listen[1] = flag(b, "listenB", cfg.listen[1]);
    n.external = flag(b, "external", cfg.external);
    const char *ssid = str(b, "ssid", cfg.ssid), *pass = str(b, "pass", nullptr);
    if (strlen(ssid) > 32 || (pass && strlen(pass) > 63))
        return false;
    if (strcmp(ssid, n.ssid) && !pass)
        n.pass[0] = 0;
    strcpy(n.ssid, ssid);
    if (pass)
        strcpy(n.pass, pass);
    if (!storeConfig(n))
        return false;
    restartPending = true;
    if (xTaskCreate(restartLater, "reboot", 3072, nullptr, 4, nullptr) == pdPASS)
        return true;
    restartPending = false;
    return false;
}
void usb(void *) {
    usb_serial_jtag_driver_config_t options = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&options));
    usb_serial_jtag_vfs_use_driver();
    char line[256];
    size_t n = 0;
    for (;;) {
        char ch;
        while (usb_serial_jtag_read_bytes(&ch, 1, 1) == 1) {
            if (ch != '\r' && ch != '\n') {
                if (n < sizeof(line) - 1)
                    line[n++] = ch;
                continue;
            }
            if (!n)
                continue;
            line[n] = 0;
            n = 0;
            Guard guard(control);
            if (!strcmp(line, "setup")) {
                printf("T2CAN setup key %s\n", cfg.setup);
            } else if (!strcmp(line, "fingerprint")) {
                printf("TLS SHA256 %s\n", tlsFingerprint);
            } else if (!strncmp(line, "join ", 5) && !cfg.verifier[0] && !pausedForUpdate) {
                cJSON *body = cJSON_Parse(line + 5);
                cJSON *b = cJSON_CreateObject();
                bool ok = false;
                if (body && *str(body, "ssid")) {
                    cJSON_AddStringToObject(b, "ssid", str(body, "ssid"));
                    cJSON_AddStringToObject(b, "pass", str(body, "pass"));
                    ok = settings(b);
                }
                cJSON_Delete(b);
                cJSON_Delete(body);
                printf("T2CAN join %s\n", ok ? "stored" : "invalid");
            } else if (!strcmp(line, "health")) {
                printf("T2CAN A=%d B=%d Lua=%d memory=%lu\n", int(status[0].ready), int(status[1].ready),
                       live != nullptr, (unsigned long)esp_get_free_heap_size());
            }
            fflush(stdout);
            memset(line, 0, sizeof line);
        }
        vTaskDelay(10);
    }
}
} // namespace
void physicalQuery(Elm &elm, uint8_t bus, const uint8_t *request, int n, unsigned generation) {
    auto &phone = external->phone;
    const auto &s = elm.settings;
    const Key target{uint32_t(s.tx), bus, s.extended()};
    auto busy = [](Key k) { return external->owns(k) || (live && live->owns(k)); };
    uint32_t cmd;
    {
        Guard g(core);
        if (!adapterAllowed(generation) || !device.enabled(bus) || int(cfg.bitrate[bus]) != s.rate() ||
            busy(target)) {
            elm.canError = true;
            return;
        }
        // Reserve response pairs before sending, including dynamically discovered 29-bit ECUs.
        for (int ecu = 0; ecu < (s.extended() ? 256 : 8); ++ecu) {
            if (s.tx != s.functionalId() && s.directedEcu() != ecu)
                continue;
            if (busy({uint32_t(s.directedId(ecu)), bus, s.extended()}) ||
                busy({uint32_t(s.replyId(ecu)), bus, s.extended()})) {
                elm.canError = true;
                return;
            }
        }
        if ((s.fcMode & 7) == 1 && busy({uint32_t(s.fcHeader), bus, s.extended()})) {
            elm.canError = true;
            return;
        }
        cmd = ++nextCommand;
        trackElmTx(bus, cmd, s.confirm);
        if (!phone.begin(elm, bus, request, n, cmd, device.now(), device)) {
            trackElmTx(bus, 0, false);
            elm.canError = true;
            return;
        }
    }
    for (;;) {
        vTaskDelay(1);
        Guard g(core);
        if (!adapterAllowed(generation) || !device.enabled(bus)) {
            phone.active = false;
            phone.failed = true;
        }
        int state = elmTxState(bus, cmd);
        if (s.confirm && (state < 0 || (state == 0 && device.now() > phone.hardStop))) {
            phone.failed = true;
            phone.active = false;
        }
        if (!phone.active && (!s.confirm || state != 0 || phone.failed)) {
            trackElmTx(bus, 0, false);
            break;
        }
    }
    phone.finish(elm);
}
bool Device::reserved(Key k) const {
    return external->owns(k);
}
void clearDiagnostics() {
    if (external->phone.active) {
        external->phone.active = false;
        external->phone.failed = true;
    }
    for (auto &l : external->tp.links)
        if (l.used)
            external->tp.finish(l, "cancelled");
}
const char *str(cJSON *o, const char *key, const char *def) {
    auto p = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(p) ? p->valuestring : def;
}
int val(cJSON *o, const char *key, int def) {
    auto p = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(p) && p->valuedouble == p->valueint ? p->valueint : def;
}
bool flag(cJSON *o, const char *key, bool def) {
    auto p = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsBool(p) ? bool(cJSON_IsTrue(p)) : def;
}
void Device::log(Source s, const char *kind, const char *msg, const Frame *f) {
    Guard guard(journal);
    auto &e = history[head++ % depth];
    e.at = now();
    e.src = s;
    e.frame = f;
    if (f)
        e.f = *f;
    snprintf(e.kind, sizeof e.kind, "%s", kind);
    snprintf(e.msg, sizeof e.msg, "%.111s", msg);
}
uint32_t logHead() {
    Guard g(journal);
    return head;
}
cJSON *snapshot(uint32_t &cursor, int bus, int id, int limit) {
    auto *o = cJSON_CreateObject();
    auto *events = cJSON_AddArrayToObject(o, "events");
    uint32_t dropped = 0, end = logHead();
    while (cursor != end && limit > 0) {
        Entry e;
        {
            Guard g(journal);
            if (head - cursor > depth) {
                dropped += head - cursor - depth;
                cursor = head - depth;
                end = head;
            }
            e = history[cursor++ % depth];
        }
        if (e.frame && ((bus >= 0 && e.f.key.bus != bus) || (id >= 0 && e.f.key.id != uint32_t(id))))
            continue;
        cJSON *row = cJSON_CreateObject();
        cJSON_AddItemToArray(events, row);
        limit--;
        cJSON_AddNumberToObject(row, "seq", cursor);
        cJSON_AddNumberToObject(row, "us", e.at);
        cJSON_AddStringToObject(row, "kind", e.kind);
        cJSON_AddStringToObject(row, "source",
                                e.src == Source::Active ? "active"
                                : e.src == Source::Api  ? "api"
                                                        : "preview");
        if (*e.msg)
            cJSON_AddStringToObject(row, "message", e.msg);
        if (e.frame) {
            char h[17];
            hex(e.f.data, e.f.rtr ? 0 : e.f.len, h);
            cJSON_AddNumberToObject(row, "bus", e.f.key.bus);
            cJSON_AddNumberToObject(row, "id", e.f.key.id);
            cJSON_AddBoolToObject(row, "ext", e.f.key.ext);
            cJSON_AddBoolToObject(row, "rtr", e.f.rtr);
            cJSON_AddNumberToObject(row, "dlc", e.f.len);
            cJSON_AddStringToObject(row, "data", h);
            cJSON_AddNumberToObject(row, "command", e.f.command);
            cJSON_AddNumberToObject(row, "frame_us", e.f.at);
            cJSON_AddNumberToObject(row, "bus_seq", e.f.seq);
        }
    }
    cJSON_AddNumberToObject(o, "cursor", cursor);
    cJSON_AddNumberToObject(o, "lost", dropped);
    return o;
}
cJSON *api(const char *action, cJSON *body, const char *&err) {
    auto is = [&](const char *s) { return !strcmp(action, s); };
    auto error = [&](const char *msg) -> cJSON * {
        err = msg;
        return nullptr;
    };
    if (is("elm-log"))
        return adapterLog(body, err);
    if (is("elm-sensors")) {
        extern const char sensors[] asm("_binary_emu_black_csv_start");
        return cJSON_CreateString(sensors);
    }
    if (is("elm")) {
        if (!configureAdapter(body, err))
            return nullptr;
        return adapterStatus();
    }
    if (is("events")) {
        uint32_t cursor = val(body, "cursor", 0);
        if (cursor > logHead())
            cursor = logHead();
        return snapshot(cursor, val(body, "bus"), val(body, "id"), 64);
    }
    if (is("status")) {
        auto *o = projects(action, body, err);
        cJSON_AddStringToObject(o, "ssid", cfg.ssid);
        cJSON_AddNumberToObject(o, "uptime", device.now() / 1000000);
        cJSON_AddNumberToObject(o, "heap", esp_get_free_heap_size());
        cJSON_AddNumberToObject(o, "internal",
                                heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        cJSON_AddNumberToObject(o, "policy", cfg.policy);
        cJSON_AddNumberToObject(o, "can_stack_free_min", uxTaskGetStackHighWaterMark(dispatcher));
        cJSON_AddNumberToObject(o, "lua_stack_free_min", uxTaskGetStackHighWaterMark(worker));
        cJSON_AddNumberToObject(o, "heap_free_min", esp_get_minimum_free_heap_size());
        {
            Guard g(core);
            cJSON_AddNumberToObject(o, "queue_peak", queuePeak);
        }
        cJSON_AddNumberToObject(o, "retries", cfg.retries);
        cJSON_AddNumberToObject(o, "delay", cfg.delay);
        captureStatus(o);
        cJSON_AddItemToObject(o, "elm", adapterStatus());
        cJSON_AddBoolToObject(o, "external", cfg.external);
        auto *b = cJSON_AddArrayToObject(o, "buses");
        for (int i = 0; i < 2; i++) {
            auto *p = cJSON_CreateObject();
            cJSON_AddItemToArray(b, p);
            auto &s = status[i];
            cJSON_AddBoolToObject(p, "ready", s.ready);
            cJSON_AddBoolToObject(p, "listen", cfg.listen[i]);
            cJSON_AddNumberToObject(p, "rate", cfg.bitrate[i]);
            cJSON_AddNumberToObject(p, "rx", s.rx);
            cJSON_AddNumberToObject(p, "tx", s.tx);
            cJSON_AddNumberToObject(p, "errors", s.error);
            cJSON_AddNumberToObject(p, "lost", s.lost);
            cJSON_AddNumberToObject(p, "overruns", s.overflow);
            cJSON_AddNumberToObject(p, "bus_off", s.busOff);
        }
        return o;
    }
    if (is("settings"))
        return settings(body) ? cJSON_CreateTrue() : error("invalid settings or flash failure");
    if (is("invoke")) {
        Guard g(control);
        char result[512];
        if (!live || !live->invoke(str(body, "name"), str(body, "arg"), result, sizeof result))
            return error("export unavailable");
        return cJSON_CreateString(result);
    }
    if (is("result")) {
        int command = val(body, "command");
        if (command <= 0)
            return error("invalid command");
        External::Result result{};
        {
            Guard g(core);
            for (auto &r : external->results)
                if (r.cmd == command)
                    result = r;
        }
        if (!result.cmd)
            return error("pending or unknown");
        char h[MaxPdu * 2 + 1];
        hex(result.data, result.n, h);
        auto o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "data", h);
        cJSON_AddStringToObject(o, "error", result.error);
        cJSON_AddNumberToObject(o, "id", result.rx.id);
        return o;
    }
    if (is("functional")) {
        // A single functional request can start one transfer per physical responder.
        int b = val(body, "bus"), id = val(body, "id", 0x7df), n = 0;
        Key target{uint32_t(id), uint8_t(b), flag(body, "ext", id > 2047)};
        auto list = cJSON_GetObjectItemCaseSensitive(body, "responders");
        int count = cJSON_GetArraySize(list);
        Frame f{};
        f.key = target;
        f.len = 8;
        if (b < 0 || b > 1 || !target.valid() || !cJSON_IsArray(list) || count < 1 || count > MaxLinks ||
            !parseHex(str(body, "data", nullptr), f.data + 1, 7, n) || n == 0)
            return error("expected one to eight physical pairs and a single-frame request");
        f.data[0] = n;
        Guard g(core);
        auto &tp = external->tp;
        auto taken = [&](Key k) { return k == target || external->owns(k) || (live && live->owns(k)); };
        if (!device.enabled(b))
            return error("bus offline or listen-only");
        if (external->owns(target) || (live && live->owns(target)))
            return error("functional ID already owned");
        Link *pairs[MaxLinks]{};
        auto abort = [&]() {
            for (auto l : pairs)
                if (l)
                    l->used = false;
        };
        int i = 0;
        for (auto pair = list->child; pair; pair = pair->next) {
            int tx = val(pair, "tx"), rx = val(pair, "rx");
            Key a{uint32_t(rx), uint8_t(b), flag(pair, "rx_ext", rx > 2047)};
            Key z{uint32_t(tx), uint8_t(b), flag(pair, "ext", tx > 2047)};
            if (taken(a) || taken(z) || !(pairs[i] = tp.add(a, z, 0))) {
                abort();
                return error("invalid, duplicate or busy responder");
            }
            i++;
        }
        f.at = device.now();
        f.command = nextCommand + 1;
        if (!device.transmit(f, Source::Api)) {
            abort();
            return error("transmitter busy");
        }
        auto o = cJSON_CreateObject();
        auto commands = cJSON_AddArrayToObject(o, "commands");
        for (int j = 0; j < count; j++) {
            auto l = pairs[j];
            l->once = true;
            l->command = ++nextCommand;
            l->awaiting = true;
            l->deadline = f.at + l->timeout;
            cJSON_AddItemToArray(commands, cJSON_CreateNumber(l->command));
        }
        return o;
    }
    if (is("send") || is("request")) {
        int b = val(body, "bus"), id = val(body, "id"), len;
        Key k{uint32_t(id), uint8_t(b), flag(body, "ext", id > 2047)};
        uint8_t bytes[MaxPdu];
        if (b < 0 || b > 1 || !k.valid() ||
            !parseHex(str(body, "data", nullptr), bytes, is("send") ? 8 : MaxPdu, len))
            return error("invalid frame");
        Guard g(core);
        if (!device.enabled(b))
            return error("bus offline or listen-only");
        if ((live && live->owns(k)) || external->owns(k))
            return error("ID already owned");
        uint32_t cmd = ++nextCommand;
        if (is("send")) {
            Frame f{};
            f.key = k;
            f.len = len;
            memcpy(f.data, bytes, len);
            f.at = device.now();
            f.command = cmd;
            if (!device.transmit(f, Source::Api))
                return error("transmitter busy");
        } else {
            int id2 = val(body, "rx");
            Key rx{uint32_t(id2), uint8_t(b), flag(body, "rx_ext", id2 > 2047)};
            if (!len || !rx.valid() || external->owns(rx) || (live && live->owns(rx)))
                return error("invalid or owned response ID");
            auto l = external->tp.add(rx, k, 0);
            if (!l)
                return error("link busy or invalid pair");
            l->once = true;
            l->command = cmd;
            external->tp.send(*l, bytes, len, device.now(), true);
        }
        auto o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "command", cmd);
        return o;
    }
    return projects(action, body, err);
}
extern "C" void app_main() {
    history = new Entry[depth];
    external = new External;
    ESP_LOGI("boot", "T2CAN %u PSRAM, mode %s", unsigned(esp_psram_get_size()), "gateway");
    ESP_ERROR_CHECK(psa_crypto_init() == PSA_SUCCESS ? ESP_OK : ESP_FAIL);
    initFirmware();
    setupStore();
    setupBoard();

    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(dispatch, "can_core", 6144, nullptr, 17, &dispatcher, 1) == pdPASS
                        ? ESP_OK
                        : ESP_FAIL);
    ESP_ERROR_CHECK(
        xTaskCreatePinnedToCore(scripts, "lua", 20480, nullptr, 7, &worker, 1) == pdPASS ? ESP_OK : ESP_FAIL);
    xTaskCreate(usb, "provision", 5120, nullptr, 3, nullptr);
    setupNetwork();
    setupAdapter();
    confirmFirmware();
    if (*cfg.verifier)
        resumeGateway();
}
