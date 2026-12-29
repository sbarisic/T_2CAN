#include "system.hpp"
#include "esp_ota_ops.h"
#include "esp_image_format.h"
#include "esp_http_server.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_rom_crc.h"
#include "nvs_flash.h"
#include "psa/crypto.h"
#include <algorithm>

std::atomic<bool> pausedForUpdate{false}, serviceReady{false};
char tlsCert[2048], tlsKey[1024], tlsFingerprint[68];
bool migrateV1 = false, initializedBoard = false;

namespace {
using Partition = const esp_partition_t *;
constexpr int none = -1, slots = 3;
constexpr size_t capacity = 4 * 1024 * 1024;
struct Identity {
    uint32_t magic, migrate;
    char cert[2048], key[1024], fingerprint[68];
    uint8_t digest[32];
};
static_assert(sizeof(Identity) == 3180);
struct Image {
    int slot = none;
    char build[65]{}, version[32]{};
    bool matches(const Image &b) const { return slot == b.slot && !strcmp(build, b.build); }
};
struct Record {
    uint32_t serial = 0;
    Image current, previous, pending;
    char operation[25]{}, result[32]{};
    uint32_t crc = 0;
};
nvs_handle_t store;
std::recursive_mutex state;
Record history;
Image running;
std::atomic<bool> busy{false}, bootReady{false};
std::atomic<unsigned> received{}, total{};
const char *phase = "idle";
esp_timer_handle_t bootTimer;
// Select explicitly rather than rotating into a still-protected rollback image.
Partition slot(int i) {
    if (i < 0 || i >= slots)
        return nullptr;
    return esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, static_cast<esp_partition_subtype_t>(ESP_PARTITION_SUBTYPE_APP_OTA_MIN + i),
        nullptr);
}
bool compatible(const esp_app_desc_t &d) {
#ifdef BENCH_TEST
    return !strncmp(d.version, "BENCH-", 6);
#else
    return d.magic_word == ESP_APP_DESC_MAGIC_WORD &&
           !strncmp(d.project_name, "t2can", sizeof d.project_name) && !strncmp(d.version, "H784.1-", 7) &&
           d.version[7] && memchr(d.version, 0, sizeof d.version);
#endif
}
Image describe(Partition p) {
    Image i;
    esp_app_desc_t d{};
    if (p && esp_ota_get_partition_description(p, &d) == ESP_OK && compatible(d)) {
        i.slot = p->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
        hex(d.app_elf_sha256, 32, i.build);
        memcpy(i.version, d.version, sizeof i.version);
    }
    return i;
}
bool verify(Partition p, size_t expected = 0) {
    if (!p || p->size != capacity)
        return false;
    esp_partition_pos_t loc{p->address, p->size};
    esp_image_metadata_t meta{};
    return esp_image_verify(ESP_IMAGE_VERIFY, &loc, &meta) == ESP_OK && meta.image.hash_appended &&
           (!expected || meta.image_len == expected);
}
bool previousOK() {
    auto &prev = history.previous;
    return prev.slot != none && prev.slot != running.slot && prev.matches(describe(slot(prev.slot)));
}
bool readRecord(const char *k, Record &r) {
    size_t n = sizeof r;
    return nvs_get_blob(store, k, &r, &n) == ESP_OK && n == sizeof r && r.serial &&
           r.crc == esp_rom_crc32_le(0, (const uint8_t *)&r, offsetof(Record, crc));
}
bool commit(Record r, const char *result) {
    r.serial = history.serial + 1;
    snprintf(r.result, sizeof r.result, "%s", result);
    r.crc = esp_rom_crc32_le(0, (const uint8_t *)&r, offsetof(Record, crc));
    auto k = (r.serial & 1) ? "a" : "b";
    Record check;
    if (nvs_set_blob(store, k, &r, sizeof r) != ESP_OK || nvs_commit(store) != ESP_OK ||
        !readRecord(k, check) || check.serial != r.serial)
        return false;
    history = check;
    return true;
}
void restart(void *) {
    esp_restart();
}
void reportImage(cJSON *o, const char *name, const Image &i) {
    if (i.slot == none) {
        cJSON_AddNullToObject(o, name);
        return;
    }
    auto item = cJSON_AddObjectToObject(o, name);
    cJSON_AddNumberToObject(item, "slot", i.slot);
    cJSON_AddStringToObject(item, "build", i.build);
    cJSON_AddStringToObject(item, "version", i.version);
}
esp_err_t respond(httpd_req_t *r, const char *code, const char *error = nullptr, cJSON *body = nullptr) {
    if (!body)
        body = cJSON_CreateObject();
    if (error)
        cJSON_AddStringToObject(body, "error", error);
    auto s = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!s)
        return ESP_FAIL;
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_status(r, code);
    auto rc = httpd_resp_sendstr(r, s);
    cJSON_free(s);
    // Never parse unread upload bytes as another request.
    return error && r->content_len ? ESP_FAIL : rc;
}
esp_err_t statusRequest(httpd_req_t *r) {
    Guard g(state);
    auto o = cJSON_CreateObject();
    reportImage(o, "running", running);
    reportImage(o, "previous", previousOK() ? history.previous : Image{});
    reportImage(o, "pending", history.pending);
    cJSON_AddStringToObject(o, "phase", phase);
    cJSON_AddStringToObject(o, "last_result", history.result);
    cJSON_AddStringToObject(o, "operation", history.operation);
    cJSON_AddNumberToObject(o, "max_bytes", capacity);
    cJSON_AddNumberToObject(o, "received", received.load());
    cJSON_AddNumberToObject(o, "total", total.load());
    return respond(r, "200 OK", nullptr, o);
}
void setPhase(const char *s) {
    Guard g(state);
    phase = s;
}
struct Upload {
    httpd_req_t *req = nullptr;
    bool rollback = false;
    char build[65]{};
};
struct Failure {
    const char *code, *error;
};
Failure transfer(Upload &job, Image &target) {
    auto r = job.req;
    if (job.rollback) {
        target = history.previous;
        if (!previousOK() || strcmp(job.build, target.build) || !verify(slot(target.slot)))
            return {"409 Conflict", "rollback_unavailable"};
        return {};
    }
    int index = 0;
    while (index < slots && (index == running.slot || index == history.previous.slot))
        index++;
    auto p = slot(index);
    if (!p || p->size != capacity)
        return {"500 Internal Server Error", "invalid_layout"};
    esp_ota_handle_t h = 0;
    uint8_t buffer[4096];
    size_t amount = 0;
    Time deadline = device.now() + 180000000;
    while (received.load() < r->content_len) {
        int n = httpd_req_recv(r, (char *)buffer + amount,
                               std::min(sizeof buffer - amount, r->content_len - received.load() - amount));
        if (n <= 0 || device.now() > deadline) {
            if (h)
                esp_ota_abort(h);
            return {"408 Request Timeout", "upload_interrupted"};
        }
        amount += n;
        if (amount < sizeof buffer && received.load() + amount < r->content_len)
            continue;
        if (!h) {
            esp_image_header_t head{};
            esp_app_desc_t desc{};
            memcpy(&head, buffer, sizeof head);
            memcpy(&desc, buffer + sizeof head + sizeof(esp_image_segment_header_t), sizeof desc);
            if (head.magic != ESP_IMAGE_HEADER_MAGIC || head.chip_id != ESP_CHIP_ID_ESP32S3 ||
                !head.hash_appended || !compatible(desc))
                return {"422 Unprocessable Entity", "incompatible_image"};
            if (esp_ota_begin(p, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK)
                return {"500 Internal Server Error", "flash_begin_failed"};
        }
        if (esp_ota_write(h, buffer, amount) != ESP_OK) {
            esp_ota_abort(h);
            return {"500 Internal Server Error", "flash_write_failed"};
        }
        received += amount;
        amount = 0;
        if (received == r->content_len)
            break;
    }
    setPhase("validating");
    if (esp_ota_end(h) != ESP_OK || !verify(p, r->content_len) || (target = describe(p)).slot == none)
        return {"422 Unprocessable Entity", "invalid_image"};
    return {};
}
void worker(void *arg) {
    Upload job = *static_cast<Upload *>(arg);
    delete static_cast<Upload *>(arg);
    auto r = job.req;
    pauseGateway();
    Image target;
    auto fail = transfer(job, target);
    cJSON *reply = nullptr;
    {
        Guard g(state);
        if (!fail.error) {
            auto next = history;
            next.pending = target;
            token(next.operation, 12);
            if (!commit(next, job.rollback ? "restoring" : "installing") ||
                esp_ota_set_boot_partition(slot(target.slot)) != ESP_OK) {
                fail = {"500 Internal Server Error", "boot_selection_failed"};
            } else {
                phase = "restarting";
                reply = cJSON_CreateObject();
                cJSON_AddStringToObject(reply, "operation", history.operation);
                reportImage(reply, "target", target);
            }
        }
        if (fail.error) {
            phase = "idle";
            auto next = history;
            next.pending = {};
            commit(next, fail.error);
        }
    }
    if (fail.error) {
        resumeGateway();
        busy = false;
        respond(r, fail.code, fail.error);
        httpd_sess_trigger_close(r->handle, httpd_req_to_sockfd(r));
    } else
        respond(r, "202 Accepted", nullptr, reply);
    httpd_req_async_handler_complete(r);
    if (!fail.error) {
        vTaskDelay(pdMS_TO_TICKS(700));
        esp_restart();
    }
    vTaskDelete(nullptr);
}
esp_err_t firmware(httpd_req_t *r) {
    if (!bootReady || !httpSameOrigin(r) || !httpAuthorized(r))
        return respond(r, "401 Unauthorized", "sign_in");
    if (r->method == HTTP_GET)
        return statusRequest(r);
#ifdef BENCH_TEST
    return respond(r, "409 Conflict", "bench_build");
#endif
    if (busy || pausedForUpdate || restartPending)
        return respond(r, "409 Conflict", "maintenance");
    if (r->content_len > capacity)
        return respond(r, "413 Payload Too Large", "image_too_large");
    bool rollback = !strcmp(r->uri, "/api/v1/firmware/rollback");
    char build[65]{};
    if (rollback) {
        char body[257]{};
        if (!r->content_len || r->content_len > 256)
            return respond(r, "400 Bad Request", "missing_build");
        size_t used = 0;
        while (used < r->content_len) {
            int n = httpd_req_recv(r, body + used, r->content_len - used);
            if (n <= 0)
                return ESP_FAIL;
            used += n;
        }
        auto data = cJSON_ParseWithOpts(body, nullptr, true);
        if (strlen(str(data, "build")) == 64)
            memcpy(build, str(data, "build"), 64);
        cJSON_Delete(data);
        Guard g(state);
        if (!previousOK() || strcmp(build, history.previous.build))
            return respond(r, "409 Conflict", "rollback_unavailable");
    } else {
        char mime[48]{};
        if (httpd_req_get_hdr_value_str(r, "Content-Type", mime, sizeof mime) != ESP_OK ||
            strcmp(mime, "application/octet-stream"))
            return respond(r, "415 Unsupported Media Type", "expected_binary");
        if (r->content_len < 4096)
            return respond(r, "422 Unprocessable Entity", "short_image");
    }
    auto job = new (std::nothrow) Upload;
    if (!job || httpd_req_async_handler_begin(r, &job->req) != ESP_OK) {
        delete job;
        return respond(r, "503 Service Unavailable", "no_worker");
    }
    job->rollback = rollback;
    memcpy(job->build, build, sizeof build);
    busy = true;
    pausedForUpdate = true;
    received = 0;
    total = rollback ? 0 : r->content_len;
    setPhase(rollback ? "validating" : "uploading");
    if (xTaskCreate(worker, "ota", 16384, job, 5, nullptr) != pdPASS) {
        respond(job->req, "503 Service Unavailable", "no_worker");
        httpd_req_async_handler_complete(job->req);
        busy = false;
        pausedForUpdate = false;
        setPhase("idle");
        delete job;
    }
    return ESP_OK;
}
} // namespace

void registerFirmware(void *server) {
    httpd_uri_t u{};
    u.handler = firmware;
    u.uri = "/api/v1/firmware";
    u.method = HTTP_GET;
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &u));
    u.method = HTTP_POST;
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &u));
    u.uri = "/api/v1/firmware/rollback";
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &u));
}
void initFirmware() {
    esp_timer_create_args_t timer{};
    timer.callback = restart;
    timer.name = "startup";
    ESP_ERROR_CHECK(esp_timer_create(&timer, &bootTimer));
    ESP_ERROR_CHECK(esp_timer_start_once(bootTimer, 15000000));
    auto id = std::make_unique<Identity>();
    auto p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "identity");
    checkStorage(p && esp_partition_read(p, 0, id.get(), sizeof(Identity)) == ESP_OK);
    checkStorage(id->magic == 0x324E4143 && id->migrate <= 1 && id->cert[2047] == 0 && id->key[1023] == 0 &&
                 id->fingerprint[64] == 0 &&
                 psa_hash_compare(PSA_ALG_SHA_256, (const uint8_t *)id.get(), offsetof(Identity, digest),
                                  id->digest, 32) == PSA_SUCCESS);
    memcpy(tlsCert, id->cert, sizeof tlsCert);
    memcpy(tlsKey, id->key, sizeof tlsKey);
    memcpy(tlsFingerprint, id->fingerprint, sizeof tlsFingerprint);
    migrateV1 = id->migrate;
    ESP_ERROR_CHECK(nvs_flash_init_partition("updates"));
    ESP_ERROR_CHECK(nvs_open_from_partition("updates", "gateway", NVS_READWRITE, &store));
    Record a, b;
    bool okA = readRecord("a", a), okB = readRecord("b", b);
    if (okA || okB)
        history = okA && (!okB || a.serial > b.serial) ? a : b;
    initializedBoard = okA || okB;
    running = describe(esp_ota_get_running_partition());
    ESP_ERROR_CHECK(running.slot >= 0 ? ESP_OK : ESP_ERR_INVALID_STATE);
    ESP_LOGI("ota", "slot %d firmware %s", running.slot, running.version);
}
// A damaged store must never reopen first-access enrollment.
void checkStorage(bool valid) {
    if (valid)
        return;
    esp_ota_img_states_t s{};
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &s) == ESP_OK &&
        s == ESP_OTA_IMG_PENDING_VERIFY && esp_ota_check_rollback_is_possible())
        esp_ota_mark_app_invalid_rollback_and_reboot();
    esp_timer_stop(bootTimer);
    ESP_LOGE("recovery", "Storage or identity invalid. Restore a verified USB backup. CAN disabled.");
    for (;;)
        vTaskDelay(pdMS_TO_TICKS(10000));
}
void confirmFirmware() {
    Guard g(state);
    auto p = esp_ota_get_running_partition();
    esp_ota_img_states_t s{};
    ESP_ERROR_CHECK(esp_ota_get_state_partition(p, &s));
    bool trial = s == ESP_OTA_IMG_PENDING_VERIFY;
    auto L = luaL_newstate();
    bool healthy = L && status[0].ready && status[1].ready && esp_ota_get_boot_partition() == p;
    if (L)
        lua_close(L);
    if (trial) {
        bool fallback = esp_ota_check_rollback_is_possible();
        if (!healthy || !history.pending.matches(running) || !fallback) {
            if (fallback)
                esp_ota_mark_app_invalid_rollback_and_reboot();
            checkStorage(false);
        }
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    } else if (s != ESP_OTA_IMG_VALID) {
        ESP_ERROR_CHECK(ESP_ERR_INVALID_STATE);
    }
    Record next = history;
    next.pending = {};
    if (history.pending.matches(running)) {
        next.previous = history.current;
        next.current = running;
        ESP_ERROR_CHECK(commit(next, !strcmp(history.result, "restoring") ? "restored" : "installed")
                            ? ESP_OK
                            : ESP_FAIL);
    } else if (!history.current.matches(running)) {
        next.current = running;
        next.previous = {};
        ESP_ERROR_CHECK(commit(next, "usb_baseline") ? ESP_OK : ESP_FAIL);
    } else if (history.pending.slot != none) {
        if (!strcmp(history.result, "restoring"))
            next.previous = {};
        ESP_ERROR_CHECK(commit(next, "reverted") ? ESP_OK : ESP_FAIL);
    }
    ESP_ERROR_CHECK(esp_timer_stop(bootTimer));
    if (history.previous.slot != none && (!previousOK() || !verify(slot(history.previous.slot)))) {
        auto clean = history;
        clean.previous = {};
        ESP_ERROR_CHECK(commit(clean, "invalid_previous") ? ESP_OK : ESP_FAIL);
    }
    bootReady = true;
    ESP_LOGI("ota", "confirmed %s", history.result);
}
