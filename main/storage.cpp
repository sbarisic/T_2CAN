#include "system.hpp"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "psa/crypto.h"
#include <algorithm>
Config cfg;
Runtime *live = nullptr, *preview = nullptr;
std::recursive_mutex control, core;
namespace {
nvs_handle_t configStore, store;
struct Record {
    uint32_t version = 1, revision = 1;
    int8_t active = -1, previous = -1, draft = -1;
    uint8_t attempts = 0;
    bool stopped = false, rolled = false;
    uint32_t checks[4]{};
    char fault[160]{};
} rec;
const char *slots[] = {"proj0", "proj1", "proj2", "proj3"};
Time retryAt = 0, started = 0, previewUntil = 0;
char lastError[224]{};
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
bool save(nvs_handle_t h, const char *key, const void *data, size_t len) {
    return nvs_set_blob(h, key, data, len) == ESP_OK && nvs_commit(h) == ESP_OK;
}
bool commit(Record r) {
    if (!save(store, "index", &r, sizeof r))
        return false;
    rec = r;
    return true;
}
bool readBlob(nvs_handle_t h, const char *key, void *dest, size_t bytes) {
    size_t n = bytes;
    return nvs_get_blob(h, key, dest, &n) == ESP_OK && n == bytes;
}
cJSON *getFiles(int idx) {
    if (idx < 0 || idx >= 4)
        return nullptr;
    size_t n = 0;
    if (nvs_get_blob(store, slots[idx], nullptr, &n) != ESP_OK || !n || n > 65536)
        return nullptr;
    std::unique_ptr<uint8_t[]> data(new (std::nothrow) uint8_t[n]);
    if (!data || !readBlob(store, slots[idx], data.get(), n) || data[n - 1] != 0 ||
        esp_rom_crc32_le(0, data.get(), n) != rec.checks[idx])
        return nullptr;
    return cJSON_Parse((const char *)data.get());
}
bool saveDraft(cJSON *files) {
    if (!cJSON_IsObject(files))
        return false;
    int count = 0;
    for (cJSON *f = files->child; f; f = f->next)
        if (!moduleName(f->string) || !cJSON_IsString(f) || ++count > 32)
            return false;
    std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(files), cJSON_free);
    if (!data)
        return false;
    size_t n = strlen(data.get()) + 1;
    int i = 0;
    while (i == rec.active || i == rec.previous || i == rec.draft)
        i++;
    if (n > 65536 || !save(store, slots[i], data.get(), n))
        return false;
    std::unique_ptr<uint8_t[]> verify(new (std::nothrow) uint8_t[n]);
    if (!verify || !readBlob(store, slots[i], verify.get(), n) || memcmp(data.get(), verify.get(), n))
        return false;
    auto r = rec;
    r.draft = i;
    r.revision++;
    r.checks[i] = esp_rom_crc32_le(0, verify.get(), n);
    return commit(r);
}
void detach(Runtime *&r) {
    Runtime *old;
    {
        Guard g(core);
        old = r;
        r = nullptr;
        if (&r == &live) {
            clearDiagnostics();
            cancelWork();
        }
    }
    delete old;
}
Runtime *prepare(int idx, Source src, bool syntax = false) {
    Json files(getFiles(idx), cJSON_Delete);
    auto r = std::unique_ptr<Runtime>(new (std::nothrow) Runtime(device, src, core));
    if (!files || !r || !r->load(files.get(), syntax)) {
        snprintf(lastError, sizeof lastError, "%s",
                 !files ? "invalid or missing revision"
                 : !r   ? "memory limit"
                        : r->error);
        return nullptr;
    }
    return r.release();
}
bool activate(int idx, bool rollback, bool automatic = false) {
    stopPreview();
    std::unique_ptr<Runtime> candidate(prepare(idx, Source::Active));
    if (!candidate)
        return false;
    Record next = rec;
    if (idx != rec.active) {
        next.previous = rec.active;
        next.active = idx;
        if (idx == next.draft)
            next.draft = -1;
    }
    if (!automatic) {
        next.attempts = 0;
        next.rolled = false;
        next.fault[0] = 0;
    }
    if (rollback && automatic)
        next.rolled = true;
    next.stopped = false;
    next.revision++;
    if (!commit(next)) {
        strcpy(lastError, "cannot commit revision");
        return false;
    }
    detach(live);
    {
        Guard g(core);
        live = candidate.release();
        started = device.now();
        retryAt = 0;
    }
    device.log(Source::Active, "start", rollback ? "rollback" : "activated");
    return true;
}
void onFault(const char *msg) {
    Record r = rec;
    snprintf(r.fault, sizeof r.fault, "%.158s", msg);
    detach(live);
    bool retry = cfg.policy == 1 && r.attempts < cfg.retries;
    bool rollback = cfg.policy == 2 && !r.rolled && r.previous >= 0;
    r.stopped = !(retry || rollback);
    if (!r.stopped)
        r.attempts++;
    retryAt = 0;
    if (commit(r) && !r.stopped)
        retryAt = device.now() + Time(cfg.delay) * 1000000;
}
bool derive(const char *pass, const char *salt, char *result) {
    uint8_t digest[32];
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    bool ok = psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_256)) == PSA_SUCCESS &&
              psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, 20000) == PSA_SUCCESS &&
              psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, (const uint8_t *)salt,
                                             strlen(salt)) == PSA_SUCCESS &&
              psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD, (const uint8_t *)pass,
                                             strlen(pass)) == PSA_SUCCESS &&
              psa_key_derivation_output_bytes(&op, digest, sizeof digest) == PSA_SUCCESS;
    psa_key_derivation_abort(&op);
    if (ok)
        hex(digest, sizeof digest, result);
    return ok;
}
} // namespace
void token(char *dest, int n) {
    uint8_t bytes[32];
    assert(n > 0 && n <= 32);
    esp_fill_random(bytes, n);
    hex(bytes, n, dest);
}
bool authenticate(const char *pass) {
    if (!*cfg.verifier || strlen(pass) > 128)
        return false;
    char actual[65];
    if (!derive(pass, cfg.salt, actual))
        return false;
    unsigned diff = 0;
    for (int i = 0; i < 64; i++)
        diff |= actual[i] ^ cfg.verifier[i];
    return !diff;
}
bool setPassword(const char *pass) {
    if (strlen(pass) < 12 || strlen(pass) > 128)
        return false;
    auto next = cfg;
    token(next.salt, 16);
    Guard guard(control);
    Config verify{};
    if (!derive(pass, next.salt, next.verifier) || !storeConfig(next) ||
        !readBlob(configStore, "config", &verify, sizeof verify) || memcmp(&verify, &next, sizeof verify))
        return false;
    memcpy(cfg.salt, next.salt, sizeof cfg.salt);
    memcpy(cfg.verifier, next.verifier, sizeof cfg.verifier);
    return true;
}
bool storeConfig(const Config &c) {
    return save(configStore, "config", &c, sizeof c);
}
void setupStore() {
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nvs_flash_init_partition("gwcfg"));
    ESP_ERROR_CHECK(nvs_flash_init_partition("projects"));
    ESP_ERROR_CHECK(nvs_open_from_partition("gwcfg", "device", NVS_READWRITE, &configStore));
    ESP_ERROR_CHECK(nvs_open_from_partition("projects", "lua", NVS_READWRITE, &store));
    size_t n = 0;
    auto configResult = nvs_get_blob(configStore, "config", nullptr, &n);
    auto projectResult = nvs_get_blob(store, "index", nullptr, &n);
    bool fresh = configResult == ESP_ERR_NVS_NOT_FOUND && projectResult == ESP_ERR_NVS_NOT_FOUND &&
                 !migrateV1 && !initializedBoard;
    if (fresh) {
        cfg = Config{};
        cfg.version = 2;
        token(cfg.setup, 12);
        Json sample(cJSON_Parse(demo), cJSON_Delete);
        ESP_ERROR_CHECK(saveDraft(sample.get()) && storeConfig(cfg) ? ESP_OK : ESP_FAIL);
    } else {
        checkStorage(readBlob(configStore, "config", &cfg, sizeof cfg) &&
                     readBlob(store, "index", &rec, sizeof rec) && rec.version == 1 &&
                     validRate(0, cfg.bitrate[0]) && validRate(1, cfg.bitrate[1]) && cfg.policy <= 2 &&
                     cfg.retries <= 10 && cfg.delay > 0 && cfg.delay <= 3600);
        for (int slot : {rec.active, rec.draft, rec.previous}) {
            if (slot == -1)
                continue;
            Json files(getFiles(slot), cJSON_Delete);
            checkStorage(files && cJSON_IsObject(files.get()));
        }
        // Only a USB identity explicitly provisioned for v1 may migrate this record.
        if (cfg.version == 1 && migrateV1 && !initializedBoard) {
            cfg.version = 2;
            memset(cfg.salt, 0, sizeof cfg.salt);
            memset(cfg.verifier, 0, sizeof cfg.verifier);
            ESP_ERROR_CHECK(storeConfig(cfg) ? ESP_OK : ESP_FAIL);
        }
        checkStorage(cfg.version == 2 && cfg.setup[24] == 0 && strlen(cfg.setup) == 24 && cfg.ssid[32] == 0 &&
                     cfg.pass[64] == 0 && cfg.salt[32] == 0 && cfg.verifier[64] == 0 &&
                     ((*cfg.verifier && strlen(cfg.verifier) == 64 && strlen(cfg.salt) == 32) ||
                      (!*cfg.verifier && !*cfg.salt)));
    }
}
void stopPreview() {
    if (preview)
        detach(preview);
    previewUntil = 0;
}
void startProject() {
    if (rec.stopped || rec.active < 0)
        return;
    if (rec.attempts && cfg.policy == 2 && !rec.rolled && rec.previous >= 0) {
        if (!activate(rec.previous, true, true))
            onFault(lastError);
        return;
    }
    live = prepare(rec.active, Source::Active);
    started = device.now();
    if (!live)
        onFault(lastError);
}
void pauseGateway() {
    Guard guard(control);
    pausedForUpdate = true;
    stopPreview();
    detach(live);
}
void resumeGateway() {
    Guard guard(control);
    Guard g(core);
    xQueueReset(input);
    if (*cfg.verifier && !live && !retryAt)
        startProject();
    serviceReady = !!*cfg.verifier;
    pausedForUpdate = false;
}
void lifecycle() {
    Guard guard(control);
    if (!serviceReady || pausedForUpdate)
        return;
    if (preview && (device.now() > previewUntil || !preview->run(24)))
        stopPreview();
    if (live) {
        if (!live->run(96)) {
            onFault(live->error);
            return;
        }
        if (rec.attempts && device.now() - started > 60000000) {
            Record r = rec;
            r.attempts = 0;
            r.rolled = false;
            commit(r);
        }
    }
    if (!live && retryAt && device.now() >= retryAt) {
        retryAt = 0;
        bool roll = cfg.policy == 2;
        if (!activate(roll ? rec.previous : rec.active, roll, true)) {
            if (roll) {
                auto r = rec;
                r.stopped = true;
                commit(r);
            } else
                onFault(lastError);
        }
    }
}
cJSON *projects(const char *action, cJSON *body, const char *&err) {
    Guard guard(control);
    auto is = [&](const char *s) { return !strcmp(action, s); };
    bool read = is("project") || is("status");
    if (!read && val(body, "revision") != int(rec.revision)) {
        err = "revision changed, reload";
        return nullptr;
    }
    int draft = rec.draft >= 0 ? rec.draft : rec.active;
    if (is("save")) {
        if (!saveDraft(cJSON_GetObjectItemCaseSensitive(body, "files"))) {
            err = "invalid modules, full storage or bundle over 64 KiB";
            return nullptr;
        }
        stopPreview();
        draft = rec.draft;
    } else if (is("check") || is("preview")) {
        stopPreview();
        Runtime *p = prepare(draft, Source::Preview, is("check"));
        if (!p) {
            err = lastError;
            return nullptr;
        }
        if (is("check"))
            delete p;
        else {
            Guard g(core);
            preview = p;
            previewUntil = device.now() + 120000000;
        }
    } else if (is("end-preview"))
        stopPreview();
    else if (is("activate") || is("rollback") || is("restart")) {
        if (!activate(is("rollback") ? rec.previous : is("restart") ? rec.active : draft, is("rollback"))) {
            err = lastError;
            return nullptr;
        }
    } else if (is("stop")) {
        auto r = rec;
        r.stopped = true;
        r.revision++;
        if (!commit(r)) {
            err = "storage error";
            return nullptr;
        }
        retryAt = 0;
        detach(live);
        stopPreview();
    } else if (!read) {
        err = "unknown action";
        return nullptr;
    }
    auto *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "revision", rec.revision);
    cJSON_AddNumberToObject(o, "active", rec.active);
    cJSON_AddNumberToObject(o, "previous", rec.previous);
    cJSON_AddNumberToObject(o, "draft", rec.draft);
    cJSON_AddBoolToObject(o, "running", live != nullptr);
    cJSON_AddBoolToObject(o, "preview", preview != nullptr);
    cJSON_AddStringToObject(o, "fault", rec.fault);
    cJSON_AddNumberToObject(o, "attempts", rec.attempts);
    if (is("project")) {
        int idx = val(body, "slot", draft);
        if (idx >= 0 && (idx == draft || idx == rec.previous || idx == rec.active)) {
            auto files = getFiles(idx);
            if (files)
                cJSON_AddItemToObject(o, "files", files);
        }
    }
    if (live) {
        Guard g(core);
        cJSON_AddNumberToObject(o, "lua_bytes", live->mem.used);
        cJSON_AddNumberToObject(o, "lua_peak", live->mem.peak);
        cJSON_AddNumberToObject(o, "drops", live->stats.drops);
        cJSON_AddNumberToObject(o, "gaps", live->stats.gaps);
        cJSON_AddNumberToObject(o, "replacements", live->stats.replaced);
        cJSON_AddNumberToObject(o, "expired", live->stats.expired);
        cJSON_AddNumberToObject(o, "missed", live->stats.missed);
        cJSON_AddNumberToObject(o, "events", live->stats.events);
    }
    return o;
}
