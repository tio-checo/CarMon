/*********************************************************************
 *
 * Simple OBD ECU simulator for the ESP32-S3 CarMon board.
 * Uses the same board initialization and TWAI backend as the tester.
 *
 *********************************************************************/

#include <errno.h>
#include <stdlib.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "carmon_platform.h"
#include "can_hal.h"
#include "can_isotp.h"
#include "can_twai.h"
#include "obd.h"

/* CAN configuration: standard identifiers, normal mode, 500 kbit/s. */
#define	ECU_SIM_BITRATE		500000
#define	ECU_SIM_FUNCTIONAL_SID	0x7df
#define	ECU_SIM_REQUEST_SID	0x7e0
#define	ECU_SIM_RESPONSE_SID	0x7e8

/* Change this value to simulate a different engine speed. */
#define	ECU_SIM_RPM		1500

/* Timeouts are in milliseconds, as required by the shared backend. */
#define	ECU_SIM_RX_TIMEOUT	1000
#define	ECU_SIM_TX_TIMEOUT	100

/* Time between heartbeat LED transitions, in microseconds. */
#define	ECU_SIM_HEARTBEAT_PERIOD	500000

/* Receive functional OBD requests sent to all ECUs. */
static const can_isotp_addr_t ecu_sim_request_addr = {
	.tx_id = ECU_SIM_RESPONSE_SID,
	.rx_id = ECU_SIM_FUNCTIONAL_SID,
};

/* Match the existing logger, which sends Flow Control on 0x7df. */
static const can_isotp_addr_t ecu_sim_response_addr = {
	.tx_id = ECU_SIM_RESPONSE_SID,
	.rx_id = ECU_SIM_FUNCTIONAL_SID,
};

/*
 * Toggle active-low D1 independently of blocking CAN operations.
 * Called from the ESP timer task; GPIO is initialized by board.c.
 */
static void
ecu_sim_heartbeat_cb(void *arg)
{
	static int level = 1;

	(void)arg;

	level = !level;
	(void)gpio_set_level(CARMON_GPIO_HEARTBEAT, level);
}

/*
 * Respond to current-data RPM and EGT bank 1 requests.
 * ISO-TP supplies the OBD payload without PCI or CAN padding.
 * Unsupported requests are ignored.
 */
static void
ecu_sim_process_request(const uint8_t *request, int ln)
{
	uint8_t response[11] = { 0 };
	unsigned int rpm_value = ECU_SIM_RPM * 4;
	int response_ln, err;

	/* The request contains only the service and PID. */
	if (ln != 2 || request[0] != OBD_MODE_GET_PID) {
		return;
	}

	switch (request[1]) {
	case OBD_PID_RPM:
		/* RPM = (256 * A + B) / 4. */
		response[2] = rpm_value >> 8;
		response[3] = rpm_value & 0xff;
		response_ln = 4;
		break;

	case OBD_PID_EGT1:
		/*
		 * Four supported sensors, followed by four temperatures.
		 * Raw temperature = (degrees Celsius + 40) * 10.
		 */
		response[2] = 0x0f;

		response[3] = 0x09;	/* EGT11: 200 degrees Celsius. */
		response[4] = 0x60;
		response[5] = 0x0b;	/* EGT12: 250 degrees Celsius. */
		response[6] = 0x54;
		response[7] = 0x0d;	/* EGT13: 300 degrees Celsius. */
		response[8] = 0x48;
		response[9] = 0x0f;	/* EGT14: 350 degrees Celsius. */
		response[10] = 0x3c;

		response_ln = sizeof (response);
		break;

	default:
		return;
	}

	response[0] = OBD_MODE_GET_PID | 0x40;
	response[1] = request[1];

	ESP_LOGI("ecu_sim", "RX %03x: mode=%02x, PID=%02x",
	    (unsigned int)ECU_SIM_FUNCTIONAL_SID,
	    (unsigned int)request[0], (unsigned int)request[1]);

	/* ISO-TP adds PCI, padding and segmentation when needed. */
	err = can_isotp_send(&ecu_sim_response_addr, response,
	    response_ln, ECU_SIM_TX_TIMEOUT);
	if (err != 0) {
		/* A CAN timeout does not cancel the pending frame. */
		ESP_LOGW("ecu_sim", "ISO-TP response failed: %d", err);
		return;
	}

	ESP_LOGI("ecu_sim", "TX %03x: PID=%02x, payload=%d bytes",
	    (unsigned int)ECU_SIM_RESPONSE_SID,
	    (unsigned int)request[1], response_ln);
}

/*
 * This task is the only owner of the CAN backend.
 * Keep initialization on CPU1 so that its CAN interrupt is allocated
 * on the same CPU as in the main application. No RTL timer is needed.
 */
static void
ecu_sim_task(void *arg)
{
	esp_timer_handle_t heartbeat_timer;
	const esp_timer_create_args_t heartbeat_config = {
		.callback = ecu_sim_heartbeat_cb,
		.name = "ecu_heartbeat",
	};
	/* Functional requests fit into one Classical CAN Single Frame. */
	uint8_t request[7];
	int request_ln, err;

	(void)arg;

	ESP_ERROR_CHECK(carmon_board_init());

	/* Accept standard frames; ISO-TP selects the receive identifier. */
	err = can_twai_configure(MODE_NORMAL, ECU_SIM_BITRATE, 1, 0, 0);
	if (err != 0) {
		ESP_LOGE("ecu_sim", "CAN initialization failed: %d", err);
		vTaskDelete(NULL);
		return;
	}

	/* Start a 1 Hz heartbeat once CAN initialization succeeds. */
	ESP_ERROR_CHECK(esp_timer_create(&heartbeat_config, &heartbeat_timer));
	ESP_ERROR_CHECK(esp_timer_start_periodic(heartbeat_timer,
	    ECU_SIM_HEARTBEAT_PERIOD));

	ESP_LOGI("ecu_sim", "Ready: CAN 500 kbit/s, RPM=%u",
	    (unsigned int)ECU_SIM_RPM);

	for (;;) {
		/* Wait for a complete OBD payload on the functional ID. */
		err = can_isotp_recv(&ecu_sim_request_addr, request,
		    sizeof (request), &request_ln, ECU_SIM_RX_TIMEOUT);
		if (err == ETIMEDOUT)
			continue;

		if (err != 0) {
			ESP_LOGW("ecu_sim", "ISO-TP receive failed: %d", err);
			vTaskDelay(pdMS_TO_TICKS(1000));
			continue;
		}

		ecu_sim_process_request(request, request_ln);
	}
}

/* Start the simulator independently of the main CarMon application. */
void
app_main(void)
{
	if (xTaskCreatePinnedToCore(ecu_sim_task, "ecu_sim", 4096, NULL, 5,
	    NULL, 1) != pdPASS) {
		ESP_LOGE("ecu_sim", "Cannot create ECU simulator task");
		abort();
	}
}
