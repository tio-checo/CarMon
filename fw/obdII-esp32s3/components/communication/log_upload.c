/*
 * Transfer a PSRAM DLFS batch between the DLFS reader and HTTPS.
 * Only port_task() accesses DLFS; this task retains each batch until success.
 */

#include "log_upload.h"
#include "sdkconfig.h"

#ifdef CONFIG_CARMON_UPLOAD_ENABLE

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"

#include "dlfs.h"
#include "wifi.h"

#define	LOG_UPLOAD_STACK_SIZE	8192
#define	LOG_UPLOAD_PRIORITY	3
#define	LOG_UPLOAD_RETRY_MS	5000

#define	LOG_UPLOAD_TIME_MIN	1704067200LL	/* 2024-01-01 UTC */
static const char *log_upload_tag = "log_upload";
static bool log_upload_started;

/* Upload device ID obtained from the SD card at startup. */
static char log_upload_device_id[DLFS_DEVICE_ID_SIZE];

/* The read-request semaphore protects handoff of the server cursor. */
static log_upload_progress_t log_upload_requested_progress;
static SemaphoreHandle_t log_upload_read_request;
static StaticSemaphore_t log_upload_read_control;

/* The reader hands the PSRAM buffer to HTTPS through batch-ready. */
static log_upload_batch_t *log_upload_batch_buffer;
static SemaphoreHandle_t log_upload_batch_ready;
static StaticSemaphore_t log_upload_batch_control;

/* local functions */

/* Send one immutable pending batch; the caller retains it until success. */
static esp_err_t
log_upload_send(esp_http_client_handle_t client,
    const log_upload_batch_t *batch)
{
	char inode[11], ctime[21], number[9];
	const struct {
		const char *name;
		const char *value;
	} headers[] = {
		{ "Authorization", "Bearer " CONFIG_CARMON_UPLOAD_TOKEN },
		{ "Content-Type", "text/csv" },
		{ "X-Device-ID", log_upload_device_id },
		{ "X-DLFS-Inode", inode },
		{ "X-DLFS-CTime", ctime },
		{ "X-Batch-ID", number },
	};
	esp_err_t err;
	size_t i;
	int status = 0;

	(void)snprintf(inode, sizeof (inode), "%" PRIu32, batch->inode);
	(void)snprintf(ctime, sizeof (ctime), "%" PRIu64, batch->ctime);
	(void)snprintf(number, sizeof (number), "%08" PRIu32, batch->number);
	for (i = 0; i < sizeof (headers) / sizeof (headers[0]); i++) {
		err = esp_http_client_set_header(client,
		    headers[i].name, headers[i].value);
		if (err != ESP_OK) {
			goto out;
		}
	}
	err = esp_http_client_set_post_field(client, batch->data,
	    (int)batch->len);
	if (err != ESP_OK) {
		goto out;
	}
	err = esp_http_client_perform(client);
	if (err == ESP_OK) {
		status = esp_http_client_get_status_code(client);
		if (status != 200 && status != 201) {
			err = ESP_ERR_INVALID_RESPONSE;
		}
	}
out:
	ESP_LOGI(log_upload_tag, "Upload: inode=%" PRIu32
	    ", offset=%" PRIu64 ", batch=%s, bytes=%u: %s, HTTP=%d",
	    batch->inode, batch->offset, number, (unsigned int)batch->len,
	    esp_err_to_name(err), status);

	/* Release TLS memory before the next progress.php request. */
	(void)esp_http_client_close(client);
	return (err);
}

/*
 * Request one SD batch at a time and retain it until acknowledged.
 * Only port_task() reads DLFS; this task performs all HTTPS operations.
 * Failed POSTs reuse exactly the same inode, number and CSV bytes.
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
	const log_upload_batch_t *batch = log_upload_batch_buffer;
	log_upload_progress_t progress;
	uint32_t inode;
	bool valid;
	esp_http_client_handle_t client;
	esp_err_t err;

	(void)arg;
	ESP_LOGI(log_upload_tag, "Waiting for WiFi and system UTC");
	while ((client = esp_http_client_init(&config)) == NULL) {
		ESP_LOGW(log_upload_tag, "Cannot allocate HTTPS client");
		vTaskDelay(pdMS_TO_TICKS(LOG_UPLOAD_RETRY_MS));
	}

	for (;;) {
		while (!wifi_is_connected() ||
		    time(NULL) < LOG_UPLOAD_TIME_MIN) {
			vTaskDelay(pdMS_TO_TICKS(1000));
		}

		err = log_upload_get_progress(&progress);
		if (err != ESP_OK) {
			ESP_LOGW(log_upload_tag,
			    "Cannot read server progress: %s",
			    esp_err_to_name(err));
			goto pause;
		}

		inode = progress.have_inode ? progress.inode : 0;

		/* Give the reader the cursor and exclusive buffer ownership. */
		log_upload_requested_progress = progress;
		(void)xSemaphoreGive(log_upload_read_request);

		/* Only HTTPS waits; port_task() polls the request semaphore. */
		while (xSemaphoreTake(log_upload_batch_ready,
		    portMAX_DELAY) != pdTRUE) {
			/* Keep waiting for the outstanding read request. */
		}
		if (batch->error != 0) {
			ESP_LOGW(log_upload_tag, "DLFS read failed: error=%d",
			    batch->error);
			goto pause;
		}
		if (batch->len == 0) {
			goto pause;
		}
		if (batch->inode == inode) {
			valid = batch->offset == progress.offset &&
			    batch->number == progress.next_batch;
		} else {
			/* A successor log starts with its first CSV batch. */
			valid = batch->inode > inode && batch->offset == 0 &&
			    batch->number == 1;
		}
		if (!valid || batch->number == 0 ||
		    batch->len > sizeof (batch->data) ||
		    batch->data[batch->len - 1] != '\n') {
			ESP_LOGE(log_upload_tag, "Invalid DLFS batch response");
			goto pause;
		}

		for (;;) {
			if (wifi_is_connected() &&
			    time(NULL) >= LOG_UPLOAD_TIME_MIN &&
			    log_upload_send(client, batch) == ESP_OK) {
				break;
			}
			vTaskDelay(pdMS_TO_TICKS(LOG_UPLOAD_RETRY_MS));
		}
		/*
		 * The next request returns buffer ownership to the reader.
		 * Fetch the confirmed position only after a successful POST.
		 */
		continue;
pause:
		vTaskDelay(pdMS_TO_TICKS(LOG_UPLOAD_RETRY_MS));
	}
}

/*
 * Decode the server cursor without changing the caller's state on error.
 * A missing session is distinct from the valid inode number zero.
 */
static esp_err_t
log_upload_parse_progress(const char *data, size_t len,
    log_upload_progress_t *progress)
{
	log_upload_progress_t result = { 0 };
	const cJSON *device, *inode, *offset, *batch;
	const char *end;
	cJSON *root;
	esp_err_t err = ESP_ERR_INVALID_RESPONSE;
	size_t i;

	root = cJSON_ParseWithLengthOpts(data, len + 1, &end, 1);
	if (root == NULL) {
		return (ESP_ERR_INVALID_RESPONSE);
	}
	if (!cJSON_IsObject(root) || end != data + len) {
		goto out;
	}
	device = cJSON_GetObjectItemCaseSensitive(root, "device");
	inode = cJSON_GetObjectItemCaseSensitive(root, "inode");
	offset = cJSON_GetObjectItemCaseSensitive(root, "offset");
	batch = cJSON_GetObjectItemCaseSensitive(root, "next_batch");

	if (!cJSON_IsString(device) ||
	    strcmp(device->valuestring, log_upload_device_id) != 0) {
		goto out;
	}

	/* cJSON uses double; accept only exactly representable integers. */
	if (!cJSON_IsNumber(offset) ||
	    !(offset->valuedouble >= 0.0 &&
	    offset->valuedouble <= 9007199254740991.0) ||
	    floor(offset->valuedouble) != offset->valuedouble) {
		goto out;
	}
	result.offset = (uint64_t)offset->valuedouble;
	if (!cJSON_IsNull(inode)) {
		if (!cJSON_IsNumber(inode) ||
		    !(inode->valuedouble >= 0.0 &&
		    inode->valuedouble <= UINT32_MAX) ||
		    floor(inode->valuedouble) != inode->valuedouble) {
			goto out;
		}
		result.have_inode = true;
		result.inode = (uint32_t)inode->valuedouble;
	}
	if (cJSON_IsString(batch)) {
		if (strlen(batch->valuestring) != 8 ||
		    strspn(batch->valuestring, "0123456789") != 8) {
			goto out;
		}
		for (i = 0; i < 8; i++) {
			result.next_batch = result.next_batch * 10 +
			    (uint32_t)(batch->valuestring[i] - '0');
		}
		if (result.next_batch == 0) {
			goto out;
		}
	} else if (!cJSON_IsNull(batch) || !result.have_inode) {
		goto out;
	}
	if (!result.have_inode &&
	    (result.offset != 0 || result.next_batch != 1)) {
		goto out;
	}
	*progress = result;
	err = ESP_OK;
out:
	cJSON_Delete(root);
	return (err);
}

#endif /* CONFIG_CARMON_UPLOAD_ENABLE */

/* Initialize both directions before creating the HTTPS task. */
esp_err_t
log_upload_init(void)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	const char *device;

	if (log_upload_started) {
		return (ESP_ERR_INVALID_STATE);
	}

	/*
	 * Obtain the upload device ID from the DLFS superblock.
	 * Leave upload disabled if the card has no valid device ID.
	 */
	device = dlfs_get_device_id();
	if (device == NULL) {
		ESP_LOGW(log_upload_tag,
		    "SD card device ID unavailable, upload disabled");
		return (ESP_OK);
	}

	if (strncmp(CONFIG_CARMON_UPLOAD_URL, "https://", 8) != 0 ||
	    CONFIG_CARMON_UPLOAD_URL[8] == '\0' ||
	    strncmp(CONFIG_CARMON_UPLOAD_PROGRESS_URL, "https://", 8) != 0 ||
	    CONFIG_CARMON_UPLOAD_PROGRESS_URL[8] == '\0' ||
	    CONFIG_CARMON_UPLOAD_TOKEN[0] == '\0' ||
	    strpbrk(CONFIG_CARMON_UPLOAD_TOKEN, "\r\n") != NULL) {
		return (ESP_ERR_INVALID_ARG);
	}

	/*
	 * DLFS has already validated the device ID.
	 * Keep a private copy for the lifetime of the HTTPS task.
	 */
	memcpy(log_upload_device_id, device, strlen(device) + 1);

	ESP_LOGI(log_upload_tag, "Device ID: %s", log_upload_device_id);

	/* Do not consume internal RAM if PSRAM is absent or exhausted. */
	log_upload_batch_buffer = heap_caps_calloc(1,
	    sizeof (*log_upload_batch_buffer),
	    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
	if (log_upload_batch_buffer == NULL) {
		return (ESP_ERR_NO_MEM);
	}

	log_upload_read_request = xSemaphoreCreateBinaryStatic(
	    &log_upload_read_control);
	if (log_upload_read_request == NULL) {
		goto fail;
	}
	log_upload_batch_ready = xSemaphoreCreateBinaryStatic(
	    &log_upload_batch_control);
	if (log_upload_batch_ready == NULL) {
		vSemaphoreDelete(log_upload_read_request);
		log_upload_read_request = NULL;
		goto fail;
	}
	if (xTaskCreatePinnedToCore(log_upload_task, "log_upload",
	    LOG_UPLOAD_STACK_SIZE, NULL, LOG_UPLOAD_PRIORITY, NULL, 0) !=
	    pdPASS) {
		vSemaphoreDelete(log_upload_batch_ready);
		log_upload_batch_ready = NULL;
		vSemaphoreDelete(log_upload_read_request);
		log_upload_read_request = NULL;
		goto fail;
	}
	log_upload_started = true;
#endif
	return (ESP_OK);

#ifdef CONFIG_CARMON_UPLOAD_ENABLE
fail:
	heap_caps_free(log_upload_batch_buffer);
	log_upload_batch_buffer = NULL;
	return (ESP_ERR_NO_MEM);
#endif
}

/*
 * Fetch the confirmed server cursor from HTTPS task context.
 * The result is published only after a complete, valid HTTP 200 response.
 */
esp_err_t
log_upload_get_progress(log_upload_progress_t *progress)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	const char *url = CONFIG_CARMON_UPLOAD_PROGRESS_URL;
	const esp_http_client_config_t config = {
		.url = url,
		.method = HTTP_METHOD_GET,
		.crt_bundle_attach = esp_crt_bundle_attach,
		.timeout_ms = 10000,
		.disable_auto_redirect = true,
	};

	esp_http_client_handle_t client;
	esp_err_t err;
	char response[512];
	int len, status = 0;

	if (progress == NULL || strncmp(url, "https://", 8) != 0 ||
	    url[8] == '\0') {
		return (ESP_ERR_INVALID_ARG);
	}

	if (log_upload_device_id[0] == '\0' ||
	    !wifi_is_connected()) {
		return (ESP_ERR_INVALID_STATE);
	}

	client = esp_http_client_init(&config);
	if (client == NULL) {
		return (ESP_ERR_NO_MEM);
	}
	err = esp_http_client_set_header(client, "Authorization",
	    "Bearer " CONFIG_CARMON_UPLOAD_TOKEN);
	if (err != ESP_OK) {
		goto out;
	}

	err = esp_http_client_set_header(client, "X-Device-ID",
	    log_upload_device_id);
	if (err != ESP_OK) {
		goto out;
	}
	err = esp_http_client_open(client, 0);
	if (err != ESP_OK) {
		goto out;
	}
	if (esp_http_client_fetch_headers(client) < 0) {
		err = ESP_FAIL;
		goto out;
	}
	status = esp_http_client_get_status_code(client);
	if (status != 200) {
		err = ESP_ERR_INVALID_RESPONSE;
		goto out;
	}
	len = esp_http_client_read_response(client, response,
	    sizeof (response) - 1);
	if (len < 0) {
		err = ESP_FAIL;
		goto out;
	}
	if (!esp_http_client_is_complete_data_received(client)) {
		err = ESP_ERR_INVALID_RESPONSE;
		goto out;
	}
	response[len] = '\0';
	err = log_upload_parse_progress(response, (size_t)len, progress);
out:
	ESP_LOGI(log_upload_tag, "Progress: %s, HTTP=%d",
	    esp_err_to_name(err), status);
	(void)esp_http_client_cleanup(client);
	return (err);
#else
	(void)progress;
	return (ESP_ERR_INVALID_STATE);
#endif
}

/* Copy the latest server cursor to port_task() without waiting. */
bool
log_upload_take_progress(log_upload_progress_t *progress)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	if (!log_upload_started || progress == NULL ||
	    log_upload_read_request == NULL ||
	    xSemaphoreTake(log_upload_read_request, 0) != pdTRUE) {
		return (false);
	}
	*progress = log_upload_requested_progress;
	return (true);
#else
	(void)progress;
	return (false);
#endif
}

/*
 * Signal a complete reply, including empty batches and read errors.
 * Keep its contents unchanged until the next progress request is consumed.
 */
bool
log_upload_publish_batch(const log_upload_batch_t *batch)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	return (log_upload_started && batch != NULL &&
	    batch == log_upload_batch_buffer &&
	    batch->len <= sizeof (batch->data) &&
	    log_upload_batch_ready != NULL &&
	    xSemaphoreGive(log_upload_batch_ready) == pdTRUE);
#else
	(void)batch;
	return (false);
#endif
}

/* Return the single batch buffer; only the DLFS reader may modify it. */
log_upload_batch_t *
log_upload_get_batch_buffer(void)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	return (log_upload_started ? log_upload_batch_buffer : NULL);
#else
	return (NULL);
#endif
}
