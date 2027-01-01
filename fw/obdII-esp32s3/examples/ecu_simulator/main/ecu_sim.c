/*********************************************************************
 *
 * Simple OBD ECU simulator for the ESP32-S3 CarMon board.
 * Uses the same board initialization and TWAI backend as the tester.
 *
 *********************************************************************/

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "carmon_platform.h"
#include "can_hal.h"
#include "can_isotp.h"
#include "can_twai.h"
#include "helpers.h"
#include "obd.h"
#include "ecu_sim_pid.h"
#include "ecu_sim_time.h"
#include "gps_sim.h"

/* CAN configuration: standard identifiers, normal mode, 500 kbit/s. */
#define	ECU_SIM_BITRATE		500000
#define	ECU_SIM_FUNCTIONAL_SID	0x7df
#define	ECU_SIM_REQUEST_SID	0x7e0
#define	ECU_SIM_RESPONSE_SID	0x7e8
#define	ECU_SIM_WAKE_SID	0x2c0

/* Timeouts are in milliseconds, as required by the shared backend. */
#define	ECU_SIM_RX_TIMEOUT	1000
#define	ECU_SIM_TX_TIMEOUT	100

/* Time between heartbeat LED transitions, in microseconds. */
#define	ECU_SIM_HEARTBEAT_PERIOD	500000

/* Simulated engine running time, in microseconds. */
#define	ECU_SIM_RUN_US		18000000LL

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
 * Respond to the standard and Toyota PIDs used by autoscan.
 * ISO-TP supplies the OBD payload without PCI or CAN padding.
 * Unsupported requests are ignored.
 */
static void
ecu_sim_process_request(const uint8_t *request, int ln)
{
	static int64_t stop_at;
	static bool stopped;

	uint8_t response[ECU_SIM_RESPONSE_MAX];
	int response_ln, err;

	response_ln = ecu_sim_pid_response(request, ln, response,
	    sizeof (response));

	if (response_ln == 0) {
		return;
	}

	/* Start the test with the first RPM request. */
	if (response[1] == OBD_PID_RPM) {
		if (stop_at == 0) {
			stop_at = esp_timer_get_time() + ECU_SIM_RUN_US;
		} else if (!stopped && esp_timer_get_time() >= stop_at) {
			stopped = true;
			ESP_LOGI("ecu_sim", "Engine stopped");
		}

		/* Keep replying so the logger can detect the transition. */
		if (stopped) {
			response[2] = 0;
			response[3] = 0;
		}
	} else if (response[1] == OBD_PID_SPEED && stopped) {
		response[2] = 0;
	}

#if 0
	ESP_LOGI("ecu_sim", "RX %03x: mode=%02x, PID=%02x",
	    (unsigned int)ECU_SIM_FUNCTIONAL_SID,
	    (unsigned int)request[0], (unsigned int)request[1]);
#endif

	/* ISO-TP adds PCI, padding and segmentation when needed. */
	err = can_isotp_send(&ecu_sim_response_addr, response,
	    response_ln, ECU_SIM_TX_TIMEOUT);
	if (err != 0) {
		ESP_LOGW("ecu_sim", "ISO-TP response failed: %d", err);
		return;
	}

#if 0
	ESP_LOGI("ecu_sim", "TX %03x: PID=%02x, payload=%d bytes",
	    (unsigned int)ECU_SIM_RESPONSE_SID,
	    (unsigned int)request[1], response_ln);
#endif
}

/* Wake a passive logger even when the simulated ECU is off. */
static void
ecu_sim_send_wake(void)
{
	static const can_frame_t wake_frame = {
		.msgSID = {
			.SID = ECU_SIM_WAKE_SID,
		},
		.msgEID = {
			.DLC = 8,
		},
	};
	int err;

	err = can_twai_send(&wake_frame, ECU_SIM_TX_TIMEOUT);
	if (err != 0) {
		ESP_LOGW("ecu_sim", "Wake frame TX failed: %d", err);
	} else {
		ESP_LOGI("ecu_sim", "TX %03x: CAN activity",
		    (unsigned int)ECU_SIM_WAKE_SID);
	}
}

/*
 * Simulate CAN activity without an ECU until Enter is pressed.
 * Incoming requests must not restart the one-second wake timer.
 */
static void
ecu_sim_wait_for_enter(void)
{
	can_frame_t frame;
	int64_t wake_at;
	bool start;
	char c;

	ESP_LOGI("ecu_sim", "ECU off: press Enter on USB to enable OBD");
	esp_timer_set(&wake_at, 0);
	for (;;) {
		if (esp_timer_expired(wake_at)) {
			esp_timer_set(&wake_at, US_PER_SECOND);
			ecu_sim_send_wake();
		}

		/* The default USB Serial/JTAG console reads without waiting. */
		start = read(STDIN_FILENO, &c, 1) == 1 &&
		    (c == '\r' || c == '\n');

		/*
		 * Bypass ISO-TP so even a First Frame gets no Flow Control.
		 * Drain the queue once more on Enter to discard old requests.
		 */
		while (can_twai_receive(&frame, 0) == 0)
			;
		if (start)
			return;

		vTaskDelay(1);
	}
}

/*
 * This task is the only owner of the CAN backend.
 * Keep initialization on CPU1 so that its CAN interrupt is allocated
 * on the same CPU as in the main application.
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

	ecu_sim_wait_for_enter();
	ESP_LOGI("ecu_sim", "Ready: CAN 500 kbit/s, RPM=%u",
	    (unsigned int)ECU_SIM_RPM);

	for (;;) {
		/* Wait for a complete OBD payload on the functional ID. */
		err = can_isotp_recv(&ecu_sim_request_addr, request,
		    sizeof (request), &request_ln, ECU_SIM_RX_TIMEOUT);

		/*
		 * Timeout indicates that CarMon is not up yet or waiting
		 * in listen-only mode for ECU. So send out wake-up CAN frame.
		 */
		if (err == ETIMEDOUT) {
			ecu_sim_send_wake();
			continue;
		}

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
	esp_err_t err;

	if (xTaskCreatePinnedToCore(ecu_sim_task, "ecu_sim", 4096, NULL, 5,
	    NULL, 1) != pdPASS) {
		ESP_LOGE("ecu_sim", "Cannot create ECU simulator task");
		abort();
	}

	/* CAN starts immediately; network initialization runs on CPU0. */
	err = ecu_sim_time_init();
	if (err != ESP_OK) {
		ESP_LOGE("ecu_sim", "Time task initialization failed: %s",
		    esp_err_to_name(err));
	}

	err = gps_sim_init();
	if (err != ESP_OK) {
		ESP_LOGE("ecu_sim", "GPS task initialization failed: %s",
		    esp_err_to_name(err));
	}
}
