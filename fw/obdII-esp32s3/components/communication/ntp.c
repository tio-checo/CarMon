/*********************************************************************
 *
 * Initialization of the system clock from NTP.
 *
 *********************************************************************/

#include <stdbool.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "ntp.h"
#include "pic_core.h"
#include "wifi.h"

/* local types */
typedef struct {
	struct timeval tv;
	int64_t received;
} ntp_sample_t;

/* local variables */
static QueueHandle_t ntp_queue;

/*
 * Override the weak ESP-IDF implementation. Only port_task() may
 * initialize the clock, even if a late SNTP reply arrives.
 */
void
sntp_sync_time(struct timeval *tv)
{
	ntp_sample_t sample;

	if (ntp_queue == NULL || tv == NULL ||
	    tv->tv_sec < 1704067200LL)
		return;

	sample.tv = *tv;
	sample.received = esp_timer_get_time();

	(void)xQueueOverwrite(ntp_queue, &sample);
}

/*
 * Start SNTP after DHCP. Poll for a reply without waiting for it.
 * Stop the client once any source has initialized the clock.
 */
void
ntp_svc(void)
{
	static bool started = FALSE;
	static int64_t retry_at;
	esp_sntp_config_t config =
	    ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
	ntp_sample_t sample;
	int64_t us;
	esp_err_t err;

	/* Time is valid, no need to involve NTP */
	if (pcore_time_valid()) {
		/* If NTP was already started, stop it. */
		if (started) {
			esp_netif_sntp_deinit();
			started = false;
		}
		return;
	}

	if (!started) {
		if (!wifi_is_connected() || esp_timer_get_time() < retry_at) {
			return;
		}

		/* Retry failed initialization after 15 seconds. */
		retry_at = esp_timer_get_time() + 15000000;

		if (ntp_queue == NULL)
			ntp_queue = xQueueCreate(1, sizeof (sample));

		if (ntp_queue == NULL)
			return;

		config.wait_for_sync = false;
		err = esp_netif_sntp_init(&config);
		if (err != ESP_OK) {
			ESP_LOGW("ntp", "SNTP init: %s", esp_err_to_name(err));
			return;
		}

		started = true;
	}

	if (xQueueReceive(ntp_queue, &sample, 0) == pdTRUE) {
		/* Account for time spent waiting in the queue. */
		us = sample.tv.tv_usec + (esp_timer_get_time() -
		    sample.received);

		sample.tv.tv_sec += us / 1000000;
		sample.tv.tv_usec = us % 1000000;

		if (pcore_time_set_initial(&sample.tv) == 0)
			ESP_LOGI("ntp", "System time initialized from NTP");
	}
}
