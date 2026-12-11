/*
 ********************************************************************
 *
 * Implements ESP32-S3 UART routines for GPS module
 *
 ********************************************************************
 */

#include <errno.h>
#include <stddef.h>

#include "driver/gpio.h"
#include "driver/uart.h"

#include "carmon_platform.h"

#define	GPS_UART_PORT		UART_NUM_1
#define	GPS_UART_RX_GPIO	GPIO_NUM_18
#define	GPS_UART_RX_BUFSIZE	1024

/*
 * Set up UART1 for NMEA reception from K_RX.
 * The K-line transmitter is left idle.
 */
int
gps_uart_init(void)
{
	const uart_config_t config = {
		.baud_rate = 9600,
		.data_bits = UART_DATA_8_BITS,
		.parity = UART_PARITY_DISABLE,
		.stop_bits = UART_STOP_BITS_1,
		.flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
		.source_clk = UART_SCLK_DEFAULT,
	};
	esp_err_t err;

	if (uart_is_driver_installed(GPS_UART_PORT)) {
		return (0);
	}

	err = uart_driver_install(GPS_UART_PORT, GPS_UART_RX_BUFSIZE, 0,
	    0, NULL, 0);
	if (err != ESP_OK) {
		return (EIO);
	}

	err = uart_param_config(GPS_UART_PORT, &config);
	if (err == ESP_OK) {
		err = uart_set_pin(GPS_UART_PORT, UART_PIN_NO_CHANGE,
		    GPS_UART_RX_GPIO, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
	}
	if (err == ESP_OK) {
		/* Preserve the bias set by the external K-line divider. */
		err = gpio_set_pull_mode(GPS_UART_RX_GPIO, GPIO_FLOATING);
	}
	if (err != ESP_OK) {
		(void) uart_driver_delete(GPS_UART_PORT);
		return (EIO);
	}

	return (0);
}

/*
 * Read one buffered byte without waiting. Call from task context.
 * An empty receive buffer is reported as EAGAIN.
 */
int
gps_uart_read(unsigned char *ch)
{
	int nread;

	if (ch == NULL) {
		return (EINVAL);
	}
	if (!uart_is_driver_installed(GPS_UART_PORT)) {
		return (ENODEV);
	}

	nread = uart_read_bytes(GPS_UART_PORT, ch, 1, 0);
	if (nread < 0) {
		return (EIO);
	}
	if (nread == 0) {
		return (EAGAIN);
	}

	return (0);
}

/*
 * Stop receiving and release the UART driver's resources.
 * Call after the GPS service has stopped reading.
 */
int
gps_uart_suspend(void)
{
	if (uart_is_driver_installed(GPS_UART_PORT) &&
	    uart_driver_delete(GPS_UART_PORT) != ESP_OK) {
		return (EIO);
	}

	return (0);
}
