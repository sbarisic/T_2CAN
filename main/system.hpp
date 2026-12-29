#pragma once
#include "gateway.hpp"
#include <atomic>
#include <string>
#include <memory>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "esp_timer.h"
#include "esp_log.h"

using namespace gw;
using Guard = std::lock_guard<std::recursive_mutex>;
struct Config {
    uint32_t version = 1, bitrate[2] = {500000, 500000};
    bool listen[2] = {true, true}, external = false;
    uint8_t policy = 0, retries = 2;
    uint16_t delay = 3;
    char ssid[33]{}, pass[65]{}, setup[25]{};
    char salt[33]{}, verifier[65]{};
};
struct Status {
    std::atomic<uint32_t> rx{}, tx{}, error{}, lost{}, overflow{}, busOff{};
    std::atomic<bool> ready{};
};
extern Status status[2];
extern Config cfg;
extern std::atomic<bool> pausedForUpdate, serviceReady;
extern bool migrateV1, initializedBoard;
extern std::atomic<bool> restartPending;
void checkStorage(bool valid);
extern char tlsCert[2048], tlsKey[1024], tlsFingerprint[68];
void initFirmware();
void confirmFirmware();
void pauseGateway();
void resumeGateway();
void registerFirmware(void *server);
bool httpAuthorized(void *req);
bool httpSameOrigin(void *req);
extern std::recursive_mutex core, control;
extern QueueHandle_t input;
extern std::atomic<uint32_t> gapMask;
struct Entry {
    Time at;
    Frame f;
    char kind[20], msg[112];
    Source src;
    bool frame;
};
struct Device : Port {
    Time now() override { return esp_timer_get_time(); }
    bool transmit(const Frame &f, Source s) override;
    bool reserved(Key k) const override;
    void log(Source, const char *, const char *, const Frame * = nullptr) override;
    bool enabled(uint8_t b) override {
        return serviceReady && !pausedForUpdate && b < 2 && status[b].ready && !cfg.listen[b];
    }
};
extern Device device;
extern Runtime *live, *preview;
extern const char demo[] asm("_binary_project_json_start");
void setupBoard();
bool canCounters(int bus, int &tx, int &rx);
void trackElmTx(int bus, uint32_t command, bool confirm);
int elmTxState(int bus, uint32_t command);
void cancelWork();
void recoverBoard(int bus);
bool validRate(int b, int r);
void setupNetwork();
void registerCapture(void *server);
bool captureAuthorized(const char *token);
void captureRx(const Frame &f);
void captureTx(const Frame &f, bool ok);
void captureGap(int bus);
void captureStatus(cJSON *status);
void setupStore();
bool storeConfig(const Config &);
bool authenticate(const char *);
bool setPassword(const char *);
void token(char *dest, int n);
void lifecycle();
void startProject();
cJSON *projects(const char *action, cJSON *body, const char *&err);
cJSON *api(const char *action, cJSON *body, const char *&err);
cJSON *snapshot(uint32_t &cursor, int bus, int id, int limit);
uint32_t logHead();
const char *str(cJSON *o, const char *key, const char *def = "");
int val(cJSON *o, const char *key, int def = -1);
bool flag(cJSON *o, const char *key, bool def = false);
void stopPreview();
void clearDiagnostics();
