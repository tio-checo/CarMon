#include <errno.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "carmon_platform.h"
#include "can_hal.h"
#include "can_snoop.h"
#include "carmon.h"
#include "dlfs.h"
#include "gps.h"
#include "lcd_term.h"
#include "log_upload.h"
#include "master_comm.h"
#include "mon.h"
#include "obd.h"
#include "pic_core.h"
#include "rt_light.h"
#include "network.h"
#include "ntp.h"

/* Port task */
static void
port_task(void *arg)
{
	can_frame_t frame;
	int err;

	(void)arg;

	ESP_ERROR_CHECK(carmon_board_init());
	ESP_ERROR_CHECK(rtl_init());

	int result = carmon_app_init();

	if (result == ENOTSUP) {
		ESP_LOGW("carmon",
		    "Partial port: protocol and CAN/OBD services enabled;"
		    " remaining application services disabled");
	} else {
		ESP_ERROR_CHECK(result);
	}

	ESP_ERROR_CHECK(rtl_svc_handler_enable());
	ESP_LOGI("carmon", "Original RTL started on CPU%d: GPTimer period=%d"
	    " us; D1=GPIO9", xPortGetCoreID(), RTL_SERVICE_PERIOD);
	ESP_ERROR_CHECK(network_init());

	for (;;) {
		if (carmon_restart_requested()) {
			rtl_svc_handler_disable();
			esp_restart();
		}

		vTaskDelay(pdMS_TO_TICKS(10));

		/*
		 * Call service routines which do not need to be called
		 * from RTL
		 */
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

			/*
			 * Read data for upload after servicing
			 * pending SD writes.
			 */
			log_upload_svc();

			/* If in autonomous mode, do not touch CAN */
			if (cm_get_mode() == CM_MODE_AUTONOMOUS) {
				continue;
			}

			/*
			 * Handle analyzer timing independently
			 * of reception.
			 */
			can_snoop_cb();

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
