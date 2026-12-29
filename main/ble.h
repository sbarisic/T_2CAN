#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
bool obd_ble_init(void);
bool obd_ble_ready(void);
bool obd_ble_subscribed(void);
bool obd_ble_advertise(bool enable);
uint32_t obd_ble_session(void);
void obd_ble_drop(void);
int obd_ble_read(uint32_t session, uint8_t *bytes);
bool obd_ble_write(uint32_t session, const char *data, unsigned len);
#ifdef __cplusplus
}
#endif
