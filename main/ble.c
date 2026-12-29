#include "ble.h"
#include <stdatomic.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char name[] = "T2CAN-OBD";
static const ble_uuid16_t service = BLE_UUID16_INIT(0xfff0);
static uint16_t notify_handle;
static uint8_t address_type;
static atomic_bool synced, subscribed, accepting;
static struct ble_gap_event_listener listener;
static atomic_uint active, counter;
typedef struct {
    uint32_t session;
    uint16_t len;
    uint8_t bytes[256];
} Write;
static QueueHandle_t writes;

// NimBLE callbacks only copy fragments. The adapter task handles commands and timing.
static int access_chr(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctx, void *arg) {
    if (ctx->op != BLE_GATT_ACCESS_OP_WRITE_CHR)
        return BLE_ATT_ERR_READ_NOT_PERMITTED;
    Write msg = {.session = atomic_load(&active)};
    if (!accepting || !msg.session || (uint16_t)msg.session != conn || !subscribed)
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    if (ble_hs_mbuf_to_flat(ctx->om, msg.bytes, sizeof msg.bytes, &msg.len) != 0)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (!xQueueSend(writes, &msg, 0)) {
        // Never concatenate the surviving halves of a dropped request.
        obd_ble_drop();
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}
static const struct ble_gatt_chr_def chars[] = {{.uuid = BLE_UUID16_DECLARE(0xfff1),
                                                 .access_cb = access_chr,
                                                 .flags = BLE_GATT_CHR_F_NOTIFY,
                                                 .val_handle = &notify_handle},
                                                {.uuid = BLE_UUID16_DECLARE(0xfff2),
                                                 .access_cb = access_chr,
                                                 .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
                                                {0}};
static const struct ble_gatt_svc_def services[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &service.u, .characteristics = chars}, {0}};
// A remote feature exchange may be delayed or unsuccessful even when GATT
// is already usable. Bind to the actual connection that enabled FFF1.
static void connection(uint16_t conn) {
    if (!accepting) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    if (!active || (uint16_t)active != conn) {
        subscribed = false;
        active = (((++counter & 0x7fffU) + 1U) << 16) | conn;
    }
}
static int gap_event(struct ble_gap_event *ev, void *arg) {
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (!ev->connect.status)
            connection(ev->connect.conn_handle);
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (ev->subscribe.attr_handle == notify_handle) {
            if (ev->subscribe.cur_notify)
                connection(ev->subscribe.conn_handle);
            subscribed = ev->subscribe.cur_notify && accepting;
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        active = 0;
        subscribed = false;
        break;
    }
    return 0;
}
static void reset(int reason) {
    synced = false;
    active = 0;
    subscribed = false;
}
static void sync_host(void) {
    synced = ble_hs_util_ensure_addr(0) == 0 && ble_hs_id_infer_auto(0, &address_type) == 0;
}
static void run(void *unused) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}
bool obd_ble_init(void) {
    writes = xQueueCreate(10, sizeof(Write));
    if (!writes || nimble_port_init() != ESP_OK)
        return false;
    ble_hs_cfg.reset_cb = reset;
    ble_hs_cfg.sync_cb = sync_host;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_svc_gap_device_name_set(name) || ble_gatts_count_cfg(services) || ble_gatts_add_svcs(services))
        return false;
    if (ble_gap_event_listener_register(&listener, gap_event, NULL) != 0)
        return false;
    nimble_port_freertos_init(run);
    return true;
}
bool obd_ble_ready(void) {
    return synced;
}
bool obd_ble_subscribed(void) {
    return subscribed;
}
uint32_t obd_ble_session(void) {
    return active;
}
void obd_ble_drop(void) {
    uint32_t session = atomic_exchange(&active, 0);
    subscribed = false;
    if (session)
        ble_gap_terminate((uint16_t)session, BLE_ERR_REM_USER_CONN_TERM);
}
bool obd_ble_advertise(bool enable) {
    accepting = enable;
    if (!synced)
        return false;
    if (!enable) {
        if (ble_gap_adv_active())
            ble_gap_adv_stop();
        return false;
    }
    if (active)
        return false;
    if (ble_gap_adv_active())
        return true;
    struct ble_hs_adv_fields f = {0};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids16 = &service;
    f.num_uuids16 = 1;
    f.uuids16_is_complete = 1;
    f.name = (uint8_t *)name;
    f.name_len = strlen(name);
    f.name_is_complete = 1;
    struct ble_gap_adv_params p = {0};
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    return !ble_gap_adv_set_fields(&f) &&
           !ble_gap_adv_start(address_type, NULL, BLE_HS_FOREVER, &p, NULL, NULL);
}
int obd_ble_read(uint32_t session, uint8_t *bytes) {
    Write w;
    while (xQueueReceive(writes, &w, 0)) {
        if (session == w.session && active == session) {
            memcpy(bytes, w.bytes, w.len);
            return w.len;
        }
    }
    return 0;
}
bool obd_ble_write(uint32_t session, const char *data, unsigned len) {
    // Stay within the default ATT payload even when the central requests a larger MTU.
    unsigned retries = 0;
    while (len) {
        if (!subscribed || !session || active != session)
            return false;
        int n = len > 20 ? 20 : len;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(data, n);
        if (!om || ble_gatts_notify_custom((uint16_t)session, notify_handle, om)) {
            if (++retries >= 30)
                return false;
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        retries = 0;
        data += n;
        len -= n;
    }
    return true;
}
