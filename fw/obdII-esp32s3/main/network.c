/*********************************************************************
 *
 * Start the network transport using credentials selected in menuconfig.
 * Connection management remains separate in the Wi-Fi module.
 *
 *********************************************************************/

#include <stdbool.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "network.h"
#include "tcp.h"
#include "wifi.h"

#include "log_upload.h"
#include "ota.h"

/* local variables */
static const char *network_tag = "network";
static bool network_started;

/* local functions */

/*
 * Start without waiting for a USB host. Configuration strings are compiled
 * into the firmware; the Wi-Fi driver does not save another copy in NVS.
 */
static void
network_task(void *arg)
{
	esp_err_t err;

	(void)arg;

	err = wifi_init_backup(
	    CONFIG_CARMON_WIFI_SSID, CONFIG_CARMON_WIFI_PASSWORD,
	    CONFIG_CARMON_WIFI_BACKUP_SSID, CONFIG_CARMON_WIFI_BACKUP_PASSWORD);
	if (err == ESP_ERR_INVALID_ARG) {
		ESP_LOGE(network_tag, "Check Wi-Fi SSIDs and passwords "
		    "in idf.py menuconfig -> CarMon network");
	}

	if (err != ESP_OK)
		goto fail;

	err = tcp_server_init(CONFIG_CARMON_TCP_PORT);
	if (err != ESP_OK)
		goto fail;
	ESP_LOGI(network_tag, "Waiting for WiFi/DHCP; TCP port=%u",
	    (unsigned int)CONFIG_CARMON_TCP_PORT);
	ESP_LOGI(network_tag, "CarMon protocol over TCP; peripheral backends are not active");

	vTaskDelete(NULL);
	return;

fail:
	ESP_LOGE(network_tag, "Network initialization failed: %s",
	    esp_err_to_name(err));
	vTaskDelete(NULL);
}

/* public functions */
esp_err_t
network_init(void)
{
	esp_err_t err;

	if (network_started)
		return ESP_ERR_INVALID_STATE;

	/*
	 * Initialize upload to remote server.
	 * Initialize the CSV queue before port_task() can produce records.
	 */
	err = log_upload_init();
	if (err != ESP_OK) {
		ESP_LOGW(network_tag, "CSV upload initialization failed: %s",
		    esp_err_to_name(err));
	}

	/* Check for firmware updates after connecting to Wi-Fi. */
	err = ota_init();
	if (err != ESP_OK) {
		ESP_LOGW(network_tag, "OTA initialization failed: %s",
		    esp_err_to_name(err));
	}

	if (xTaskCreatePinnedToCore(network_task, "network", 4096, NULL, 5,
	    NULL, 0) != pdPASS)
		return ESP_ERR_NO_MEM;
	network_started = true;

	return ESP_OK;
}
