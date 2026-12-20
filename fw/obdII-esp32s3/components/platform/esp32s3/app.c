#include <errno.h>
#include "carmon_platform.h"
#include "carmon_media.h"
#include "bt.h"
#include "can_hal.h"
#include "carmon.h"
#include "dlfs.h"
#include "ee24.h"
#include "esp_log.h"
#include "gps.h"
#include "i2c_hal.h"
#include "lcd_term.h"
#include "master_comm.h"
#include "mon.h"
#include "obd.h"
#include "pcf8563.h"
#include "pic_core.h"
#include "usb_app.h"

#define INIT(call) do { \
	int err; \
	err = (call); \
	if (err != 0) { \
		return (err); \
	} \
} while (0)

int
carmon_app_init(void)
{
	int err, dlfs_err;

	/*
	 * Initialize the ported services. Keep the remaining
	 * application services disabled while they use placeholder
	 * drivers.
	 */
	INIT(i2c_init());

	/*
	 * Report EEPROM initialization failure without
	 * preventing autonomous operation.
	 */
	err = ee24_init();
	if (err != 0) {
		cm_error_set(CM_ERR_EEPROM);
		ESP_LOGW("carmon", "EEPROM initialization failed: %d", err);
	} else {
		cm_error_clear(CM_ERR_EEPROM);
	}

	/*
	 * Report RTC initialization failure without
	 * preventing autonomous operation.
	 */
	err = pcf8563_init();
	if (err != 0) {
		cm_error_set(CM_ERR_RTC);
		ESP_LOGW("carmon", "RTC initialization failed: %d", err);
	} else {
		cm_error_clear(CM_ERR_RTC);
	}

	INIT(mon_init());

	/*
	 * Initialize storage without preventing diagnostics from starting
	 * when the card is absent or cannot be read.
	 */
	dlfs_err = dlfs_init();
	if (dlfs_err != 0) {
		ESP_LOGW("carmon",
		    "DLFS initialization failed: %d", dlfs_err);
	} else {
		ESP_LOGI("carmon",
		    "DLFS media attached; legacy format not verified");
	}

	/*
	 * Initialize the ported services while the RTL timer
	 * is still stopped.
	 */
	INIT(mcom_init());
	INIT(pcore_init());
	INIT(can_init());
	INIT(obd_init());
	INIT(cm_init());

	/* Initialize GPS receiver */
	err = gps_init();
	if (err != 0) {
		ESP_LOGW("carmon", "GPS initialization failed: %d", err);
	}

	/* LCD is optional; report initialization errors and keep running. */
	err = lcdterm_init();
	if (err != 0) {
		ESP_LOGW("carmon", "LCD initialization failed: %d", err);
	}

	if (!carmon_platform_ready()) {
		return (ENOTSUP);
	}

/*
	Bluetooth is unused on ESP32-S3
	INIT(bt_init());
	INIT(lcdterm_init());
	INIT(can_init());
	INIT(obd_init());
	INIT(mcom_init());
	INIT(pcore_init());
*/
	INIT(uapp_init());
/*
	INIT(cm_init());
	INIT(gps_init());
*/

	return (0);
}
#undef INIT
