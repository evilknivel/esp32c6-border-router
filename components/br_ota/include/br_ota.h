/*
 * One-click OTA for the ESP32-C6 border router: an HTTP page on CONFIG_BR_OTA_HTTP_PORT
 * that installs the latest GitHub release or an uploaded .ota.bin.
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Register the OTA web server. It starts once the backbone interface has an IPv4 address,
 * and marks the running image as valid (cancelling a pending rollback) at that point.
 * Call after esp_event_loop_create_default().
 */
esp_err_t br_ota_start(void);

#ifdef __cplusplus
}
#endif
