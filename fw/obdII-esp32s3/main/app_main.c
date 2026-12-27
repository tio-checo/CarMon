#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "carmon_platform.h"
#include "can_hal.h"
#include "carmon.h"
#include "dlfs.h"
#include "gps.h"
#include "heartbeat.h"
#include "lcd_term.h"
#include "log_upload.h"
#include "master_comm.h"
#include "mon.h"
#include "obd.h"
#include "pic_core.h"
#include "network.h"
#include "ntp.h"

/* Measure autoscan timing with Wi-Fi power saving disabled. */
#define	OBD_TIMING_TEST
#define	OBD_TIMING_TEST_MS	(10 * 60 * 1000)

#ifdef OBD_TIMING_TEST
/*
 * Print diagnostic output to the USB Serial/JTAG console.
 */
static int
port_print_str(const char *str)
{
	return (fputs(str, stdout) == EOF ? EIO : 0);
}

/*
 * Print autoscan timing statistics once, ten minutes
 * after establishing communication with the ECU.
 */
static void
port_timing_test_svc(void)
{
	static TickType_t start;
	static bool running;
	static bool done;

	if (done) {
		return;
	}

	if (!running) {
		if (!obd_ecu_online()) {
			return;
		}

		start = xTaskGetTickCount();
		running = true;

		ESP_LOGI("carmon", "Autoscan timing test started");
		return;
	}

	if (xTaskGetTickCount() - start <
	    pdMS_TO_TICKS(OBD_TIMING_TEST_MS)) {
		return;
	}

	done = true;

	obd_print_diag_info(port_print_str);
	(void)fflush(stdout);
}
#endif /* OBD_TIMING_TEST */

/* Port task */
static void
port_task(void *arg)
{
	can_frame_t frame;
	int err;

	(void)arg;

	ESP_ERROR_CHECK(carmon_board_init());
	ESP_ERROR_CHECK(carmon_app_init());
	ESP_ERROR_CHECK(hb_init());

	/* Suppress informational messages during HTTPS upload. */
	esp_log_level_set("log_upload", ESP_LOG_WARN);

	ESP_ERROR_CHECK(network_init());

	for (;;) {
		if (carmon_restart_requested()) {
			esp_restart();
		}

		vTaskDelay(pdMS_TO_TICKS(10));

		/* Handle master communication and core services. */
		mcom_svc();
		pcore_svc();

		/* Initialize system time from NTP if necessary. */
		ntp_svc();

		if (!mon_is_diag_mode()) {
			/* Handle CarMon operating-mode transitions. */
			cm_main_svc();

			/* Handle data received from GPS */
			gps_main_svc();

			/* Refresh the LCD terminal only while ECU is online. */
			if (obd_ecu_online()) {
				(void)lcdterm_svc();
			}

			/* Flush queued DLFS sectors from task context. */
			dlfs_flush_ul_svc();

#ifdef OBD_TIMING_TEST
			/* Report autoscan timing on the USB console. */
			port_timing_test_svc();
#endif

			/*
			 * Read data for upload after servicing
			 * pending SD writes.
			 */
			log_upload_svc();

			/*
			 * Leave CAN exclusively to the autoscan task
			 * until acquisition has stopped.
			 */
			if (cm_get_mode() == CM_MODE_AUTONOMOUS ||
			    obd_interactive_busy()) {
				continue;
			}

			err = 0;

			/*
			 * Leave response frames queued while
			 * the OBD response window is active.
			 */
			if (!can_obd_rx_active()) {
				err = can_receive(&frame, 0);
			}

			if (err == 0 || err == EAGAIN) {
				obd_svc();
			}
		}
	}
}

/* Main application */
void
app_main(void)
{
	if (xTaskCreatePinnedToCore(port_task, "carmon", 8192, NULL, 5,
	    NULL, 1) != pdPASS) {
		ESP_LOGE("carmon", "Cannot create CPU1 initialization task");
		abort();
	}
}
