/*
 * Simulate a stationary GPS receiver on the board's K-line output.
 * Send GPRMC and GPGGA once per second after NTP synchronization.
 */

#include <stdio.h>
#include <sys/time.h>
#include <time.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ecu_sim_time.h"
#include "gps_sim.h"

#define	GPS_SIM_UART		UART_NUM_1
#define	GPS_SIM_TX_GPIO		GPIO_NUM_8
#define	GPS_SIM_PERIOD_MS	1000

/* NMEA coordinates: degrees and decimal minutes, northern/eastern. */
#define	GPS_SIM_LATITUDE	"5005.0000"
#define	GPS_SIM_LONGITUDE	"01425.0000"

/*
 * Keep Q3 off while configuring UART1, then route inverted TX to K_TX.
 * RX is unused. UART writes may block only this GPS simulation task.
 */
static esp_err_t
gps_sim_uart_init(void)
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

	if (uart_is_driver_installed(GPS_SIM_UART))
		return (ESP_ERR_INVALID_STATE);

	/* GPIO low releases K-line through the external MOSFET. */
	err = gpio_set_level(GPS_SIM_TX_GPIO, 0);
	if (err != ESP_OK)
		return (err);
	err = gpio_set_direction(GPS_SIM_TX_GPIO, GPIO_MODE_OUTPUT);
	if (err != ESP_OK)
		return (err);

	err = uart_driver_install(GPS_SIM_UART, 256, 0, 0, NULL, 0);
	if (err != ESP_OK)
		return (err);

	err = uart_param_config(GPS_SIM_UART, &config);
	if (err == ESP_OK)
		err = uart_set_line_inverse(GPS_SIM_UART, UART_SIGNAL_TXD_INV);
	if (err == ESP_OK)
		err = uart_disable_rx_intr(GPS_SIM_UART);
	if (err == ESP_OK) {
		/* Set inversion before connecting UART TX to the MOSFET. */
		err = uart_set_pin(GPS_SIM_UART, GPS_SIM_TX_GPIO,
		    UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
	}
	if (err != ESP_OK) {
		(void)uart_driver_delete(GPS_SIM_UART);
		(void)gpio_set_direction(GPS_SIM_TX_GPIO, GPIO_MODE_OUTPUT);
	}

	return (err);
}

/* Add the NMEA envelope and XOR checksum, then copy bytes to UART. */
static esp_err_t
gps_sim_send_sentence(const char *body)
{
	char sentence[83];
	const char *p;
	unsigned int checksum = 0;
	int len;

	for (p = body; *p != '\0'; p++)
		checksum ^= (unsigned char)*p;

	/* At most 82 characters, including '$', checksum and CR/LF. */
	len = snprintf(sentence, sizeof (sentence), "$%s*%02X\r\n",
	    body, checksum);
	if (len < 0 || (size_t)len >= sizeof (sentence))
		return (ESP_ERR_INVALID_SIZE);

	if (uart_write_bytes(GPS_SIM_UART, sentence, len) != len)
		return (ESP_FAIL);

	return (ESP_OK);
}

/*
 * Build both sentences from one UTC timestamp and the same fixed position.
 * Zero speed matches the simulator's current OBD vehicle-speed response.
 */
static esp_err_t
gps_sim_send_position(void)
{
	struct timeval now;
	struct tm utc;
	char clock[7], date[7], body[77];
	long fraction;
	int len;
	esp_err_t err;

	if (gettimeofday(&now, NULL) != 0 ||
	    gmtime_r(&now.tv_sec, &utc) == NULL ||
	    strftime(clock, sizeof (clock), "%H%M%S", &utc) != 6 ||
	    strftime(date, sizeof (date), "%d%m%y", &utc) != 6) {
		return (ESP_FAIL);
	}
	fraction = now.tv_usec / 10000;

	/* Valid fix, stationary position, zero course, autonomous mode. */
	len = snprintf(body, sizeof (body),
	    "GPRMC,%s.%02ld,A," GPS_SIM_LATITUDE ",N,"
	    GPS_SIM_LONGITUDE ",E,0.0,0.0,%s,,,A", clock, fraction, date);
	if (len < 0 || (size_t)len >= sizeof (body))
		return (ESP_ERR_INVALID_SIZE);
	err = gps_sim_send_sentence(body);
	if (err != ESP_OK)
		return (err);

	/* GPS fix, eight satellites, HDOP 0.9, altitude 250 m MSL. */
	len = snprintf(body, sizeof (body),
	    "GPGGA,%s.%02ld," GPS_SIM_LATITUDE ",N,"
	    GPS_SIM_LONGITUDE ",E,1,08,0.9,250.0,M,45.0,M,,",
	    clock, fraction);
	if (len < 0 || (size_t)len >= sizeof (body))
		return (ESP_ERR_INVALID_SIZE);

	return (gps_sim_send_sentence(body));
}

/* Own UART1 independently of the CAN and NTP tasks. */
static void
gps_sim_task(void *arg)
{
	TickType_t last_wake;
	esp_err_t err;

	(void)arg;

	err = gps_sim_uart_init();
	if (err != ESP_OK) {
		ESP_LOGE("gps_sim", "UART initialization failed: %s",
		    esp_err_to_name(err));
		vTaskDelete(NULL);
		return;
	}

	ESP_LOGI("gps_sim", "Waiting for NTP time...");
	while (!ecu_sim_time_ready())
		vTaskDelay(pdMS_TO_TICKS(1000));

	ESP_LOGI("gps_sim", "Sending NMEA on GPIO8: 9600 baud, 1 Hz");
	last_wake = xTaskGetTickCount();
	for (;;) {
		err = gps_sim_send_position();
		if (err != ESP_OK) {
			ESP_LOGW("gps_sim", "NMEA transmission failed: %s",
			    esp_err_to_name(err));
		}

		(void)xTaskDelayUntil(&last_wake,
		    pdMS_TO_TICKS(GPS_SIM_PERIOD_MS));
	}
}

/* Start once; UART setup and NTP waiting run in the new task. */
esp_err_t
gps_sim_init(void)
{
	if (xTaskCreatePinnedToCore(gps_sim_task, "gps_sim", 4096,
	    NULL, 4, NULL, 0) != pdPASS) {
		return (ESP_ERR_NO_MEM);
	}

	return (ESP_OK);
}
