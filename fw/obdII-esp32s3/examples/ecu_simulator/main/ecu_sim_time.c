/*
 * Initialize simulator UTC from NTP independently of CAN processing.
 */

#include <stdatomic.h>
#include <time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "wifi.h"
#include "ecu_sim_time.h"

static atomic_bool ecu_sim_time_valid;

/*
 * Wait for Wi-Fi and NTP without delaying the CAN task.
 * After synchronization, release this task and keep the system clock.
 */
static void
ecu_sim_time_task(void *arg)
{
	const esp_sntp_config_t config =
	    ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
	struct tm utc;
	char timestamp[32];
	time_t now;
	esp_err_t err;

	(void)arg;

	err = wifi_init(CONFIG_ECU_SIM_WIFI_SSID,
	    CONFIG_ECU_SIM_WIFI_PASSWORD);
	if (err != ESP_OK) {
		ESP_LOGE("ecu_time", "Wi-Fi initialization failed: %s",
		    esp_err_to_name(err));
		goto out;
	}

	ESP_LOGI("ecu_time", "Waiting for Wi-Fi connection...");
	while (!wifi_is_connected()) {
		vTaskDelay(pdMS_TO_TICKS(1000));
	}

	/* DHCP has supplied the network and DNS configuration. */
	err = esp_netif_sntp_init(&config);
	if (err != ESP_OK) {
		ESP_LOGE("ecu_time", "NTP initialization failed: %s",
		    esp_err_to_name(err));
		goto out;
	}

	ESP_LOGI("ecu_time", "Synchronizing UTC via NTP...");
	for (;;) {
		err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000));
		if (err == ESP_OK)
			break;

		if (err != ESP_ERR_TIMEOUT) {
			ESP_LOGE("ecu_time", "NTP synchronization failed: %s",
			    esp_err_to_name(err));
			break;
		}

		/*
		 * Keep SNTP running to preserve its own retry timer.
		 */
		ESP_LOGW("ecu_time", "NTP timeout; still waiting...");
	}
	esp_netif_sntp_deinit();
	if (err != ESP_OK)
		goto out;

	/* Use UTC explicitly, independent of the process timezone. */
	now = time(NULL);
	if (gmtime_r(&now, &utc) == NULL ||
	    strftime(timestamp, sizeof (timestamp),
	    "%Y-%m-%d %H:%M:%S", &utc) == 0) {
		ESP_LOGE("ecu_time", "Cannot format synchronized time");
		goto out;
	}

	atomic_store(&ecu_sim_time_valid, true);
	ESP_LOGI("ecu_time", "NTP synchronized: %s UTC", timestamp);

out:
	vTaskDelete(NULL);
}

/* Start the initialization task on the same CPU as Wi-Fi processing. */
esp_err_t
ecu_sim_time_init(void)
{
	if (xTaskCreatePinnedToCore(ecu_sim_time_task, "ecu_time", 4096,
	    NULL, 4, NULL, 0) != pdPASS) {
		return (ESP_ERR_NO_MEM);
	}

	return (ESP_OK);
}

/* Publish clock availability to the future GPS simulation task. */
bool
ecu_sim_time_ready(void)
{
	return (atomic_load(&ecu_sim_time_valid));
}
