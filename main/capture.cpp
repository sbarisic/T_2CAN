#include "system.hpp"
#include "capture.hpp"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include <new>

namespace {
namespace cap = gw::capture;
constexpr unsigned capacity = 16384;
using Storage = cap::Buffer<capacity>;
std::atomic<Storage *> history{};
std::atomic<uint32_t> gaps[2]{};
std::atomic<bool> streaming{}, queued{};
uint32_t boot;

// Only the HTTP server task touches the WebSocket, session token and reader.
struct Reader {
    int fd;
    cap::Filter filter;
    char token[49];
    cap::Packet packet;
    uint64_t dropped = 0;
    Time last = -1;
};
Reader *reader = nullptr;

void release(void *context) {
    auto *client = static_cast<Reader *>(context);
    if (client == reader) {
        reader = nullptr;
        streaming = false;
    }
    delete client;
}
void closeReader(httpd_handle_t h) {
    int fd = reader->fd;
    streaming = false;
    reader = nullptr;
    httpd_sess_trigger_close(h, fd);
}
void publish(httpd_handle_t h) {
    auto *c = reader;
    if (!c)
        return;
    if (!captureAuthorized(c->token) || pausedForUpdate || restartPending ||
        httpd_ws_get_fd_info(h, c->fd) != HTTPD_WS_CLIENT_WEBSOCKET || httpd_sess_get_ctx(h, c->fd) != c) {
        closeReader(h);
        return;
    }
    auto &packet = c->packet;
    packet.collect(*history.load(), c->filter);
    auto &v = packet.header;
    Time now = device.now();
    if (!v.count && !v.lost && c->last >= 0 && now - c->last < 1000000)
        return;
    v.us = now;
    v.boot = boot;
    v.state = unsigned(status[0].ready) | (unsigned(status[1].ready) << 1) | (unsigned(cfg.listen[0]) << 2) |
              (unsigned(cfg.listen[1]) << 3);
    v.lostA = status[0].lost;
    v.lostB = status[1].lost;
    v.overA = status[0].overflow;
    v.overB = status[1].overflow;
    v.gapsA = gaps[0];
    v.gapsB = gaps[1];
    httpd_ws_frame_t frame{};
    frame.type = HTTPD_WS_TYPE_BINARY;
    frame.final = true;
    frame.payload = reinterpret_cast<uint8_t *>(&packet);
    frame.len = packet.bytes();
    if (httpd_ws_send_frame_async(h, c->fd, &frame) != ESP_OK) {
        closeReader(h);
        return;
    }
    c->last = now;
    c->dropped += v.lost;
    httpd_sess_update_lru_counter(h, c->fd);
}
void pump(void *h) {
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(8));
        if (!streaming || queued.exchange(true))
            continue;
        if (httpd_queue_work(
                h,
                [](void *server) {
                    publish(server);
                    queued = false;
                },
                h) != ESP_OK)
            queued = false;
    }
}
esp_err_t reject(httpd_req_t *r, const char *reason) {
    httpd_ws_frame_t response{};
    response.type = HTTPD_WS_TYPE_TEXT;
    response.final = true;
    response.payload = (uint8_t *)reason;
    response.len = strlen(reason);
    httpd_ws_send_frame(r, &response);
    return ESP_FAIL;
}
bool integer(cJSON *o, const char *name, int64_t low, int64_t high, int64_t &value) {
    auto *v = cJSON_GetObjectItemCaseSensitive(o, name);
    if (!v)
        return true;
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= low && v->valuedouble <= high) ||
        int64_t(v->valuedouble) != v->valuedouble)
        return false;
    value = int64_t(v->valuedouble);
    return true;
}
esp_err_t subscribe(httpd_req_t *r) {
    httpd_ws_frame_t frame{};
    uint8_t bytes[257]{};
    if (r->sess_ctx || httpd_ws_recv_frame(r, &frame, 0) != ESP_OK || frame.type != HTTPD_WS_TYPE_TEXT ||
        !frame.final || frame.len > 256)
        return ESP_FAIL;
    frame.payload = bytes;
    if (httpd_ws_recv_frame(r, &frame, 256) != ESP_OK || memchr(bytes, 0, frame.len))
        return ESP_FAIL;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> body(cJSON_ParseWithOpts((char *)bytes, nullptr, true),
                                                         cJSON_Delete);
    auto *o = body.get();
    auto *token = str(o, "token");
    if (!cJSON_IsObject(o) || !captureAuthorized(token))
        return reject(r, "unauthorized");
    if (pausedForUpdate || restartPending)
        return reject(r, "maintenance");
    if (reader && strcmp(reader->token, token))
        return reject(r, "busy");
    int64_t bus = -1, id = -1, cursor = -1, epoch = -1;
    auto *ring = history.load();
    if (!integer(o, "bus", -1, 1, bus) || !integer(o, "id", -1, 0x1fffffff, id) ||
        !integer(o, "cursor", 0, 9007199254740991LL, cursor) || !integer(o, "boot", 0, UINT32_MAX, epoch) ||
        (cursor < 0) != (epoch < 0))
        return reject(r, "invalid filter or cursor");
    if (cursor >= 0 && (!ring || epoch != boot || uint64_t(cursor) > ring->head()))
        return reject(r, "reset");
    if (!ring) {
        void *mem = heap_caps_malloc(sizeof(Storage), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
        if (!mem)
            return reject(r, "no PSRAM");
        ring = new (mem) Storage;
        history.store(ring);
    }
    auto *c = new (std::nothrow) Reader{};
    if (!c)
        return reject(r, "no memory");
    c->filter = {int(bus), int(id)};
    c->packet.header.cursor = cursor < 0 ? ring->head() : uint64_t(cursor);
    c->fd = httpd_req_to_sockfd(r);
    memcpy(c->token, token, sizeof c->token);
    if (reader)
        closeReader(r->handle);
    r->sess_ctx = c;
    r->free_ctx = release;
    reader = c;
    streaming = true;
    return ESP_OK;
}
} // namespace

void captureRx(const Frame &f) {
    if (auto *ring = history.load())
        ring->push(cap::encode(f, 0, f.at));
}
void captureTx(const Frame &f, bool ok) {
    if (auto *ring = history.load())
        ring->push(cap::encode(f, ok ? cap::Tx : cap::Failed, device.now()));
}
void captureGap(int bus) {
    ++gaps[bus];
    if (auto *ring = history.load()) {
        Frame f{};
        f.key.bus = bus;
        ring->push(cap::encode(f, cap::Gap, device.now()));
    }
}
void captureStatus(cJSON *o) {
    auto *s = cJSON_AddObjectToObject(o, "capture");
    cJSON_AddBoolToObject(s, "streaming", reader != nullptr);
    cJSON_AddNumberToObject(s, "capacity", capacity);
    cJSON_AddNumberToObject(s, "boot", boot);
    cJSON_AddNumberToObject(s, "lost", reader ? reader->dropped : 0);
    cJSON_AddNumberToObject(s, "bus", reader ? reader->filter.bus : -1);
    cJSON_AddNumberToObject(s, "id", reader ? reader->filter.id : -1);
}
void registerCapture(void *h) {
    boot = esp_random();
    httpd_uri_t u{};
    u.uri = "/capture";
    u.method = HTTP_GET;
    u.is_websocket = true;
    u.handler = subscribe;
#ifdef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
    u.ws_pre_handshake_cb = [](httpd_req_t *r) {
        return serviceReady && httpSameOrigin(r) ? ESP_OK : ESP_FAIL;
    };
#endif
    ESP_ERROR_CHECK(httpd_register_uri_handler(h, &u));
    ESP_ERROR_CHECK(xTaskCreate(pump, "capture", 3072, h, 4, nullptr) == pdPASS ? ESP_OK : ESP_FAIL);
}
