#include "system.hpp"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_https_server.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "psa/crypto.h"

namespace {

extern const char indexHtml[] asm("_binary_index_html_start");
std::atomic<bool> connected{};
struct Session {
    char id[49];
    Time until;
};
Session sessions[6]{};
int issued = 0;
Time loginAfter = 0;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
using String = std::unique_ptr<char, decltype(&cJSON_free)>;
bool equal(const char *a, const char *b) {
    if (strlen(a) != strlen(b))
        return false;
    unsigned diff = 0;
    for (size_t i = 0; a[i]; i++)
        diff |= a[i] ^ b[i];
    return !diff;
}
bool authorized(const char *s) {
    if (!serviceReady)
        return false;
    for (auto &t : sessions)
        if (t.until > device.now() && equal(t.id, s))
            return true;
    return false;
}
bool originAllowed(httpd_req_t *r) {
    if (!httpd_req_get_hdr_value_len(r, "Origin"))
        return true;
    char origin[160], host[150];
    if (httpd_req_get_hdr_value_str(r, "Origin", origin, sizeof origin) != ESP_OK ||
        httpd_req_get_hdr_value_str(r, "Host", host, sizeof host) != ESP_OK)
        return false;
    return !strncmp(origin, "https://", 8) && !strcmp(origin + 8, host);
}
esp_err_t sendJson(httpd_req_t *r, cJSON *o, const char *err = nullptr,
                   const char *status = "400 Bad Request") {
    if (!o) {
        httpd_resp_set_status(r, status);
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "error", err ? err : "bad request");
    }
    Json guard(o, cJSON_Delete);
    String txt(cJSON_PrintUnformatted(o), cJSON_free);
    if (!txt)
        return ESP_FAIL;
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, txt.get());
}
esp_err_t handle(httpd_req_t *r) {
    if (!originAllowed(r))
        return ESP_FAIL;
    const char *action = r->uri + 8;
    if (r->content_len > 70000)
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "request too large");
    const bool login = !strcmp(action, "login");
    const bool setup = !strcmp(action, "setup");
    if (setup && r->method == HTTP_GET) {
        auto o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "setup_required", !*cfg.verifier);
        return sendJson(r, o);
    }
    if (!setup && ((!login && !httpAuthorized(r)) || !serviceReady))
        return sendJson(r, nullptr, "sign in", "401 Unauthorized");
    if ((pausedForUpdate || restartPending) && strcmp(action, "status") && strcmp(action, "logout"))
        return sendJson(r, nullptr, "maintenance", "409 Conflict");
    char hdr[80]{};
    if (!strcmp(action, "logout"))
        httpd_req_get_hdr_value_str(r, "Authorization", hdr, sizeof hdr);
    std::unique_ptr<char[]> raw(new (std::nothrow) char[r->content_len + 1]);
    if (!raw)
        return ESP_FAIL;
    size_t pos = 0;
    while (pos < r->content_len) {
        int n = httpd_req_recv(r, raw.get() + pos, r->content_len - pos);
        if (n <= 0)
            return ESP_FAIL;
        pos += n;
    }
    raw[pos] = 0;
    Json body(cJSON_ParseWithOpts(pos ? raw.get() : "{}", nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(body.get()))
        return sendJson(r, nullptr, "expected JSON object");
    if (setup) {
        Guard lock(control);
        if (*cfg.verifier)
            return sendJson(r, nullptr, "already_claimed", "409 Conflict");
        if (restartPending)
            return sendJson(r, nullptr, "restarting", "409 Conflict");
        const char *pass = str(body.get(), "password");
        if (strlen(pass) < 12 || strlen(pass) > 128 || strcmp(pass, str(body.get(), "confirm")))
            return sendJson(r, nullptr, "Use matching passwords of 12 to 128 bytes");
        if (!setPassword(pass))
            return sendJson(r, nullptr, "storage_error", "500 Internal Server Error");
        for (auto &s : sessions)
            s.until = 0;
        resumeGateway();
        httpd_resp_set_status(r, "201 Created");
        return sendJson(r, cJSON_CreateTrue());
    }
    if (login) {
        if (device.now() < loginAfter)
            return sendJson(r, nullptr, "wait before retrying", "429 Too Many Requests");

        const char *pass = str(body.get(), "password");
        if (!authenticate(pass)) {
            loginAfter = device.now() + 2000000;
            return sendJson(r, nullptr, "invalid login", "401 Unauthorized");
        }
        auto &t = sessions[issued++ % 6];
        token(t.id, 24);
        t.until = device.now() + 3600000000LL;
        auto o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "token", t.id);
        cJSON_AddBoolToObject(o, "first", false);
        return sendJson(r, o);
    }
    if (!strcmp(action, "password")) {
        if (!setPassword(str(body.get(), "password")))
            return sendJson(r, nullptr, "use 12 to 128 characters or check storage");
        for (auto &s : sessions)
            s.until = 0;
        return sendJson(r, cJSON_CreateTrue());
    }
    if (!strcmp(action, "logout")) {
        for (auto &s : sessions)
            if (equal(hdr + 7, s.id))
                s.until = 0;
        return sendJson(r, cJSON_CreateTrue());
    }
    const char *err = nullptr;
    auto o = api(action, body.get(), err);
    return sendJson(r, o, err);
}
struct Stream {
    uint32_t cursor;
};
esp_err_t ws(httpd_req_t *r) {
    // ESP-IDF 6 handles the HTTP upgrade internally. Allocate the cursor on first data.
    auto ctx = static_cast<Stream *>(r->sess_ctx);
    if (!ctx) {
        ctx = (Stream *)calloc(1, sizeof(Stream));
        if (!ctx)
            return ESP_FAIL;
        ctx->cursor = logHead();
        r->sess_ctx = ctx;
    }
    httpd_ws_frame_t frame{};
    if (!ctx || httpd_ws_recv_frame(r, &frame, 0) != ESP_OK || frame.type != HTTPD_WS_TYPE_TEXT ||
        frame.len > 256)
        return ESP_FAIL;
    uint8_t bytes[257]{};
    frame.payload = bytes;
    if (httpd_ws_recv_frame(r, &frame, 256) != ESP_OK)
        return ESP_FAIL;
    Json body(cJSON_Parse((const char *)bytes), cJSON_Delete);
    if (!authorized(str(body.get(), "token")))
        return ESP_FAIL;
    Json data(snapshot(ctx->cursor, val(body.get(), "bus"), val(body.get(), "id"), 80), cJSON_Delete);
    String out(cJSON_PrintUnformatted(data.get()), cJSON_free);
    if (!out)
        return ESP_FAIL;
    frame.payload = (uint8_t *)out.get();
    frame.len = strlen(out.get());
    frame.final = true;
    return httpd_ws_send_frame(r, &frame);
}
void web() {
    httpd_ssl_config_t c = HTTPD_SSL_CONFIG_DEFAULT();
    c.httpd.stack_size = 24576;
    c.httpd.max_uri_handlers = 10;
    c.httpd.max_open_sockets = 4;
    c.httpd.lru_purge_enable = true;
    c.httpd.recv_wait_timeout = 4;
    c.httpd.send_wait_timeout = 2;
    c.httpd.uri_match_fn = httpd_uri_match_wildcard;
    c.servercert = (const uint8_t *)tlsCert;
    c.servercert_len = strlen(tlsCert) + 1;
    c.prvtkey_pem = (const uint8_t *)tlsKey;
    c.prvtkey_len = strlen(tlsKey) + 1;
    httpd_handle_t h = nullptr;
    if (httpd_ssl_start(&h, &c) != ESP_OK) {
        ESP_ERROR_CHECK(ESP_FAIL);
    }
    httpd_uri_t u{};
    u.uri = "/";
    u.method = HTTP_GET;
    u.handler = [](httpd_req_t *r) {
        httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
        httpd_resp_set_hdr(r, "Cache-Control", "no-store");
        httpd_resp_set_type(r, "text/html; charset=utf-8");
        return httpd_resp_sendstr(r, indexHtml);
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(h, &u));
    registerFirmware(h);
    registerCapture(h);
    u.uri = "/api/v1/setup";
    u.handler = handle;
    ESP_ERROR_CHECK(httpd_register_uri_handler(h, &u));
    u.uri = "/api/v1/*";
    u.method = HTTP_POST;
    u.handler = handle;
    ESP_ERROR_CHECK(httpd_register_uri_handler(h, &u));
    u.uri = "/stream";
    u.method = HTTP_GET;
    u.is_websocket = true;
    u.handler = ws;
#ifdef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
    u.ws_pre_handshake_cb = [](httpd_req_t *r) {
        return serviceReady && originAllowed(r) ? ESP_OK : ESP_FAIL;
    };
#endif
    ESP_ERROR_CHECK(httpd_register_uri_handler(h, &u));
    ESP_LOGI("TLS", "certificate SHA256 %s", tlsFingerprint);
}
void onWifi(void *, esp_event_base_t base, int32_t id, void *data) {
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto ev = static_cast<ip_event_got_ip_t *>(data);
        connected = true;
        ESP_LOGI("net", "station https://" IPSTR "/", IP2STR(&ev->ip_info.ip));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        connected = false;
        ESP_LOGW("net", "station disconnected reason %d",
                 int(static_cast<wifi_event_sta_disconnected_t *>(data)->reason));
    }
}
void manager(void *) {
    bool station = cfg.ssid[0];
    wifi_config_t sta{}, ap{};
    memcpy(sta.sta.ssid, cfg.ssid, sizeof sta.sta.ssid);
    memcpy(sta.sta.password, cfg.pass, sizeof sta.sta.password);
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    uint8_t mac[6]{};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf((char *)ap.ap.ssid, sizeof ap.ap.ssid, "T2CAN-%02X%02X%02X", mac[3], mac[4], mac[5]);
    strcpy((char *)ap.ap.password, cfg.setup);
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 4;
    wifi_mode_t mode = station ? WIFI_MODE_STA : WIFI_MODE_AP;
    ESP_ERROR_CHECK(esp_wifi_set_mode(mode));
    if (station)
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    else
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    if (station)
        esp_wifi_connect();
    else
        ESP_LOGI("net", "fallback %s https://192.168.4.1/", ap.ap.ssid);
    if (!station)
        vTaskDelete(nullptr);
    Time lastTry = device.now(), down = lastTry;
    bool apUp = false;
    for (;;) {
        vTaskDelay(1000);
        Time now = device.now();
        wifi_sta_list_t clients{};
        if (apUp && esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num)
            continue;
        if (connected) {
            down = now;
            if (apUp && esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK)
                apUp = false;
        } else {
            if (!apUp && now - down >= 15000000) {
                if (esp_wifi_set_mode(WIFI_MODE_APSTA) == ESP_OK &&
                    esp_wifi_set_config(WIFI_IF_AP, &ap) == ESP_OK) {
                    apUp = true;
                    ESP_LOGI("net", "fallback %s https://192.168.4.1/", ap.ap.ssid);
                }
            }
            if (now - lastTry > (apUp ? 30000000 : 7000000)) {
                esp_wifi_connect();
                lastTry = now;
            }
        }
    }
}
} // namespace
bool captureAuthorized(const char *token) {
    return strlen(token) == 48 && authorized(token);
}
bool httpAuthorized(void *req) {
    char hdr[80]{};
    auto r = static_cast<httpd_req_t *>(req);
    return httpd_req_get_hdr_value_str(r, "Authorization", hdr, sizeof hdr) == ESP_OK &&
           !strncmp(hdr, "Bearer ", 7) && authorized(hdr + 7);
}
bool httpSameOrigin(void *req) {
    return originAllowed(static_cast<httpd_req_t *>(req));
}
void setupNetwork() {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t wifi = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, onWifi, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, onWifi, nullptr));
    web();
    ESP_ERROR_CHECK(xTaskCreate(manager, "network", 8192, nullptr, 4, nullptr) == pdPASS ? ESP_OK : ESP_FAIL);
}
