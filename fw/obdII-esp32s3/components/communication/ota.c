/*********************************************************************
 *
 * Copyright(c) 2026, Tio(c)
 *
 * Automatic firmware update over HTTPS.
 *
 *********************************************************************/

#include "sdkconfig.h"
#include "ota.h"

#ifdef CONFIG_CARMON_OTA_ENABLE

#include <string.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "pic_core.h"
#include "wifi.h"

/* constants */
#define	OTA_TASK_STACK_SIZE	8192
#define	OTA_TASK_PRIORITY	2
#define	OTA_HTTP_TIMEOUT	15000
#define	OTA_RETRY_MS		60000

/* local variables */
static const char *ota_tag = "ota";

/* local functions */

/*
 * Save the HTTP response status code so that an empty
 * firmware repository can be distinguished from errors.
 */
static esp_err_t
ota_http_event(esp_http_client_event_t *event)
{
	int *status = event->user_data;

	if (event->event_id == HTTP_EVENT_ON_HEADERS_COMPLETE) {
		*status = esp_http_client_get_status_code(
		    event->client);
	}

	return (ESP_OK);
}

/*
 * Provide the authorization token before opening
 * the HTTPS connection.
 */
static esp_err_t
ota_http_init(esp_http_client_handle_t client)
{
	return (esp_http_client_set_header(client, "Authorization",
	    "Bearer " CONFIG_CARMON_OTA_TOKEN));
}

/*
 * Check whether the image available on the server belongs
 * to this project and differs from the running firmware.
 *
 * Returns:
 *   ESP_OK                    A different image is available.
 *   ESP_ERR_NOT_FOUND         The same firmware is already running.
 *   ESP_ERR_INVALID_RESPONSE  Unexpected project name.
 */
static esp_err_t
ota_check_image(const esp_app_desc_t *available)
{
	const esp_app_desc_t *running = esp_app_get_description();

	/* Do not install firmware intended for another project. */
	if (strncmp(running->project_name, available->project_name,
	    sizeof (running->project_name)) != 0) {
		ESP_LOGE(ota_tag, "Unexpected firmware project");
		return (ESP_ERR_INVALID_RESPONSE);
	}

	ESP_LOGI(ota_tag, "Running firmware: %.32s",
	    running->version);

	ESP_LOGI(ota_tag, "Available firmware: %.32s",
	    available->version);

	/* Compare the complete ELF SHA-256 fingerprints. */
	if (memcmp(running->app_elf_sha256,
	    available->app_elf_sha256,
	    sizeof (running->app_elf_sha256)) == 0) {
		return (ESP_ERR_NOT_FOUND);
	}

	return (ESP_OK);
}

/*
 * Check for a firmware update and download the image
 * into the inactive OTA partition if necessary.
 *
 * A successful update takes effect at the next boot.
 * The current firmware continues running.
 */
static esp_err_t
ota_update(void)
{
	esp_https_ota_handle_t handle = NULL;
	esp_app_desc_t available;
	const esp_partition_t *target;
	esp_err_t err;
	int http_status = 0;

	esp_http_client_config_t http_config = {
		.url = CONFIG_CARMON_OTA_URL,
		.crt_bundle_attach = esp_crt_bundle_attach,
		.timeout_ms = OTA_HTTP_TIMEOUT,
		.event_handler = ota_http_event,
		.user_data = &http_status,
	};

	esp_https_ota_config_t ota_config = {
		.http_config = &http_config,
		.http_client_init_cb = ota_http_init,
	};

	ESP_LOGI(ota_tag, "Checking for firmware update");

	err = esp_https_ota_begin(&ota_config, &handle);

	/*
	 * The server has no firmware available.
	 * Do not repeat the check until the next boot.
	 */
	if (http_status == 204) {
		ESP_LOGI(ota_tag, "No firmware available");

		if (err == ESP_OK)
			(void)esp_https_ota_abort(handle);

		return (ESP_OK);
	}

	if (err != ESP_OK)
		return (err);

	/*
	 * Read the application descriptor before starting
	 * any erase or write operation on the OTA partition.
	 */
	err = esp_https_ota_get_img_desc(handle, &available);
	if (err != ESP_OK)
		goto fail;

	err = ota_check_image(&available);
	if (err == ESP_ERR_NOT_FOUND) {
		ESP_LOGI(ota_tag, "Firmware is up to date");
		(void)esp_https_ota_abort(handle);
		return (ESP_OK);
	}

	if (err != ESP_OK)
		goto fail;

	target = esp_ota_get_next_update_partition(NULL);
	if (target == NULL) {
		err = ESP_ERR_INVALID_STATE;
		goto fail;
	}

	ESP_LOGI(ota_tag, "Downloading firmware into %s",
	    target->label);

	/*
	 * Download the application image in chunks.
	 * ESP-IDF writes each chunk directly into flash.
	 */
	do {
		err = esp_https_ota_perform(handle);
	} while (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS);

	if (err != ESP_OK)
		goto fail;

	if (!esp_https_ota_is_complete_data_received(handle)) {
		err = ESP_ERR_INVALID_RESPONSE;
		goto fail;
	}

	/*
	 * Validate the downloaded image and select the new
	 * boot partition. Do not restart the logger.
	 */
	err = esp_https_ota_finish(handle);
	if (err != ESP_OK)
		return (err);

	ESP_LOGI(ota_tag, "Firmware update successful");
	ESP_LOGI(ota_tag, "Partition %s selected for next boot",
	    target->label);

	return (ESP_OK);

fail:
	(void)esp_https_ota_abort(handle);

	return (err);
}

/*
 * Wait for Wi-Fi connectivity and a valid system clock.
 * Retry failed update attempts after a delay.
 *
 * Once the firmware has been checked or successfully
 * downloaded, no further checks are needed until reboot.
 */
static void
ota_task(void *arg)
{
	esp_err_t err;

	(void)arg;

	for (;;) {
		while (!wifi_is_connected() || !pcore_time_valid()) {
			vTaskDelay(pdMS_TO_TICKS(1000));
		}

		err = ota_update();

		if (err == ESP_OK)
			break;

		ESP_LOGW(ota_tag, "Firmware update failed: %s",
		    esp_err_to_name(err));

		vTaskDelay(pdMS_TO_TICKS(OTA_RETRY_MS));
	}

	vTaskDelete(NULL);
}

#endif /* CONFIG_CARMON_OTA_ENABLE */

/* public functions */

/*
 * Initialize automatic firmware update.
 */
esp_err_t
ota_init(void)
{
#ifdef CONFIG_CARMON_OTA_ENABLE
	if (strncmp(CONFIG_CARMON_OTA_URL, "https://", 8) != 0 ||
	    CONFIG_CARMON_OTA_URL[8] == '\0' ||
	    CONFIG_CARMON_OTA_TOKEN[0] == '\0') {
		return (ESP_ERR_INVALID_ARG);
	}

	if (xTaskCreatePinnedToCore(ota_task, "ota",
	    OTA_TASK_STACK_SIZE, NULL, OTA_TASK_PRIORITY,
	    NULL, 0) != pdPASS) {
		return (ESP_ERR_NO_MEM);
	}
#endif

	return (ESP_OK);
}
