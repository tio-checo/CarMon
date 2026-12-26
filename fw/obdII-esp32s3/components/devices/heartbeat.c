/*********************************************************************
 *
 * Copyright(c) 2026, Tio(c)
 *
 * Support for heartbeat and hardware error indication.
 *
 *********************************************************************/

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "carmon.h"
#include "carmon_platform.h"
#include "heartbeat.h"

/* constants */
#define	HB_TASK_STACK_SIZE	2048
#define	HB_TASK_PRIORITY	2
#define	HB_TASK_PERIOD_MS	10

/* Heartbeat flash timing. */
#define	HB_TICK_PERIOD		200000LL
#define	HB_TICK_FLASH		25000LL

/* Hardware error indication timing. */
#define	HB_ERR_PERIOD		3000000LL
#define	HB_ERR_FLASH		100000LL
#define	HB_ERR_SLOT		1000000LL
#define	HB_ERR_STARTUP		(3 * HB_ERR_PERIOD)
#define	HB_ERR_RUNTIME		600000000LL

/* local types */
typedef struct {
	int	mode;
	int	period;
	int	num_ticks;
	int	color;
} hb_config_t;

/* local variables */
static hb_config_t hb_config = {
	.mode = HB_MODE_FIFTY_FIFTY,
	.period = 500,
	.num_ticks = 0,
	.color = HB_COLOR_GREEN
};

static portMUX_TYPE hb_lock = portMUX_INITIALIZER_UNLOCKED;

/* local functions */

/*
 * Determine the regular heartbeat state.
 *
 * Restart the blinking cycle only when its timing or mode
 * changes. Changing the color alone preserves the current phase.
 */
static bool
hb_get_state(const hb_config_t *config, int64_t now)
{
	static hb_config_t prev_config = { .mode = -1 };
	static int64_t start;
	int64_t elapsed, period, burst;

	if (config->mode != prev_config.mode ||
	    config->period != prev_config.period ||
	    config->num_ticks != prev_config.num_ticks) {
		start = now;
		prev_config = *config;
	}

	elapsed = now - start;
	period = (int64_t)config->period * 1000;

	switch (config->mode) {
	case HB_MODE_OFF:
		return (false);

	case HB_MODE_ON:
		return (true);

	case HB_MODE_FIFTY_FIFTY:
		/*
		 * Start with the LED off and toggle it
		 * every half period.
		 */
		return ((elapsed % period) >= period / 2);

	case HB_MODE_TICKS:
		/*
		 * Each flash occupies a 200 ms slot.
		 * Leave the LED on for the first 25 ms.
		 */
		burst = config->num_ticks * HB_TICK_PERIOD;
		elapsed %= burst + period;

		if (elapsed >= burst) {
			return (false);
		}

		return ((elapsed % HB_TICK_PERIOD) < HB_TICK_FLASH);
	}

	return (false);
}

/*
 * Update the external two-color LED.
 *
 * Report hardware errors exclusively during the first nine
 * seconds after startup. Repeat the error indication three
 * times, reserving one second per device.
 *
 * Report a new SD card failure for ten minutes, preserving
 * the regular heartbeat indication between red flashes.
 */
static void
hb_update_color(int color, int64_t now)
{
	static int64_t err_start;
	static int64_t err_duration = HB_ERR_STARTUP;
	static unsigned int prev_errors;
	static int prev_color = -1;
	static bool initialized;
	unsigned int errors;
	int64_t elapsed, t;
	int flashes;

	errors = cm_error_get();

	/*
	 * Remember errors already present at startup.
	 * They use the shorter startup indication period.
	 */
	if (!initialized) {
		err_start = now;
		initialized = true;
	} else if ((errors & ~prev_errors & CM_ERR_SD) != 0) {
		/* Restart indication on a new SD card failure. */
		err_start = now;
		err_duration = HB_ERR_RUNTIME;
	}

	prev_errors = errors;
	elapsed = now - err_start;

	if (elapsed < err_duration) {
		t = elapsed % HB_ERR_PERIOD;

		if (err_duration == HB_ERR_STARTUP) {
			/*
			 * Reserve one second per device in each period.
			 * Keep unused slots dark while reporting errors.
			 */
			if (t < HB_ERR_SLOT) {
				flashes = (errors & CM_ERR_SD) ? 1 : 0;
			} else if (t < 2 * HB_ERR_SLOT) {
				flashes = (errors & CM_ERR_EEPROM) ? 2 : 0;
			} else {
				flashes = (errors & CM_ERR_RTC) ? 3 : 0;
			}

			t %= HB_ERR_SLOT;

			if (errors != 0) {
				color = HB_COLOR_NONE;

				if (t < 2 * flashes * HB_ERR_FLASH &&
				    (t / HB_ERR_FLASH) % 2 == 0) {
					color = HB_COLOR_RED;
				}
			}
		} else {
			/*
			 * Runtime SD card failure.
			 * Preserve regular heartbeat indication
			 * between red flashes.
			 */
			if ((errors & CM_ERR_SD) && t < HB_ERR_FLASH) {
				color = HB_COLOR_RED;
			}
		}
	}

	/* Update GPIOs only when the displayed color changes. */
	if (color == prev_color) {
		return;
	}

	prev_color = color;

	(void) gpio_set_level(CARMON_GPIO_LED_GREEN,
	    (color & HB_COLOR_GREEN) != 0);
	(void) gpio_set_level(CARMON_GPIO_LED_RED,
	    (color & HB_COLOR_RED) != 0);
}

/*
 * Update the active-low heartbeat LED D1 and the external
 * two-color LED using a consistent configuration snapshot.
 */
static void
hb_svc(void)
{
	static int prev_level = -1;
	hb_config_t config;
	int64_t now;
	int level;

	portENTER_CRITICAL(&hb_lock);
	config = hb_config;
	portEXIT_CRITICAL(&hb_lock);

	now = esp_timer_get_time();

	/* D1 is active-low. */
	level = hb_get_state(&config, now) ? 0 : 1;

	if (level != prev_level) {
		prev_level = level;

		(void) gpio_set_level(CARMON_GPIO_HEARTBEAT, level);
	}

	/* Hardware errors override only the external LED. */
	hb_update_color(level ? HB_COLOR_NONE : config.color, now);
}

/*
 * Periodically update heartbeat and hardware error indication.
 *
 * Use absolute wake-up times to avoid accumulating delays
 * caused by execution of the service routine.
 */
static void
hb_task(void *arg)
{
	TickType_t wake_time = xTaskGetTickCount();

	(void)arg;

	for (;;) {
		hb_svc();

		(void) xTaskDelayUntil(&wake_time,
		    pdMS_TO_TICKS(HB_TASK_PERIOD_MS));
	}
}

/* public functions */

/*
 * Configure heartbeat LED mode and color.
 *
 * Called from both the OBD autoscan task and port_task().
 */
int
hb_mode(int mode, int arg1, int arg2, int color)
{
	hb_config_t config = {
		.mode = mode,
		.color = color
	};

	if (color < HB_COLOR_NONE || color > HB_COLOR_YELLOW) {
		return (EINVAL);
	}

	switch (mode) {
	case HB_MODE_OFF:
	case HB_MODE_ON:
		break;

	case HB_MODE_FIFTY_FIFTY:
		if (arg1 <= 0) {
			return (EINVAL);
		}

		config.period = arg1;
		break;

	case HB_MODE_TICKS:
		if (arg1 < 0 || arg2 <= 0) {
			return (EINVAL);
		}

		config.period = arg1;
		config.num_ticks = arg2;
		break;

	default:
		return (EINVAL);
	}

	portENTER_CRITICAL(&hb_lock);
	hb_config = config;
	portEXIT_CRITICAL(&hb_lock);

	return (0);
}

/*
 * Start the heartbeat task after board and application
 * initialization have completed.
 */
esp_err_t
hb_init(void)
{
	if (xTaskCreatePinnedToCore(hb_task, "heartbeat",
	    HB_TASK_STACK_SIZE, NULL, HB_TASK_PRIORITY,
	    NULL, 1) != pdPASS) {
		return (ESP_ERR_NO_MEM);
	}

	return (ESP_OK);
}
