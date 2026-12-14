#ifndef __LOG_UPLOAD_H
#define __LOG_UPLOAD_H

#include <stddef.h>
#include "esp_err.h"

#define	LOG_UPLOAD_RECORD_MAX	150

/*
 * Initialize before any producer starts, from port_task() network startup.
 * Returns ESP_OK when started or disabled in menuconfig,
 * ESP_ERR_INVALID_ARG for invalid configuration,
 * ESP_ERR_INVALID_STATE if already started, or ESP_ERR_NO_MEM.
 */
extern esp_err_t log_upload_init(void);

/*
 * Copy one complete CSV record, including its final newline, without waiting.
 * Call from task context after log_upload_init(); no terminating NUL is needed.
 * Returns ESP_OK if queued, ESP_ERR_TIMEOUT if full,
 * ESP_ERR_INVALID_ARG for invalid data or length, or ESP_ERR_INVALID_STATE
 * if uploading is disabled or initialization has not succeeded.
 */
extern esp_err_t log_upload_enqueue(const char *, size_t);

#endif /* __LOG_UPLOAD_H */
