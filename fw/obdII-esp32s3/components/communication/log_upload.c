/*
 * Copy CSV records through a bounded queue and upload complete batches.
 * All HTTPS operations run in this module's task, independently of DLFS.
 */

#include "log_upload.h"
#include "sdkconfig.h"

#ifdef CONFIG_CARMON_UPLOAD_ENABLE

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "wifi.h"

#define	LOG_UPLOAD_STACK_SIZE	8192
#define	LOG_UPLOAD_PRIORITY	3
#define	LOG_UPLOAD_RETRY_MS	5000
#define	LOG_UPLOAD_TIME_MIN	1704067200LL	/* 2024-01-01 UTC */
#define	LOG_UPLOAD_QUEUE_SIZE	128
#define	LOG_UPLOAD_BATCH_SIZE	4096
#define	LOG_UPLOAD_BATCH_MS	1000
#define	LOG_UPLOAD_BATCH_MAX	99999999U

/* Queue items own their bytes; the producer can reuse its buffer at once. */
typedef struct {
	uint16_t len;
	char data[LOG_UPLOAD_RECORD_MAX];
} log_upload_record_t;

static const char *log_upload_tag = "log_upload";
static bool log_upload_started;
static QueueHandle_t log_upload_queue;
static StaticQueue_t log_upload_queue_control;
static uint8_t log_upload_queue_storage[
    LOG_UPLOAD_QUEUE_SIZE * sizeof (log_upload_record_t)];

/* Owned only by the upload task; keep this buffer off the TLS task stack. */
static char log_upload_batch[LOG_UPLOAD_BATCH_SIZE];

_Static_assert(LOG_UPLOAD_RECORD_MAX <= LOG_UPLOAD_BATCH_SIZE,
    "An upload record must fit into one batch");

/*
 * Create obd-YYYYMMDDHHMMSS from system UTC.
 * The caller must provide at least 19 bytes, including the final NUL.
 */
static void
log_upload_new_session(char *session)
{
	struct tm utc;
	time_t now;

	for (;;) {
		now = time(NULL);
		if (now >= LOG_UPLOAD_TIME_MIN &&
		    gmtime_r(&now, &utc) != NULL &&
		    strftime(session, 19, "obd-%Y%m%d%H%M%S", &utc) == 18) {
			break;
		}
		ESP_LOGW(log_upload_tag, "Waiting for valid session UTC");
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
	ESP_LOGI(log_upload_tag, "Session=%s", session);
}

/*
 * Wait for the first record, then collect for at most one second.
 * Leave a record queued if it cannot fit; never split a CSV line.
 * This function is the queue's only consumer.
 */
static size_t
log_upload_collect(void)
{
	log_upload_record_t record;
	TickType_t started, elapsed, remaining;
	size_t len;

	if (xQueueReceive(log_upload_queue, &record, portMAX_DELAY) != pdTRUE) {
		return (0);
	}
	memcpy(log_upload_batch, record.data, record.len);
	len = record.len;
	started = xTaskGetTickCount();

	while (len < sizeof (log_upload_batch)) {
		elapsed = (TickType_t)(xTaskGetTickCount() - started);
		if (elapsed >= pdMS_TO_TICKS(LOG_UPLOAD_BATCH_MS)) {
			break;
		}
		remaining = pdMS_TO_TICKS(LOG_UPLOAD_BATCH_MS) - elapsed;
		if (xQueuePeek(log_upload_queue, &record, remaining) !=
		    pdTRUE) {
			break;
		}
		if (record.len > sizeof (log_upload_batch) - len) {
			break;
		}

		/* This task is the only consumer of the peeked record. */
		(void)xQueueReceive(log_upload_queue, &record, 0);
		memcpy(log_upload_batch + len, record.data, record.len);
		len += record.len;
	}
	return (len);
}

/*
 * Send a batch without taking ownership of its buffer.
 * The caller keeps its session, number and bytes unchanged until success.
 */
static esp_err_t
log_upload_send(esp_http_client_handle_t client, const char *session,
    uint32_t number, const char *data, size_t len)
{
	char batch[9];
	const struct {
		const char *name;
		const char *value;
	} headers[] = {
		{ "Authorization", "Bearer " CONFIG_CARMON_UPLOAD_TOKEN },
		{ "Content-Type", "text/csv" },
		{ "X-Device-ID", CONFIG_CARMON_UPLOAD_DEVICE_ID },
		{ "X-Session-ID", session },
		{ "X-Batch-ID", batch },
	};
	esp_err_t err;
	size_t i;
	int status = 0;

	(void)snprintf(batch, sizeof (batch), "%08" PRIu32, number);
	for (i = 0; i < sizeof (headers) / sizeof (headers[0]); i++) {
		err = esp_http_client_set_header(client,
		    headers[i].name, headers[i].value);
		if (err != ESP_OK) {
			goto out;
		}
	}

	err = esp_http_client_set_post_field(client, data, (int)len);
	if (err != ESP_OK) {
		goto out;
	}
	err = esp_http_client_perform(client);
	if (err == ESP_OK) {
		status = esp_http_client_get_status_code(client);
		if (status != 200 && status != 201) {
			err = ESP_FAIL;
		}
	}

out:
	ESP_LOGI(log_upload_tag, "Batch %s: %s, HTTP=%d, bytes=%u",
	    batch, esp_err_to_name(err), status, (unsigned int)len);
	if (err != ESP_OK) {
		(void)esp_http_client_close(client);
	}
	return (err);
}

/*
 * Keep one pending batch during outages. While sending or retrying it,
 * leave later records in the bounded queue; the producer never waits.
 */
static void
log_upload_task(void *arg)
{
	const esp_http_client_config_t config = {
		.url = CONFIG_CARMON_UPLOAD_URL,
		.method = HTTP_METHOD_POST,
		.crt_bundle_attach = esp_crt_bundle_attach,
		.timeout_ms = 10000,
		.disable_auto_redirect = true,
	};
	esp_http_client_handle_t client;
	char session[19];
	uint32_t number = 1;
	size_t len;

	(void)arg;
	ESP_LOGI(log_upload_tag, "Waiting for WiFi and system UTC");
	while (!wifi_is_connected() || time(NULL) < LOG_UPLOAD_TIME_MIN) {
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
	log_upload_new_session(session);

	/* Reuse the client and connection for the lifetime of this task. */
	while ((client = esp_http_client_init(&config)) == NULL) {
		ESP_LOGW(log_upload_tag, "Cannot allocate HTTPS client");
		vTaskDelay(pdMS_TO_TICKS(LOG_UPLOAD_RETRY_MS));
	}

	for (;;) {
		len = log_upload_collect();
		if (len == 0) {
			continue;
		}
		for (;;) {
			if (wifi_is_connected() && log_upload_send(client,
			    session, number, log_upload_batch, len) == ESP_OK) {
				break;
			}
			vTaskDelay(pdMS_TO_TICKS(LOG_UPLOAD_RETRY_MS));
		}

		/* The server accepts exactly eight decimal digits per batch. */
		if (number == LOG_UPLOAD_BATCH_MAX) {
			log_upload_new_session(session);
			number = 1;
		} else {
			number++;
		}
	}
}

#endif /* CONFIG_CARMON_UPLOAD_ENABLE */

/* Copy a complete record before the caller can reuse its formatting buffer. */
esp_err_t
log_upload_enqueue(const char *data, size_t len)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	log_upload_record_t record = { 0 };

	if (!log_upload_started) {
		return (ESP_ERR_INVALID_STATE);
	}
	if (data == NULL || len == 0 || len > sizeof (record.data) ||
	    data[len - 1] != '\n') {
		return (ESP_ERR_INVALID_ARG);
	}

	record.len = (uint16_t)len;
	memcpy(record.data, data, len);
	if (xQueueSend(log_upload_queue, &record, 0) != pdTRUE) {
		return (ESP_ERR_TIMEOUT);
	}
	return (ESP_OK);
#else
	(void)data;
	(void)len;
	return (ESP_ERR_INVALID_STATE);
#endif
}

/* Initialize synchronously before port_task() starts producing records. */
esp_err_t
log_upload_init(void)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	const char *device = CONFIG_CARMON_UPLOAD_DEVICE_ID;
	size_t len = strlen(device);

	if (log_upload_started) {
		return (ESP_ERR_INVALID_STATE);
	}
	if (strncmp(CONFIG_CARMON_UPLOAD_URL, "https://", 8) != 0 ||
	    CONFIG_CARMON_UPLOAD_URL[8] == '\0' ||
	    CONFIG_CARMON_UPLOAD_TOKEN[0] == '\0' ||
	    strpbrk(CONFIG_CARMON_UPLOAD_TOKEN, "\r\n") != NULL ||
	    len == 0 || len > 64 || !isalnum((unsigned char)device[0]) ||
	    strspn(device, "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789_-") != len) {
		return (ESP_ERR_INVALID_ARG);
	}

	log_upload_queue = xQueueCreateStatic(LOG_UPLOAD_QUEUE_SIZE,
	    sizeof (log_upload_record_t), log_upload_queue_storage,
	    &log_upload_queue_control);
	if (log_upload_queue == NULL) {
		return (ESP_ERR_NO_MEM);
	}
	if (xTaskCreatePinnedToCore(log_upload_task, "log_upload",
	    LOG_UPLOAD_STACK_SIZE, NULL, LOG_UPLOAD_PRIORITY, NULL, 0) !=
	    pdPASS) {
		vQueueDelete(log_upload_queue);
		log_upload_queue = NULL;
		return (ESP_ERR_NO_MEM);
	}
	log_upload_started = true;
#endif
	return (ESP_OK);
}
