/*********************************************************************
 *
 * Wi-Fi station connection or standalone access point.
 *
 *********************************************************************/

#ifndef __WIFI_H
#define __WIFI_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Initialize station and start connecting to specified network.
 * Driver copies credentials before returning, without saving them to NVS.
 * Call once, from a task. Password must contain 8 to 63 bytes.
 */
extern esp_err_t wifi_init(const char *, const char *);

/*
 * As above, with an optional backup SSID and password.
 * A NULL or empty backup SSID selects single-network operation.
 * An invalid backup profile is ignored with a warning.
 */
extern esp_err_t wifi_init_backup(const char *, const char *,
    const char *, const char *);

/*
 * Start a WPA2 access point (192.168.4.1), without saving credentials to NVS.
 * SSID must contain 1 to 32 bytes; password 8 to 63 bytes.
 * Call once from a task, as an alternative to wifi_init().
 */
extern esp_err_t wifi_ap_init(const char *, const char *);

/* True when station has IPv4, or the access point is started. Nonblocking. */
extern bool wifi_is_connected(void);

/*
 * Changes on connection loss, obtaining an address, or AP start/stop.
 * Allows a transport to detect even a disconnect followed by a quick reconnect.
 */
extern uint32_t wifi_get_generation(void);

#endif /* __WIFI_H */
