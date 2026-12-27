/*********************************************************************
 *
 * Wi-Fi station connection/recovery and standalone access point.
 * The Wi-Fi task handles connection attempts and diagnostic output.
 *
 *********************************************************************/

#include <stdatomic.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "wifi.h"

/* constants */
#define WIFI_EV_START		BIT0
#define WIFI_EV_DISCONNECTED	BIT1
#define WIFI_EV_GOT_IP		BIT2
#define WIFI_EV_LOST_IP		BIT3
#define WIFI_EV_ALL		(WIFI_EV_START | WIFI_EV_DISCONNECTED | \
				    WIFI_EV_GOT_IP | WIFI_EV_LOST_IP)
#define WIFI_RETRY_US		2000000LL
#define WIFI_CONNECT_TIMEOUT_US	30000000LL
#define	WIFI_ROUND_RETRY_US	5000000LL

/* local variables */
static const char *wifi_tag = "carmon_wifi";
static EventGroupHandle_t wifi_events;
static esp_netif_t *wifi_station;
static esp_netif_t *wifi_access_point;
static atomic_bool wifi_connected;
static atomic_uint_least32_t wifi_generation;
static atomic_uint wifi_disconnect_reason;
static wifi_config_t wifi_networks[2];
static bool wifi_has_backup;

/* local functions */

/*
 * Publish state only. Formatting messages on sys_evt's small stack caused
 * a stack overflow in an earlier hardware test, so leave it to wifi_task.
 */
static void
wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	(void)arg;

	if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
		xEventGroupSetBits(wifi_events, WIFI_EV_START);
	} else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
		const wifi_event_sta_disconnected_t *event = data;

		atomic_store(&wifi_connected, false);
		atomic_fetch_add(&wifi_generation, 1);
		atomic_store(&wifi_disconnect_reason, event->reason);
		xEventGroupSetBits(wifi_events, WIFI_EV_DISCONNECTED);
	} else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
		atomic_fetch_add(&wifi_generation, 1);
		atomic_store(&wifi_connected, true);
		xEventGroupSetBits(wifi_events, WIFI_EV_GOT_IP);
	} else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
		atomic_store(&wifi_connected, false);
		atomic_fetch_add(&wifi_generation, 1);
		xEventGroupSetBits(wifi_events, WIFI_EV_LOST_IP);
	}
}

/*
 * Keep a copy of each station profile for subsequent connection attempts.
 */
static esp_err_t
wifi_profile_init(wifi_config_t *config, const char *ssid,
    const char *password)
{
	size_t ssid_len, password_len;

	if (ssid == NULL || password == NULL)
		return (ESP_ERR_INVALID_ARG);

	ssid_len = strlen(ssid);
	password_len = strlen(password);
	if (ssid_len == 0 || ssid_len > sizeof (config->sta.ssid) ||
	    password_len < 8 || password_len > 63)
		return (ESP_ERR_INVALID_ARG);

	memset(config, 0, sizeof (*config));
	memcpy(config->sta.ssid, ssid, ssid_len);
	memcpy(config->sta.password, password, password_len);
	config->sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

	return (ESP_OK);
}

/*
 * Consume the disconnect requested by wifi_task so the same failure
 * does not advance the profile twice. Only this task waits for it.
 */
static void
wifi_disconnect(void)
{
	if (esp_wifi_disconnect() == ESP_OK) {
		(void)xEventGroupWaitBits(wifi_events, WIFI_EV_DISCONNECTED,
		    pdTRUE, pdFALSE, pdMS_TO_TICKS(2000));
	}
}

/*
 * Try the backup immediately. Pause after both networks have failed.
 * Preserve the original retry interval for a single network.
 */
static int64_t
wifi_retry(unsigned int *network)
{
	if (!wifi_has_backup)
		return (esp_timer_get_time() + WIFI_RETRY_US);

	if (*network == 0) {
		*network = 1;
		return (0);
	}

	*network = 0;
	return (esp_timer_get_time() + WIFI_ROUND_RETRY_US);
}

/*
 * Keep retrying after a disconnect. Limit each attempt, including DHCP,
 * so an associated station without an address cannot remain stuck forever.
 */
static void
wifi_task(void *arg)
{
	int64_t next_connect = 0;
	int64_t connect_deadline = 0;
	unsigned int network = 0;
	unsigned int configured = 0;
	bool online = false;

	(void)arg;

	for (;;) {
		EventBits_t events;
		int64_t now;
		esp_err_t err;

		events = xEventGroupWaitBits(wifi_events, WIFI_EV_ALL, pdTRUE,
		    pdFALSE, pdMS_TO_TICKS(1000));
		now = esp_timer_get_time();

		if ((events & WIFI_EV_GOT_IP) && wifi_is_connected()) {
			esp_netif_ip_info_t ip;
			wifi_ap_record_t ap;

			connect_deadline = 0;
			online = true;
			if (esp_netif_get_ip_info(wifi_station, &ip) == ESP_OK) {
				ESP_LOGI(wifi_tag, "Connected: IP=" IPSTR
				    ", gateway=" IPSTR, IP2STR(&ip.ip),
				    IP2STR(&ip.gw));
			}
			if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
				ESP_LOGI(wifi_tag, "RSSI=%d dBm, channel=%u",
				    ap.rssi, (unsigned int)ap.primary);
			}
		}

		if (wifi_is_connected())
			continue;

		if (events & WIFI_EV_DISCONNECTED) {
			ESP_LOGW(wifi_tag, "Disconnected, reason=%u",
			    (unsigned int)atomic_load(&wifi_disconnect_reason));
		}

		if (online && (events & (WIFI_EV_DISCONNECTED |
		    WIFI_EV_LOST_IP))) {
			/* Prefer the primary network after a lost link. */
			if (!(events & WIFI_EV_DISCONNECTED))
				wifi_disconnect();

			online = false;
			network = 0;
			next_connect = esp_timer_get_time() + WIFI_RETRY_US;
			continue;
		}

		if (connect_deadline != 0) {
			if (!(events & WIFI_EV_DISCONNECTED)) {
				if (now < connect_deadline)
					continue;

				ESP_LOGW(wifi_tag, "Connection/DHCP timeout");
				wifi_disconnect();
			}

			connect_deadline = 0;
			next_connect = wifi_retry(&network);
		}

		if (now < next_connect)
			continue;

		if (configured != network) {
			err = esp_wifi_set_config(WIFI_IF_STA,
			    &wifi_networks[network]);
			if (err != ESP_OK) {
				ESP_LOGW(wifi_tag, "Set config failed: %s",
				    esp_err_to_name(err));
				next_connect = wifi_retry(&network);
				continue;
			}

			configured = network;
		}

		ESP_LOGI(wifi_tag, "Connecting to %s network",
		    network == 0 ? "primary" : "backup");

		err = esp_wifi_connect();
		if (err == ESP_OK) {
			connect_deadline = esp_timer_get_time() +
			    WIFI_CONNECT_TIMEOUT_US;
		} else {
			ESP_LOGW(wifi_tag, "Connect failed: %s",
			    esp_err_to_name(err));
			next_connect = wifi_retry(&network);
		}
	}
}

/* Publish AP availability without doing diagnostic output in sys_evt. */
static void
wifi_ap_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	(void)arg;
	(void)base;
	(void)data;

	if (id == WIFI_EVENT_AP_START || id == WIFI_EVENT_AP_STOP) {
		atomic_store(&wifi_connected, id == WIFI_EVENT_AP_START);
		atomic_fetch_add(&wifi_generation, 1);
	}
}

/* public functions */

/* Preserve the single-network interface for existing callers. */
esp_err_t
wifi_init(const char *ssid, const char *password)
{
	return (wifi_init_backup(ssid, password, NULL, NULL));
}

/*
 * Initialize the station, then let wifi_task maintain the connection.
 * An existing NVS partition is never erased on an initialization error.
 */
esp_err_t
wifi_init_backup(const char *ssid, const char *password,
    const char *backup_ssid, const char *backup_password)
{
	wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
	esp_event_handler_instance_t wifi_handler = NULL;
	esp_event_handler_instance_t ip_handler = NULL;
	bool driver_initialized = false;
	bool driver_started = false;
	esp_err_t err;

	if (wifi_events != NULL || wifi_access_point != NULL)
		return (ESP_ERR_INVALID_STATE);

	/* Initialize the primary Wi-Fi network. */
	err = wifi_profile_init(&wifi_networks[0], ssid, password);
	if (err != ESP_OK)
		return (err);

	/* Initialize the optional backup Wi-Fi network. */
	wifi_has_backup = backup_ssid != NULL && backup_ssid[0] != '\0';
	if (wifi_has_backup) {
		err = wifi_profile_init(&wifi_networks[1], backup_ssid,
		    backup_password);
		if (err != ESP_OK) {
			ESP_LOGW(wifi_tag, "Invalid backup Wi-Fi settings");
			wifi_has_backup = false;
		}
	}

	err = nvs_flash_init();
	if (err != ESP_OK)
		return (err);

	err = esp_netif_init();
	if (err != ESP_OK)
		return (err);

	err = esp_event_loop_create_default();
	if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
		return (err);

	wifi_events = xEventGroupCreate();
	if (wifi_events == NULL)
		return (ESP_ERR_NO_MEM);

	wifi_station = esp_netif_create_default_wifi_sta();
	if (wifi_station == NULL) {
		err = ESP_ERR_NO_MEM;
		goto fail;
	}

	err = esp_wifi_init(&init);
	if (err != ESP_OK)
		goto fail;

	driver_initialized = true;

	err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
	    wifi_event, NULL, &wifi_handler);
	if (err != ESP_OK)
		goto fail;

	err = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
	    wifi_event, NULL, &ip_handler);
	if (err != ESP_OK)
		goto fail;

	/* Do not save Wi-Fi credentials to NVS. */
	err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
	if (err != ESP_OK)
		goto fail;

	err = esp_wifi_set_mode(WIFI_MODE_STA);
	if (err != ESP_OK)
		goto fail;

	/* Always start with the primary network. */
	err = esp_wifi_set_config(WIFI_IF_STA, &wifi_networks[0]);
	if (err != ESP_OK)
		goto fail;

	err = esp_wifi_start();
	if (err != ESP_OK)
		goto fail;

	driver_started = true;

#ifdef ESP_PLATFORM
	/*
	 * Disable Wi-Fi modem sleep to measure its effect
	 * on OBD autoscan timing.
	 */
	err = esp_wifi_set_ps(WIFI_PS_NONE);
	if (err != ESP_OK)
		goto fail;

	ESP_LOGI(wifi_tag, "Wi-Fi power saving disabled");
#endif

	/* Start the task responsible for maintaining the connection. */
	if (xTaskCreatePinnedToCore(wifi_task, "wifi", 6144, NULL, 5,
	    NULL, 0) != pdPASS) {
		err = ESP_ERR_NO_MEM;
		goto fail;
	}

	return (ESP_OK);

fail:
	if (driver_started)
		esp_wifi_stop();

	if (ip_handler != NULL)
		esp_event_handler_instance_unregister(IP_EVENT,
		    ESP_EVENT_ANY_ID, ip_handler);

	if (wifi_handler != NULL)
		esp_event_handler_instance_unregister(WIFI_EVENT,
		    ESP_EVENT_ANY_ID, wifi_handler);

	if (driver_initialized)
		esp_wifi_deinit();

	if (wifi_station != NULL)
		esp_netif_destroy_default_wifi(wifi_station);

	atomic_store(&wifi_connected, false);
	atomic_fetch_add(&wifi_generation, 1);

	vEventGroupDelete(wifi_events);
	wifi_station = NULL;
	wifi_events = NULL;

	return (err);
}

/*
 * Standalone access point for use away from a router. Shares the same
 * availability/generation queries as station mode; initialize only one mode.
 */
esp_err_t
wifi_ap_init(const char *ssid, const char *password)
{
	wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
	wifi_config_t config = { 0 };
	esp_event_handler_instance_t handler = NULL;
	bool driver_initialized = false;
	esp_err_t err;
	size_t ssid_len, password_len;

	if (ssid == NULL || password == NULL)
		return (ESP_ERR_INVALID_ARG);
	ssid_len = strlen(ssid);
	password_len = strlen(password);
	if (ssid_len == 0 || ssid_len > sizeof (config.ap.ssid) ||
	    password_len < 8 || password_len > 63)
		return (ESP_ERR_INVALID_ARG);
	if (wifi_events != NULL || wifi_access_point != NULL)
		return (ESP_ERR_INVALID_STATE);

	err = nvs_flash_init();
	if (err != ESP_OK)
		return (err);
	err = esp_netif_init();
	if (err != ESP_OK)
		return (err);
	err = esp_event_loop_create_default();
	if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
		return (err);

	wifi_access_point = esp_netif_create_default_wifi_ap();
	if (wifi_access_point == NULL)
		return (ESP_ERR_NO_MEM);
	err = esp_wifi_init(&init);
	if (err != ESP_OK)
		goto fail;
	driver_initialized = true;
	err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
	    wifi_ap_event, NULL, &handler);
	if (err != ESP_OK)
		goto fail;
	err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
	if (err != ESP_OK)
		goto fail;
	err = esp_wifi_set_mode(WIFI_MODE_AP);
	if (err != ESP_OK)
		goto fail;

	memcpy(config.ap.ssid, ssid, ssid_len);
	memcpy(config.ap.password, password, password_len);
	config.ap.ssid_len = ssid_len;
	config.ap.channel = 1;
	config.ap.max_connection = 2;
	config.ap.authmode = WIFI_AUTH_WPA2_PSK;
	err = esp_wifi_set_config(WIFI_IF_AP, &config);
	memset(&config, 0, sizeof (config));
	if (err != ESP_OK)
		goto fail;
	err = esp_wifi_start();
	if (err != ESP_OK)
		goto fail;

	ESP_LOGI(wifi_tag, "Access point started: IP=192.168.4.1");
	return (ESP_OK);

fail:
	if (handler != NULL)
		esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
		    handler);
	if (driver_initialized)
		esp_wifi_deinit();
	esp_netif_destroy_default_wifi(wifi_access_point);
	wifi_access_point = NULL;
	atomic_store(&wifi_connected, false);
	atomic_fetch_add(&wifi_generation, 1);
	return (err);
}

bool
wifi_is_connected(void)
{
	return atomic_load(&wifi_connected);
}

uint32_t
wifi_get_generation(void)
{
	return atomic_load(&wifi_generation);
}
