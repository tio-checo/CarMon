#ifndef __LOG_UPLOAD_H
#define __LOG_UPLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define	LOG_UPLOAD_BATCH_SIZE	32768

/*
 * Initialize HTTPS upload from port_task() after DLFS initialization.
 * Obtain the upload device ID from the mounted SD card.
 *
 * Returns ESP_OK when started, disabled in menuconfig or when
 * the SD card has no valid device ID,
 * ESP_ERR_INVALID_ARG for invalid configuration,
 * ESP_ERR_INVALID_STATE if already started, or ESP_ERR_NO_MEM.
 */
extern esp_err_t log_upload_init(void);

/* One server-confirmed cursor; owned by the HTTPS task. */
typedef struct {
	bool have_inode;
	uint32_t inode;
	uint64_t offset;
	uint32_t next_batch;	/* Zero means batch numbers are exhausted. */
} log_upload_progress_t;

/* PSRAM SD reply; error uses errno codes, len may be zero at log end. */
typedef struct {
	uint32_t inode;
	uint32_t number;
	uint64_t ctime;
	uint64_t offset;
	int error;
	size_t len;
	char data[LOG_UPLOAD_BATCH_SIZE];
} log_upload_batch_t;

/*
 * Fetch the confirmed position from progress.php.
 * Call from HTTPS task context; the operation may block.
 * The output remains unchanged on failure.
 *
 * Returns:
 *   ESP_OK                    Position successfully received.
 *   ESP_ERR_INVALID_ARG       NULL output or invalid progress URL.
 *   ESP_ERR_INVALID_STATE     Upload disabled or WiFi disconnected.
 *   ESP_ERR_NO_MEM            HTTP client/header allocation failed.
 *   ESP_ERR_INVALID_RESPONSE  Unexpected HTTP status or invalid,
 *                             incomplete or oversized response.
 *   ESP_FAIL                  Reading headers or response failed.
 * Other HTTP/TLS errors are propagated.
 */
extern esp_err_t log_upload_get_progress(log_upload_progress_t *);

/* Take a read request and copy its cursor without waiting. */
extern bool log_upload_take_progress(log_upload_progress_t *);

/*
 * Signal that the shared buffer is ready, including empty/error replies.
 * Keep it unchanged until the next progress request is consumed.
 * Returns FALSE if invalid or the ready semaphore is already set.
 */
extern bool log_upload_publish_batch(const log_upload_batch_t *);

/* Return the PSRAM buffer to the DLFS reader, or NULL if not initialized. */
extern log_upload_batch_t *log_upload_get_batch_buffer(void);

/* Read up to twenty upload sectors from port_task(), outside diagnostics. */
extern void log_upload_svc(void);
#endif /* __LOG_UPLOAD_H */

