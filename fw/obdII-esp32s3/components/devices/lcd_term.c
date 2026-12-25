/*********************************************************************
 *
 * Copyright(c) 2015, 2026, Tio(c)
 *
 * Support for LCD terminal connected via I2C bus.
 *
 *********************************************************************/

#include <errno.h>
#include <string.h>

#include "carmon.h"
#include "lcd_term.h"

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"

/* constants */
/* I2C address of LCD terminal */
#define LCDTERM_I2C_ADDRESS	0x31

/* addresses of terminal registers */
#define LCDTERM_REG_CTRL_STS_1	0x0	/* control status 1 */
#define LCDTERM_REG_CTRL_STS_2	0x1	/* control status 2 */
/* addresses 0x2 - 0x0f are reserved for future use */
#define LCDTERM_REG_FB		0x10	/* framebuffer */

/* MAX44009 Ambient Light Sensor */
/* I2C ALS address */
#define ALS_I2C_ADDRESS		0x4a

/* ALS registers */
#define ALS_REG_INTS		0x00	/* Interrupt Status */
#define ALS_REG_INTE		0x01	/* Interrupt Enable */
#define ALS_REG_CFG		0x02	/* Configuration */
#define ALS_REG_LUX_HIGH	0x03	/* Lux High Byte */
#define ALS_REG_LUX_LOW		0x04	/* Lux Low Byte */
#define ALS_REG_THR_UPPER	0x05	/* Upper Threshold High Byte */
#define ALS_REG_THR_LOWER	0x06	/* Lower Threshold High Byte */
#define ALS_REG_THR_TIMER	0x07	/* Threshold Timer */

/* size of LCD frame buffer */
#define LCDTERM_FB_SIZE		32

/* Initial wait after power up. */
#define	LCDTERM_INIT_WAIT	2000000LL

/* Display hardware status for 5 seconds. */
#define	LCDTERM_STATUS_TIME	5000000LL

/* Frame buffer refresh rate set to 1 second. */
#define	LCDTERM_FB_REFRESH_RATE	1000000LL

/* macros */

/* local types */

/* local variables */

/* I2C device representing LCD terminal on the shared I2C bus. */
static i2c_master_dev_handle_t lcdterm_dev;

/* Ambient light sensor on the same I2C bus. */
static i2c_master_dev_handle_t lcdterm_als_dev;

/* state machine handling communication with the terminal */
static enum {
	LCDTERM_ST_IDLE = 0,	/* state machine idle */

	LCDTERM_ST_WAIT,	/* Wait for a while  */

	LCDTERM_ST_ALS1,	/* Read ALS and calculate LCD backlight */

	LCDTERM_ST_SENDFB1,	/* Write framebuffer */
	LCDTERM_ST_SENDFB2
} lcdterm_st;

/* Frame buffer */
static char lcdterm_fb[LCDTERM_FB_SIZE];
/*
 * I2C data buffer
 * 1st character is reserved for FB I2C register address,
 * followed by frame buffer itself, then followed by one
 * byte used to transfer calculated LCD backlight value.
 */
static char lcdterm_i2c_buf[1 + LCDTERM_FB_SIZE + 1];
/* Calculated LCD backlight */
static unsigned char lcdterm_backlight;

/* Time of the next frame buffer refresh. */
static int64_t lcdterm_refresh_time;

/*
 * End of the startup hardware status indication.
 * Zero until the first successful framebuffer transmission.
 */
static int64_t lcdterm_status_end;

/* local functions */

/*
 * Prepare the startup hardware status screen.
 *
 * The display consists of two rows of 16 characters each.
 * Leave the application framebuffer untouched so that current
 * vehicle data is available when the status screen expires.
 */
static void
lcdterm_status(char *fb)
{
	unsigned int errors = cm_error_get();

	/* Row 1 - device names. */
	memcpy(fb, " SD  EEPROM RTC ", 16);

	/* Row 2 - device status. */
	memset(fb + 16, ' ', 16);

	memcpy(fb + 17, (errors & CM_ERR_SD) ? "ERR" : "OK ", 3);
	memcpy(fb + 22, (errors & CM_ERR_EEPROM) ? "ERR" : "OK ", 3);
	memcpy(fb + 28, (errors & CM_ERR_RTC) ? "ERR" : "OK ", 3);
}

/*
 * Main service routine - called periodically from port_task().
 * Handles synchronous communication with LCDTERM.
 */
int
lcdterm_svc(void)
{
	int i, j, ali;
	esp_err_t err = 0;

	switch (lcdterm_st) {
	/* service idle */
	case LCDTERM_ST_IDLE:
		break;

	/*
	 * Wait for a while after power up
	 * and between frame buffer refreshes.
	 */
	case LCDTERM_ST_WAIT:
		if (esp_timer_get_time() >= lcdterm_refresh_time) {
			lcdterm_refresh_time = esp_timer_get_time() +
			    LCDTERM_FB_REFRESH_RATE;

			/* Proceed with reading ALS. */
			lcdterm_st = LCDTERM_ST_ALS1;
		}

		break;

	/*
	 * Read Ambient Light Sensor.
	 *
	 * Get value from the device and use it to calculate LCD backlight.
	 */
	case LCDTERM_ST_ALS1: {
		uint8_t reg = ALS_REG_LUX_HIGH;
		uint8_t raw;

		/* Refresh the LCD even if ALS is unavailable. */
		lcdterm_st = LCDTERM_ST_SENDFB1;
		if (lcdterm_als_dev == NULL)
			break;

		err = i2c_master_transmit_receive(lcdterm_als_dev,
		    &reg, sizeof (reg), &raw, sizeof (raw), 20);
		if (err != ESP_OK) {
			ESP_LOGW("lcdterm",
			    "ALS read failed, keeping backlight: %s",
			    esp_err_to_name(err));
			break;
		}

		/* Convert only a successfully received sample. */
		lcdterm_backlight = raw;

		/*
		 * Calculate light intensity from obtained raw value -
		 * upper half of obtained byte contains exponent,
		 * lower one four most significant bits of mantissa.
		 * The remaining lower four bits of mantissa are
		 * in the Lux Low Byte Register.
		 * Neglect it, since we are not after resolution.
		 *
		 * absolute light intensity = 0.72 * RAW[3:0] * 2^RAW[7:4]
		 *
		 */
		/* Calculate LOG2 for mantissa */
		for (i = 3, j = 0x08; i > 0; i--, j >>= 1) {
			if (lcdterm_backlight & j) {
				break;
			}
		}

		ali = (lcdterm_backlight >> 4) + i - 5;

		if (ali < 0) {
			lcdterm_backlight = 0x01;
		} else if (ali > 7) {
			lcdterm_backlight = 0xff;
		} else {
			lcdterm_backlight = 1 << ali;
		}

		lcdterm_st = LCDTERM_ST_SENDFB1;

	} break;

	/*
	 * Prepare the framebuffer for transmission.
	 * Display hardware status during the startup interval.
	 */
	case LCDTERM_ST_SENDFB1:
		lcdterm_i2c_buf[0] = LCDTERM_REG_FB;

		if (lcdterm_status_end == 0 ||
		    esp_timer_get_time() < lcdterm_status_end) {
			lcdterm_status(lcdterm_i2c_buf + 1);
		} else {
			memcpy(lcdterm_i2c_buf + 1, lcdterm_fb,
			    LCDTERM_FB_SIZE);
		}

		/* LCD backlight. */
		lcdterm_i2c_buf[sizeof (lcdterm_i2c_buf) - 1] =
		    lcdterm_backlight;

		lcdterm_st = LCDTERM_ST_SENDFB2;

		break;

	/*
	 * Send framebuffer to the terminal - phase 2.
	 *
	 * Send framebuffer to the terminal.
	 * First byte of data buffer contains address of framebuffer register.
	 * Last byte of data buffer contains value of calculated LCD backlight.
	 * The terminal automatically increments address pointer after
	 * each byte is received.
	 */
	case LCDTERM_ST_SENDFB2:
		err = i2c_master_transmit(lcdterm_dev,
		    (const uint8_t *)lcdterm_i2c_buf,
		    sizeof (lcdterm_i2c_buf), 100);

		lcdterm_st = LCDTERM_ST_WAIT;

		if (err != ESP_OK) {
			ESP_LOGW("lcdterm", "Framebuffer write failed: %s",
			    esp_err_to_name(err));
			break;
		}

		/*
		 * Start the status indication interval after the
		 * first successful framebuffer transmission.
		 */
		if (lcdterm_status_end == 0) {
			int64_t now = esp_timer_get_time();

			lcdterm_status_end = now + LCDTERM_STATUS_TIME;
			lcdterm_refresh_time = now +
			    LCDTERM_FB_REFRESH_RATE;
		}

		break;
	} /* switch */

	return (err);
}

/* global functions */
/*
 * Initialization routine.
 */
int
lcdterm_init(void)
{
	i2c_master_bus_handle_t bus;
	i2c_device_config_t config = {
		.dev_addr_length = I2C_ADDR_BIT_LEN_7,
		.device_address = LCDTERM_I2C_ADDRESS,
		.scl_speed_hz = 10000,
	};
	int err;

	/* Use the bus already initialized by i2c_init(). */
	err = i2c_master_get_bus_handle(I2C_NUM_0, &bus);
	if (err != ESP_OK)
		return (err);

	err = i2c_master_bus_add_device(bus, &config, &lcdterm_dev);
	if (err != ESP_OK)
		return (err);

	/*
	 * Leave the terminal's welcome screen visible during
	 * the initial delay.
	 */
	lcdterm_refresh_time = esp_timer_get_time() +
	    LCDTERM_INIT_WAIT;
	lcdterm_status_end = 0;

	/* Initial backlight until the first successful ALS read. */
	lcdterm_backlight = 0x01;

	/* ALS is optional; the LCD remains usable without it. */
	config.device_address = ALS_I2C_ADDRESS;
	config.scl_speed_hz = 100000;
	err = i2c_master_bus_add_device(bus, &config, &lcdterm_als_dev);
	if (err != ESP_OK) {
		ESP_LOGW("lcdterm", "ALS initialization failed: %s",
		    esp_err_to_name(err));
	}

	/* Initialize frame buffer to something readable. */
	memcpy(lcdterm_fb,
	    " Tio(c) CarMon  "	/* row 1 */
	    "  2015 - 2026   ",	/* row 2 */
	    sizeof (lcdterm_fb));

	/* Start state machine. */
	lcdterm_st = LCDTERM_ST_WAIT;

	return 0;
}

/*
 * Returns information about framebuffer.
 *
 * Return values:
 *       0 - success
 */
int
lcdterm_fb_info(char **fb_addr, int *fb_size)
{
	/*
	 * 1st byte in framebuffer is reserved - contains
	 * I2C address of framebuffer register.
	 */
	*fb_addr = lcdterm_fb;
	*fb_size = LCDTERM_FB_SIZE;

	return 0;
}
