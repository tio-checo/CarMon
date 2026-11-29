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
 * Respond to one current-data engine RPM request.
 * Only ISO-TP Single Frames with a two-byte OBD payload are supported.
 * Unsupported requests are ignored; bytes after the payload are padding.
 */
static void
ecu_sim_process_request(const can_frame_t *request)
{
	can_frame_t response = { 0 };
	unsigned int rpm_value = ECU_SIM_RPM * 4;
	int err;

	/* Accept data frames addressed to this ECU or to all OBD ECUs. */
	if (request->msgEID.IDE || request->msgEID.RTR ||
	    (request->msgSID.SID != ECU_SIM_FUNCTIONAL_SID &&
	    request->msgSID.SID != ECU_SIM_REQUEST_SID)) {
		return;
	}

	/* SF length, service, PID. Check DLC before accessing payload. */
	if (request->msgEID.DLC < 3 || request->data[0] != 2 ||
	    request->data[1] != OBD_MODE_GET_PID ||
	    request->data[2] != OBD_PID_RPM) {
		return;
	}

	ESP_LOGI("ecu_sim", "RX %03x: mode=%02x, PID=%02x",
	    (unsigned int)request->msgSID.SID,
	    (unsigned int)request->data[1],
	    (unsigned int)request->data[2]);

	/*
	 * RPM = (256 * A + B) / 4. The positive response contains
	 * service 0x41, PID 0x0c, A and B, preceded by SF length 4.
	 * Send a full eight-byte CAN frame, padded with zeroes.
	 */
	response.msgSID.SID = ECU_SIM_RESPONSE_SID;
	response.msgEID.DLC = sizeof (response.data);
	response.data[0] = 4;
	response.data[1] = OBD_MODE_GET_PID | 0x40;
	response.data[2] = OBD_PID_RPM;
	response.data[3] = rpm_value >> 8;
	response.data[4] = rpm_value & 0xff;

	err = can_twai_send(&response, ECU_SIM_TX_TIMEOUT);
	if (err != 0) {
		/* The backend retains its TX buffer if completion times out. */
		ESP_LOGW("ecu_sim", "CAN response failed: %d", err);
		return;
	}

	ESP_LOGI("ecu_sim", "TX %03x: RPM=%u",
	    (unsigned int)ECU_SIM_RESPONSE_SID, (unsigned int)ECU_SIM_RPM);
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
	can_frame_t request;
	int err;

	(void)arg;

	ESP_ERROR_CHECK(carmon_board_init());

	/* Accept standard frames; select the two request IDs in software. */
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
		/* Block while idle rather than polling the receive queue. */
		err = can_twai_receive(&request, ECU_SIM_RX_TIMEOUT);
		if (err == ETIMEDOUT)
			continue;

		if (err != 0) {
			ESP_LOGW("ecu_sim", "CAN receive failed: %d", err);
			vTaskDelay(pdMS_TO_TICKS(1000));
			continue;
		}

		ecu_sim_process_request(&request);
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
