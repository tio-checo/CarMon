/*********************************************************************
 *
 * Automatic firmware update over HTTPS.
 *
 *********************************************************************/

#ifndef __OTA_H
#define	__OTA_H

#include "esp_err.h"

/*
 * Initialize automatic firmware update.
 *
 * Returns:
 *   ESP_OK                Initialization successful or OTA disabled.
 *   ESP_ERR_INVALID_ARG   Invalid OTA configuration.
 *   ESP_ERR_NO_MEM        Cannot create OTA task.
 */
extern esp_err_t ota_init(void);

#endif /* __OTA_H */
