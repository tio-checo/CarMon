/*********************************************************************
 *
 * Handles OBD communication layer with ECU. This layer is independent
 * on real communication protocol used (KWP2000, CAN ...).
 *
 *********************************************************************/

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "can_isotp.h"
#include "can_hal.h"
#include "can_twai.h"
#include "carmon.h"
#include "ee24.h"
#include "heartbeat.h"
#include "helpers.h"
#include "mon.h"
#include "pic_core.h"

#ifdef KWP2K_MODULE
#include "kwp2k.h"
#endif

#include "master_comm.h"
#include "obd.h"
#include "utils.h"

#include "driver/gptimer.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

/* local constants */

/* number of bytes per one DTC */
#define	OBD_BYTES_PER_DTC	2

/* number of DTCs per one frame */
#define	OBD_DTCS_PER_PKT	3

/* max time in us between dtc packets sent from ECU */
#define	OBD_DTC_PKT_TOUT	150000

/* local macros */

/* Returns TRUE if "freeze frame" data are requested; FALSE otherwise. */
#define	OBD_IS_FREEZE_FRAME	(obd_freeze_frame_num != -1)

/* Calculates packet number which contains specified DTC. */
#define	OBD_DTC_PKT_NUM(dtc_num)	((dtc_num) / OBD_DTCS_PER_PKT)

/* Calculates index in DTC cache which contains specified DTC. */
#define	OBD_DTC_CACHE_INDEX(dtc_num)	\
    (((dtc_num) % OBD_DTCS_PER_PKT) * OBD_BYTES_PER_DTC)

/* Returns TRUE if DTC is in DTC cache; FALSE otherwise. */
#define	OBD_DTC_IN_CACHE(dtc_num)	\
    ((obd_dtc_cache.pkt_num == OBD_DTC_PKT_NUM(dtc_num)) && \
    ((obd_dtc_cache.dtcs[OBD_DTC_CACHE_INDEX(dtc_num)] != 0) || \
    (obd_dtc_cache.dtcs[OBD_DTC_CACHE_INDEX(dtc_num) + 1] != 0)))

/* Autoscan task parameters */
#define	OBD_AUTOSCAN_PERIOD_US		10000	/* 10ms default period */
#define	OBD_AUTOSCAN_STACK_SIZE		4096
#define	OBD_AUTOSCAN_PRIORITY		10
#define	OBD_AUTOSCAN_SAMPLE_QUEUE_SIZE	256

/* Number of timer callback timestamps retained for diagnostics. */
#define	OBD_AUTOSCAN_TS_SIZE		64

/*
 * When CAN communication with ECU is lost, switch to listen-only mode
 * and wait until CAN bus becomes active again. Wait for 0x2c0-0x2cf SIDs.
 */
#define	OBD_AUTOSCAN_WAKE_SID		0x2c0
#define	OBD_AUTOSCAN_WAKE_MASK		0x7f0

/* Consider CAN inactive after three seconds without traffic. */
#define	OBD_CAN_IDLE_TIMEOUT	(3 * US_PER_SECOND)

/* local types */

/* autoscan states */
typedef enum {
	OBD_AUTOSCAN_IDLE = 0,
	OBD_AUTOSCAN_AUTONOMOUS,
	OBD_AUTOSCAN_INTERACTIVE,
	OBD_AUTOSCAN_STOPPING
} obd_autoscan_state_t;

/*
 * Timing statistics for a single measured quantity.
 * All time values are expressed in microseconds.
 */
typedef struct {
	uint64_t	min;
	uint64_t	max;
	uint64_t	sum;
	uint32_t	cnt;
} obd_time_stat_t;

/*
 * Upper limits of absolute sampling period deviations
 * in microseconds. The last bin contains larger deviations.
 */
static const uint32_t obd_period_limits[] = {
	50, 100, 250, 500, 1000, 2000, 5000
};

#define	OBD_PERIOD_LIMITS	(sizeof (obd_period_limits) / \
				    sizeof (obd_period_limits[0]))
#define	OBD_PERIOD_BINS		(OBD_PERIOD_LIMITS + 1)

/* Autonomous PID acquisition statistics. */
typedef struct {
	obd_time_stat_t	timer;
	obd_time_stat_t	task;
	obd_time_stat_t	period;
	obd_time_stat_t	tx;
	obd_time_stat_t	rx;
	obd_time_stat_t	total;

	uint32_t	period_us;
	uint32_t	period_hist[OBD_PERIOD_BINS];
	uint32_t	overruns;
	uint32_t	max_pending;
	uint32_t	dropped;
	uint32_t	errors;
	uint32_t	ts_lost;
} obd_autoscan_stat_t;

/* local variables */

/* Shared between port_task() and the autoscan task. */
static _Atomic(obd_autoscan_state_t) obd_autoscan_state;

/* Used to wake the autoscan task on start and stop requests. */
static TaskHandle_t obd_autoscan_handle;

/* Acknowledge interactive autoscan stop after CAN is released. */
static BOOL obd_interactive_stop_ack;

/* The autoscan task produces samples and port_task() consumes them. */
static QueueHandle_t obd_autoscan_sample_queue;
static StaticQueue_t obd_autoscan_sample_queue_control;

/* Autonomous acquisition statistics. */
static obd_autoscan_stat_t obd_stat;

/* Protect statistics and timestamps shared with the timer ISR. */
static portMUX_TYPE obd_stat_lock = portMUX_INITIALIZER_UNLOCKED;

/*
 * Timer callback timestamps.
 *
 * Keep timestamps for pending notifications so that a delayed
 * acquisition can still be matched with its timer expiration.
 */
static int64_t obd_timer_ts[OBD_AUTOSCAN_TS_SIZE];
static uint32_t obd_timer_seq;

/* Hardware timer interrupt latency in microseconds. */
static uint64_t obd_timer_latency[OBD_AUTOSCAN_TS_SIZE];

/* Currently configured hardware timer period in microseconds. */
static uint32_t obd_timer_period;

/* Type of lower communication layer */
static OBD_COMM_MODE obd_comm_mode;

/* pointer to lower layer functions for sending/receiving OBD packet */
static int (*obd_send)(unsigned char *data, int ln);
static int (*obd_recv)(unsigned char **data, int *ln);

/* ECU responds to PID requests. */
static _Atomic(BOOL) ecu_online = FALSE;

/* CAN bus activity independent of ECU availability. */
static _Atomic(BOOL) can_active = FALSE;

/*
 * Definition of PID groups utilized in autoscan mode.
 */
static obd_pid_groups_t	obd_pid_groups;

/* PID requested by a single master command. */
static unsigned char obd_pid;

/* "freeze frame" number */
static int obd_freeze_frame_num;

/* OBD ECU state machine */
static enum {
	OBD_ECU_ST_IDLE = 0,	/* machine idle */
	OBD_ECU_ST_GETPID,	/* ask for PID value */
	OBD_ECU_ST_SENDPID,	/* send PID value to master */
	OBD_ECU_ST_GETPERMDTC,	/* get confirmed DTC */
	OBD_ECU_ST_SENDDTC,	/* send DTC to master */
	OBD_ECU_ST_RESETDTC,	/* Reset/clear DTCs, freeze frames, ... */
	OBD_ECU_ST_SENDRESETDTCRES	/* Send result of reset operation */
} obd_ecu_st;

/* packet to be sent to ECU */
static unsigned char obd_packet_ecu[OBD_ECU_PACKET_MAXLN];

/* communication module */
/* state machine handling sending response to master */
static enum {
	OBD_COMM_ST_IDLE = 0,		/* machine idle */
	OBD_COMM_ST_WAIT4KWP2KCONFDONE	/* wait until KWP 2000 module is done
					   with configuration */
} obd_comm_st;
/* structure holding ACK/NAK response to master */
static mcom_response_t obd_resp_ack_nak;
/* structure holding data response to master */
static mcom_response_t obd_resp_data;
/* buffer holding response data payload */
static unsigned char obd_resp_data_buf[OBD_ECU_PACKET_MAXLN];

/* Packet sequence. Used by master to detect packet loss. */
static int pkt_num;

/* Mapping between CAN frames (Toyota 2AD-FTV engine) and OBD PIDs. */
static const struct obd_can_map {
	int		canid;	/* CAN ID - SID in this particular case */
	unsigned char	pid;	/* OBD PID */
	unsigned char	offset;	/* position of PID data within CAN frame */
	unsigned char	ln;	/* number of data bytes representing PID */
	long		add;	/* additive constant */
	long		mul;	/* multiplication constant */
	long		div;	/* division constant */
} obd_can_map_verso[] = {
	/* Engine RPM */
	{ 0x2c4, 0x0c, 0, 2, 0, 4 * 1000, 1285 },
	/* Accelerator pedal position D */
	{ 0x2c1, 0x49, 6, 1, 0, 255, 202 }
};

/* List of structures holding PID values obtained via snooping CAN bus */
static struct obd_can_pid_value {
	BOOL	valid;			/* TRUE if data are valid */
	unsigned char	data[2];	/* PID data */	
} obd_can_pid_values[sizeof (obd_can_map_verso) /
    sizeof (struct obd_can_map)];

/* Sample interval for periodic PID acquisition, in microseconds. */
static uint32_t obd_sr;

/* Timer used to determine the last packet when reading permanent DTCs. */
static int64_t obd_timer;

/* Number of DTC to be obtained. */
static int obd_dtc_num;

/* Caches up to three DTCs returned from ECU in form of one packet. */
static struct obd_dtc_cache_t {
	/* packet number */
	int	pkt_num;
	/* DTC chache */
	unsigned char	dtcs[OBD_DTCS_PER_PKT * OBD_BYTES_PER_DTC];
} obd_dtc_cache;

/* local functions */

/*
 * Configure the OBD communication mode.
 * CAN configuration completes before returning.
 *
 * Returns:
 *   0       Communication mode selected successfully.
 *   EINVAL  Invalid packet length or unsupported communication mode.
 *   EIO     CAN configuration failed.
 */
static int obd_set_comm_mode(OBD_COMM_MODE mode);

static int obd_autoscan_get_curr_pid(void);
static void obd_autoscan_move_to_next_pid(void);

/*
 * Add one time measurement to the statistics.
 * Caller must hold obd_stat_lock.
 */
static void
obd_stat_add(obd_time_stat_t *stat, uint64_t value)
{
	if (stat->cnt == 0 || value < stat->min) {
		stat->min = value;
	}

	if (stat->cnt == 0 || value > stat->max) {
		stat->max = value;
	}

	stat->sum += value;
	stat->cnt++;
}

/*
 * Update sampling period statistics and the histogram
 * of absolute deviations from the configured period.
 * Caller must hold obd_stat_lock.
 */
static void
obd_stat_add_period(uint64_t period)
{
	uint64_t deviation;
	size_t i;

	obd_stat_add(&obd_stat.period, period);

	if (period >= obd_stat.period_us) {
		deviation = period - obd_stat.period_us;
	} else {
		deviation = obd_stat.period_us - period;
	}

	for (i = 0; i < OBD_PERIOD_LIMITS; i++) {
		if (deviation <= obd_period_limits[i]) {
			break;
		}
	}

	obd_stat.period_hist[i]++;
}

/*
 * Read one current PID in autoscan mode.
 * On success, response contains the service, PID and raw value.
 */
static int
obd_autoscan_read_pid(uint8_t pid, uint8_t *response, int capacity, int *len,
    int64_t *tx_done)
{
	static const can_isotp_addr_t addr = {
		.tx_id = 0x7df,
		.rx_id = 0x7e8,
		.rx_mask = 0x7f8,
	};

	const uint8_t request[] = {
		OBD_GET_MODE_FROM_PID(pid), pid
	};

	int64_t deadline, remaining;
	int err;

	/* Send out PID request with 100ms timeout */
	err = can_isotp_send(&addr, request, sizeof (request), 100);

	/* Record completion of the synchronous transmit operation. */
	*tx_done = esp_timer_get_time();

	if (err != 0) {
		ESP_LOGW("obd", "PID %02X TX failed: %d",
		    (unsigned int)pid, err);
		return (err);
	}

	/*
	 * Keep the original receive timeout when discarding
	 * responses for other PIDs.
	 * Go with 200ms timeout.
	 */
	deadline = esp_timer_get_time() + 200000;

	/*
	 * Wait until valid PID response is received or error occurs.
	 * Filter out responses for other PIDs which may have come
	 * from other ECU.
	 * Go with 200ms timeout.
	 */
	for (;;) {
		/* Recalculate remaining timeout */
		remaining = deadline - esp_timer_get_time();
		if (remaining <= 0) {
			return (ETIMEDOUT);
		}

		err = can_isotp_recv(&addr, response, capacity, len,
		    (int)((remaining + 999) / 1000));

		if (err != 0) {
			ESP_LOGW("obd", "PID %02X RX failed: %d",
			    (unsigned int)pid, err);
			return (err);
		}

		/* Frame too short */
		if (*len < 3) {
			return (EPROTO);
		}

		/*
		 * Discard positive responses for other PIDs.
		 * These may have been sent by another ECU in
		 * response to a previous request.
		 */
		if (response[1] != pid &&
		    (response[0] == (OBD_MODE_GET_PID | 0x40) ||
		    response[0] == (OBD_MODE_GET_PID_TOYOTA | 0x40))) {
			continue;
		}

		/* Validate the response to the current request. */
		if (response[0] != (request[0] | 0x40) ||
		    response[1] != pid) {
			return (EPROTO);
		}

		return (0);
	}
}

/* Copy one queued sample to port_task() without waiting. */
BOOL
obd_autoscan_get_sample(obd_autoscan_sample_t *sample)
{
	return (xQueueReceive(obd_autoscan_sample_queue, sample, 0) ==
	    pdPASS);
}

/*
 * Called from the GPTimer interrupt on CPU1.
 *
 * Schedule the next alarm relative to the previous alarm
 * to avoid accumulating interrupt dispatch delays.
 *
 * Record the callback timestamp before waking the autoscan task.
 */
static bool IRAM_ATTR
obd_autoscan_timer_cb(gptimer_handle_t timer,
    const gptimer_alarm_event_data_t *edata, void *arg)
{
	TaskHandle_t task = arg;
	BaseType_t wake = pdFALSE;
	int64_t now = esp_timer_get_time();
	uint32_t index;
	gptimer_alarm_config_t alarm = { 0 };

	portENTER_CRITICAL_ISR(&obd_stat_lock);

	/* Ignore a pending interrupt after stopping the timer. */
	if (obd_timer_period == 0) {
		portEXIT_CRITICAL_ISR(&obd_stat_lock);
		return (false);
	}

	alarm.alarm_count = edata->alarm_value + obd_timer_period;

	index = obd_timer_seq % OBD_AUTOSCAN_TS_SIZE;

	obd_timer_ts[index] = now;
	obd_timer_latency[index] =
	    edata->count_value - edata->alarm_value;

	obd_timer_seq++;

	portEXIT_CRITICAL_ISR(&obd_stat_lock);

	/* Rearm the timer for the next sampling interval. */
	ESP_ERROR_CHECK(gptimer_set_alarm_action(timer, &alarm));

	vTaskNotifyGiveFromISR(task, &wake);

	return (wake == pdTRUE);
}

/*
 * Handle autonomous and interactive PID acquisition.
 *
 * Start the periodic timer when acquisition is enabled.
 * Consume one notification per sampling interval, keeping
 * pending notifications if acquisition takes longer.
 *
 * Remain blocked while acquisition is disabled.
 */
static void
obd_autoscan_task(void *arg)
{
	/* Acquisition timing. */
	int64_t last_start = 0;
	int64_t start;
	int64_t tx_done;
	int64_t end;
	int64_t wake;
	int64_t can_idle_timer = 0;
	uint32_t timer_seq = 0;
	uint32_t pending;

	gptimer_handle_t timer;
	uint32_t auto_period_us = OBD_AUTOSCAN_PERIOD_US;
	bool timer_running = false;
	unsigned char *sr_pv;
	int sr_ln;

	/* Local states */
	enum {
		OBD_AUTOSCAN_CAN_NORMAL,	/* Reading PIDs from ECU */
		OBD_AUTOSCAN_CAN_LISTEN,	/* Wait for CAN bus online */
		OBD_AUTOSCAN_CAN_RESTORE	/* Restore ECU communication */
	} can_state;

	/* OBD response packet */
	obd_autoscan_sample_t sample = { 0 };

	/*
	 * Use a dedicated hardware timer with 1 us resolution.
	 * Allocate its interrupt on the autoscan task's CPU.
	 */
	const gptimer_config_t config = {
		.clk_src = GPTIMER_CLK_SRC_DEFAULT,
		.direction = GPTIMER_COUNT_UP,
		.resolution_hz = 1000000,
		.intr_priority = 2,
	};

	const gptimer_event_callbacks_t callbacks = {
		.on_alarm = obd_autoscan_timer_cb,
	};

	(void)arg;

	/*
	 * Read the autonomous sampling interval from cached
	 * EEPROM parameters only once after power up.
	 */
	if (ee24_getpar(CM_EEPAR_SR, &sr_ln, &sr_pv) == 0 && sr_ln == 2) {
		uint32_t period_ms = 256U * sr_pv[0] + sr_pv[1];

		/* Keep the default if the stored period is zero. */
		if (period_ms != 0) {
			auto_period_us = period_ms * 1000U;
		}
	}

	/*
	 * Create the hardware timer and install its interrupt
	 * handler on CPU1. Leave the counter stopped until
	 * autoscan is requested.
	 */
	ESP_ERROR_CHECK(gptimer_new_timer(&config, &timer));

	ESP_ERROR_CHECK(gptimer_register_event_callbacks(timer,
	    &callbacks, xTaskGetCurrentTaskHandle()));

	ESP_ERROR_CHECK(gptimer_enable(timer));

	ESP_LOGI("obd", "GPTimer initialized on CPU%d",
	    xPortGetCoreID());

	/*
	 * Start in normal mode.
	 * If ECU is not ready yet, listen-only mode will be entered.
	 */
	can_state = OBD_AUTOSCAN_CAN_NORMAL;

	for (;;) {
		obd_autoscan_state_t state;
		uint8_t pid;
		int err;

		/*
		 * Wait for a start request, a stop request or
		 * a periodic timer notification.
		 */
		pending = ulTaskNotifyTake(pdFALSE, portMAX_DELAY);

		/* Record the time at which execution resumed. */
		wake = esp_timer_get_time();

		state = obd_autoscan_state;

		/* Ignore stale notifications while idle. */
		if (state == OBD_AUTOSCAN_IDLE) {
			continue;
		}

		/* Leaving autoscan mode. */
		if (state == OBD_AUTOSCAN_STOPPING) {
			/*
			 * Stop generating sampling notifications
			 * before discarding outstanding ones.
			 */
			if (timer_running) {
				portENTER_CRITICAL(&obd_stat_lock);
				obd_timer_period = 0;
				portEXIT_CRITICAL(&obd_stat_lock);

				ESP_ERROR_CHECK(gptimer_stop(timer));
				ESP_ERROR_CHECK(
				    gptimer_set_alarm_action(timer, NULL));

				timer_running = false;
			}

			(void)ulTaskNotifyTake(pdTRUE, 0);

			if (can_state != OBD_AUTOSCAN_CAN_NORMAL) {
				err = obd_set_comm_mode(
				    OBD_COMM_MODE_CAN_SID_500);

				if (err == 0) {
					can_state = OBD_AUTOSCAN_CAN_NORMAL;
				} else {
					can_state = OBD_AUTOSCAN_CAN_RESTORE;
					ESP_LOGW("obd",
					    "Cannot restore CAN on stop: %d",
					    err);
				}
			}

			/*
			 * Discard unsent interactive samples.
			 * Autonomous samples must be preserved
			 * until port_task() has logged them.
			 */
			if (cm_get_mode() == CM_MODE_ASSISTED) {
				(void)xQueueReset(obd_autoscan_sample_queue);
			}

			/* Hand back CAN after the reconfiguration attempt. */
			ecu_online = FALSE;
			can_active = FALSE;
			obd_autoscan_state = OBD_AUTOSCAN_IDLE;

			continue;
		}

		/*
		 * Start the timer with the sampling interval
		 * corresponding to the requested operating mode.
		 */
		if (!timer_running) {
			uint32_t period_us;
			gptimer_alarm_config_t alarm = { 0 };

			period_us = (state == OBD_AUTOSCAN_AUTONOMOUS) ?
			    auto_period_us : obd_sr;

			/*
			 * Reset callback sequence numbers.
			 * The timer is stopped at this point.
			 */
			timer_seq = 0;
			last_start = 0;

			portENTER_CRITICAL(&obd_stat_lock);

			obd_timer_seq = 0;
			obd_timer_period = period_us;

			if (state == OBD_AUTOSCAN_AUTONOMOUS) {
				(void)memset(&obd_stat, 0,
				    sizeof (obd_stat));

				obd_stat.period_us = period_us;
			}

			portEXIT_CRITICAL(&obd_stat_lock);

			/*
			 * Start counting from zero. The interrupt
			 * handler schedules subsequent alarms.
			 */
			alarm.alarm_count = period_us;

			ESP_ERROR_CHECK(gptimer_set_raw_count(timer, 0));

			ESP_ERROR_CHECK(gptimer_set_alarm_action(timer,
			    &alarm));

			ESP_ERROR_CHECK(gptimer_start(timer));

			timer_running = true;

			/* Wait for the first sampling interval. */
			continue;
		}

		/*
		 * Match this notification with the corresponding
		 * timer expiration.
		 */
		timer_seq++;

		/*
		 * Acquire PIDs only in the corresponding
		 * CarMon operating mode.
		 */
		if (mon_is_diag_mode()) {
			last_start = 0;

			continue;
		}

		if (state == OBD_AUTOSCAN_AUTONOMOUS &&
		    cm_get_mode() != CM_MODE_AUTONOMOUS) {
			continue;
		}

		if (state == OBD_AUTOSCAN_INTERACTIVE &&
		    cm_get_mode() != CM_MODE_ASSISTED) {
			continue;
		}

		/*
		 * Measure hardware timer interrupt latency and
		 * the delay between callback and task execution.
		 */
		if (state == OBD_AUTOSCAN_AUTONOMOUS &&
		    can_state == OBD_AUTOSCAN_CAN_NORMAL) {
			int64_t callback;
			uint32_t index;

			index = (timer_seq - 1) % OBD_AUTOSCAN_TS_SIZE;

			portENTER_CRITICAL(&obd_stat_lock);

			if (obd_timer_seq - timer_seq <
			    OBD_AUTOSCAN_TS_SIZE) {
				callback = obd_timer_ts[index];

				obd_stat_add(&obd_stat.timer,
				    obd_timer_latency[index]);

				if (wake >= callback) {
					obd_stat_add(&obd_stat.task,
					    wake - callback);
				}
			} else {
				/* Timestamp overwritten by a newer one. */
				obd_stat.ts_lost++;
			}

			if (pending > 0 &&
			    pending - 1 > obd_stat.max_pending) {
				obd_stat.max_pending = pending - 1;
			}

			portEXIT_CRITICAL(&obd_stat_lock);
		}

		/* Reapply while waiting if an older queued EGT changed LED. */
		if (state == OBD_AUTOSCAN_AUTONOMOUS &&
		    can_state != OBD_AUTOSCAN_CAN_NORMAL) {
			hb_mode(HB_MODE_FIFTY_FIFTY, 500, 0,
			    HB_COLOR_GREEN);
		}

		/*
		 * The LCD terminal is powered while CAN traffic
		 * is present, even if ECU is not responding yet.
		 */
		if (can_active && esp_timer_expired(can_idle_timer)) {
			can_active = FALSE;
		}

		/*
		 * State machine handling lost CAN communication with ECU.
		 * Communication with ECU is lost when the ignition
		 * is switched off. In such case, we are still powered on
		 * from OBD connector, but CAN bus is inactive.
		 */
		switch (can_state) {
		/*
		 * Waiting for CAN bus active.
		 * Poll for a wake frame without blocking.
		 */
		case OBD_AUTOSCAN_CAN_LISTEN: {
			can_frame_t frame;

			err = can_twai_receive(&frame, 0);

			/* CAN bus off, wait for next cycle. */
			if (err == EAGAIN) {
				continue;
			}

			if (err == 0 &&
			    (frame.msgEID.IDE || frame.msgEID.RTR ||
			    (frame.msgSID.SID & OBD_AUTOSCAN_WAKE_MASK) !=
			    OBD_AUTOSCAN_WAKE_SID)) {
				continue;
			}

			/* Wake frame indicates CAN activity. */
			if (err == 0) {
				esp_timer_set(&can_idle_timer,
				    OBD_CAN_IDLE_TIMEOUT);
				can_active = TRUE;
			}

			/* CAN bus active, restore communication with ECU */
			can_state = OBD_AUTOSCAN_CAN_RESTORE;

			break;
		}

		/* CAN  ready, cnfigure it for communication with ECU */
		case OBD_AUTOSCAN_CAN_RESTORE:
			err = obd_set_comm_mode(OBD_COMM_MODE_CAN_SID_500);
			if (err == 0) {
				can_state = OBD_AUTOSCAN_CAN_NORMAL;
				ESP_LOGI("obd", "CAN is back");
			}
			break;

		/* CAN is active, read PIDs from ECU */
		case OBD_AUTOSCAN_CAN_NORMAL:
			pid = obd_autoscan_get_curr_pid();

			/* Measure the complete PID transaction. */
			start = esp_timer_get_time();

			err = obd_autoscan_read_pid(pid, sample.data,
			    sizeof (sample.data), &sample.len, &tx_done);

			end = esp_timer_get_time();

			/*
			 * Save the acquisition result before CAN
			 * reconfiguration can overwrite the error code.
			 */
			sample.err = err;
			sample.time_valid = FALSE;

			if (err == 0) {
				/* ECU response indicates CAN activity. */
				esp_timer_set(&can_idle_timer,
				    OBD_CAN_IDLE_TIMEOUT);
				can_active = TRUE;

				/* Timestamp the complete ECU response. */
				sample.time_valid = pcore_time_valid() &&
				    get_curr_hrtime(&sample.received_at) == 0;

				/*
				 * If ECU is back after outage, turn the LED
				 * indicator off. Leave subsequent LED updates
				 * to the EGT alarm.
				 */
				if (!ecu_online) {
					ecu_online = TRUE;

					if (state == OBD_AUTOSCAN_AUTONOMOUS) {
						hb_mode(HB_MODE_OFF, 0, 0,
						    HB_COLOR_NONE);
					}
				}
			} else {
				/* No valid PID data available. */
				sample.len = 0;
			}

			/*
			 * Update autonomous acquisition statistics.
			 * Keep failed transactions out of the normal
			 * TX, RX and total time measurements.
			 */
			if (state == OBD_AUTOSCAN_AUTONOMOUS) {
				portENTER_CRITICAL(&obd_stat_lock);

				if (last_start != 0) {
					obd_stat_add_period(
					    start - last_start);
				}

				if (end - start > auto_period_us) {
					obd_stat.overruns++;
				}

				if (err == 0) {
					obd_stat_add(&obd_stat.tx,
					    tx_done - start);

					obd_stat_add(&obd_stat.rx,
					    end - tx_done);

					obd_stat_add(&obd_stat.total,
					    end - start);
				} else {
					obd_stat.errors++;
				}

				portEXIT_CRITICAL(&obd_stat_lock);

				last_start = (err == 0) ? start : 0;
			}

			/*
			 * Autonomous acquisition logs successful
			 * responses only. Interactive acquisition
			 * also reports errors to the master.
			 */
			if (err == 0 || state == OBD_AUTOSCAN_INTERACTIVE) {
				if (xQueueSend(obd_autoscan_sample_queue,
				    &sample, 0) != pdPASS) {
					if (state == OBD_AUTOSCAN_AUTONOMOUS) {
						portENTER_CRITICAL(
						    &obd_stat_lock);
						obd_stat.dropped++;
						portEXIT_CRITICAL(
						    &obd_stat_lock);
					}

					ESP_LOGD("obd", "Autoscan queue full, "
					    "dropped PID %02X", (unsigned int)pid);
				}
			}

			/* If ECU did not respond, assume CAN is down */
			if (err == ETIMEDOUT || err == EIO || err == ENODEV ||
			    err == EBUSY) {
				/* Indicate waiting for ECU as after startup. */
				ecu_online = FALSE;

				if (state == OBD_AUTOSCAN_AUTONOMOUS) {
					hb_mode(HB_MODE_FIFTY_FIFTY, 500, 0,
					    HB_COLOR_GREEN);
				}

				ESP_LOGD("obd", "Autoscan PID %02X failed: %d",
				    (unsigned int)pid, err);

				/*
				 * Keep the current PID. If listen-only setup
				 * fails, restore normal CAN before retrying.
				 */
				can_state = OBD_AUTOSCAN_CAN_RESTORE;
				err = can_configure(MODE_LISTEN_ONLY,
				    SPEED_500k, 0x01, OBD_AUTOSCAN_WAKE_SID,
				    OBD_AUTOSCAN_WAKE_MASK);

				if (err == 0) {
					can_state = OBD_AUTOSCAN_CAN_LISTEN;
					ESP_LOGI("obd", "CAN is down, "
					    "switched to listen-only mode");
				} else {
					ESP_LOGI("obd", "CAN is down, failed "
					    "to switch to listen-only mode");
				}

				break;
			}

			/* Move to the next PID */
			obd_autoscan_move_to_next_pid();

			/*
			 * ECU responded, but either PID is unknown or response
			 * malformed. In such case, do not save the PID.
			 */
			if (err != 0) {
				ESP_LOGD("obd", "Autoscan PID %02X failed: %d",
				    (unsigned int)pid, err);

				break;
			}


			break;
		} /* switch*/
	} /* for (;;) */
}

/*
 * Sends data packet to master.
 */
static int
obd_send_data_response_to_master(char *hdr, int ln)
{
	int err;

	err = mcom_prepare_generic_response(&obd_resp_data, hdr,
	    obd_resp_data_buf, MCOM_DATA_TYPE_BYTE, ln, MCOM_DONT_FRAGMENT);

	if (err == 0) {
		err = mcom_queue_response(&obd_resp_data);
	}

	return err;
}

/*
 * Forward one interactive autoscan result to master.
 *
 * Keep the sample in the queue until its response has
 * been successfully queued for transmission.
 *
 * Called from port_task() without blocking.
 */
void
obd_autoscan_send_sample(void)
{
	static char hdr[6];
	obd_autoscan_sample_t sample;
	int err;

	/* Wait until the previous response has been sent. */
	if (mcom_response_inuse(&obd_resp_data))
		return;

	/* Inspect the next sample without removing it. */
	if (xQueuePeek(obd_autoscan_sample_queue, &sample, 0) != pdPASS)
		return;

	if (sample.err != 0) {
		/*
		 * Preserve the original OBD error reporting.
		 * Map transport and protocol failures to EIO.
		 */
		err = sample.err == EBUSY ? EBUSY : EIO;

		obd_resp_data_buf[0] = mcom_err_translate(err);

		err = obd_send_data_response_to_master(MCOM_RESP_NAK, 1);
	} else {
		/*
		 * Prepare response header containing the packet
		 * sequence number and PID.
		 */
		hdr[0] = OBD_CMD_GETCURPIDS;
		uint2hex(pkt_num, hdr + 1, 1);
		uint2hex(sample.data[1], hdr + 3, 1);
		hdr[5] = '\0';

		/* Skip the positive-response service byte and PID. */
		(void) memcpy(obd_resp_data_buf, sample.data + 2,
		    sample.len - 2);

		err = obd_send_data_response_to_master(hdr, sample.len - 2);
	}

	/* Retry on the next service call if the queue is busy. */
	if (err != 0)
		return;

	/* Increment the sequence number for successful PID responses. */
	if (sample.err == 0 && ++pkt_num > 255)
		pkt_num = 1;

	/* The response is queued. Consume the sample. */
	(void) obd_autoscan_get_sample(&sample);
}

/*
 * Sends ACK to master.
 */
static int
obd_send_ack_response_to_master(void)
{
	int err;

	err = mcom_prepare_ack_response(&obd_resp_ack_nak);

	if (err == 0) {
		err = mcom_queue_response(&obd_resp_ack_nak);
	}

	return (err);
}

/*
 * Sends NAK to master.
 */
static int
obd_send_nak_response_to_master(unsigned char e)
{
	int err;

	err = mcom_prepare_nak_response(&obd_resp_ack_nak, e);

	if (err == 0) {
		mcom_queue_response(&obd_resp_ack_nak);
	}

	return err;
}

/*
 * Tries to obtain value of given PID from CAN.
 *
 * Returns:
 *        0 - PID value successfully obtained
 *  ENOTSUP - CAN does not support given PID
 */
static int
obd_get_pid_from_can(int pid, unsigned char **value, int *ln)
{
	int i;
	int mapln = sizeof (obd_can_map_verso) / sizeof (struct obd_can_map);
	const struct obd_can_map *map = obd_can_map_verso;

	/* Not operating neither in mixed mode nor in debug mode, return. */
	if ((obd_comm_mode != OBD_COMM_MODE_KWP2K_MIXED) &&
	    (obd_comm_mode != OBD_COMM_MODE_KWP2K_DEBUG)) {
		return ENOTSUP;
	}

	/* Search for given PID in the map. */
	for (i = 0; (map[i].pid != pid) && (i < mapln); i++)
		;

	/* PID not supported. */
	if (i >= mapln) {
		return ENOTSUP;
	}

	/*
	 * PID found. If it contains valid data,
	 * return pointers to data and size.
	 */
	if (!obd_can_pid_values[i].valid) {
		return ENOTSUP;
	}

	*value = obd_can_pid_values[i].data;
	*ln = map[i].ln;

	return 0;
}

/*
 * Gets PID value.
 *
 * Returns:
 *        0 - PID value obtained
 *   EAGAIN - operation in progress
 *   EBUSY  - KWP2000 module busy - could not send the request
 *   EIO    - ECU did not respond or invalid response received
 */
static int
obd_ecu_get_pid(int mode, int pid, unsigned char **d, int *ln)
{
	static BOOL in_progress = FALSE;

	int ret;
	int lln;

	/* Operation in progress, wait for data or error. */
	if (in_progress) {
		unsigned char *obd_data;
		int obd_ln;

		ret = obd_recv(&obd_data, &obd_ln);

		/* Operation in progress, try again later. */
		if (ret == EAGAIN) {
			return EAGAIN;
		}

		/* Operation finished. */
		in_progress = FALSE;

		/* Error occurred, abort further processing. */
		if (ret != 0) {
			return ret;
		}

		/*
		 * If PID number does not match, then discard
		 * just received packet and continue with receiving
		 * another one.
		 */
		if (obd_data[OBD_IS_FREEZE_FRAME ? 2 : 1] != pid) {
			in_progress = TRUE;

			return	EAGAIN;
		}

		/*
		 * Pass resulting data to the caller.
		 * Drop the header which is in form of
		 * [OBD_MODE_GET_CUR_PID | 0x40, pid] or
		 * [OBD_MODE_GET_FF_PID | 0x40, ff_num, pid].
		 */
		lln = OBD_IS_FREEZE_FRAME ? 3 : 2;
		*d = obd_data + lln;
		*ln = obd_ln - lln;

		/*
		 * Let current PID value to be processed by 'carmon' service.
		 * Pass PID number as well.
		 */
		if (!OBD_IS_FREEZE_FRAME) {
			cm_obd_pid_callback(obd_data + 1, obd_ln - 1, NULL,
			    pcore_time_valid());
		}

		return 0;
	}

	/*
	 * If we are operating in KWP2000/CAN mixed mode and value of given
	 * PID is provided via CAN, do not ask ECU for the value.
	 * Instead use the one obtained via monitoring CAN bus.
	 * We do not check for OBD mode, since manufacturer specific
	 * PIDs are always provided on request.
	 * Also skip if "freeze frame" data are requested.
	 */
	if (!OBD_IS_FREEZE_FRAME && (obd_get_pid_from_can(pid, d, ln) == 0)) {
		return 0;
	}

	/* Start new request */
	if (OBD_IS_FREEZE_FRAME) {
		obd_packet_ecu[0] = OBD_MODE_GET_FF;
		obd_packet_ecu[1] = pid;
		obd_packet_ecu[2] = obd_freeze_frame_num;
		lln = 3;
	} else {
		obd_packet_ecu[0] = mode;
		obd_packet_ecu[1] = pid;
		lln = 2;
	}

	ret = obd_send(obd_packet_ecu, lln);

	/* Packet sent out successfully, wait for ECU response */
	if (ret == 0) {
		in_progress = TRUE;

		ret = EAGAIN;
	}

	return ret;
}

/*
 * Gets permanent/confirmed DTC.
 *
 * Returns:
 *        0 - DTC obtained
 *   EAGAIN - operation in progress
 *   EBUSY  - KWP2000 module busy - could not send the request
 *   EIO    - ECU did not respond or invalid response received
 *   EINVAL - DTC with specified number does not exist
 */
static int
obd_ecu_get_dtc(int dn, unsigned char **d, int *ln)
{
	static BOOL in_progress = FALSE;
	static int pktn;

	int i;
	int ret;

	/* Operation in progress, wait for data or error. */
	if (in_progress) {
		unsigned char *obd_data;
		int obd_ln;

		ret = obd_recv(&obd_data, &obd_ln);

		/*
		 * Timeout expired, no more DTC packets are to be received.
		 * Ignore timeout generated by obd_timer for the first response,
		 * since lower layer may need to establish communication
		 * with ECU which takes significantly longer.
		 */
		if (ret == EIO || (pktn > 0 && esp_timer_expired(obd_timer))) {
			/* Operation finished. */
			in_progress = FALSE;

			/*
			 * Return DTC from cache or EINVAL if DTC not found
			 * in cache.
			 */
			if (!OBD_DTC_IN_CACHE(dn)) {
				return EINVAL;
			}

			*d = &obd_dtc_cache.dtcs[OBD_DTC_CACHE_INDEX(dn)];
			*ln = OBD_BYTES_PER_DTC;

			return 0;
		}

		/* Operation in progress, try again later. */
		if (ret == EAGAIN) {
			return EAGAIN;
		}

		/* Packet received, process it. */
		/*
		 * If this is a packet we are waiting for, populate DTC cache
		 * with data payload. One packet can carry up to three DTCs.
		 */
		if (OBD_DTC_PKT_NUM(dn) == pktn) {
			/* Number of DTCs in this packet. */
			int dtcs = (obd_ln - 1) / OBD_BYTES_PER_DTC;

			/* Populate the cache. */
			obd_dtc_cache.pkt_num = pktn;
			for (i = 0; i < dtcs * OBD_BYTES_PER_DTC; i++) {
				obd_dtc_cache.dtcs[i] = obd_data[1 + i];
			}
		}

		/* Wait for another DTC packet. */
		pktn++;

		/* Re-initialize timer measuring receive timeout. */
		esp_timer_set(&obd_timer, OBD_DTC_PKT_TOUT);

		return EAGAIN;
	}

	/*
	 * We get here if new request is to be initiated.
	 * Before that, try to satisfy the request from DTC cache.
	 *
	 * Always go over the wire for the first DTC in the packet.
	 * That guarantees cache does not get stale (assuming DTCs
	 * are read sequentially).
	 */
	if ((OBD_DTC_CACHE_INDEX(dn) != 0) && OBD_DTC_IN_CACHE(dn)) {
		*d = &obd_dtc_cache.dtcs[OBD_DTC_CACHE_INDEX(dn)];
		*ln = OBD_BYTES_PER_DTC;

		return 0;
	}

	/*
	 * DTC not found in cache.
	 * Wipe out DTC cache and go over the wire to ECU for list of DTCs.
	 */
	for (i = 0; i < OBD_DTCS_PER_PKT; i++) {
		obd_dtc_cache.dtcs[i] = 0;
	}

	pktn = 0;

	/* Start new request */
	obd_packet_ecu[0] = OBD_MODE_GET_DTC;
	ret = obd_send(obd_packet_ecu, 1);

	/* Packet sent out successfully, wait for ECU response */
	if (ret == 0) {
		in_progress = TRUE;

		/* Initialize timer measuring receive timeout. */
		esp_timer_set(&obd_timer, OBD_DTC_PKT_TOUT);

		ret = EAGAIN;
	}

	return ret;
}

/*
 * Reset/clear DTCs, freeze frames, ...
 *
 * Returns:
 *        0 - DTCs successfully cleared
 *   EAGAIN - operation in progress
 *   EBUSY  - KWP2000 module busy - could not send the request
 *   EIO    - ECU did not respond or invalid response received
 *   EINVAL - ECU indicated that conditions to clear DTCs are not met
 */
static int
obd_ecu_reset_dtc(void)
{
	static BOOL in_progress = FALSE;

	int ret;

	/* Operation in progress, wait for data or error. */
	if (in_progress) {
		unsigned char *obd_data;
		int obd_ln;

		ret = obd_recv(&obd_data, &obd_ln);

		/* Operation in progress, try again later. */
		if (ret == EAGAIN) {
			return EAGAIN;
		}

		/* We are done with waiting for response. */
		in_progress = FALSE;

		/* Operation failed, abort. */
		if (ret != 0) {
			return ret;
		}

		/* Packet received, process it. */
		if (obd_ln == 1 && obd_data[0] == (OBD_MODE_RESET_DTC | 0x40)) {
			/* Valid response received. */
			return 0;
		} else {
			/* Invalid response received. */
			return EINVAL;
		}
	}

	/* Send request to ECU. */
	obd_packet_ecu[0] = OBD_MODE_RESET_DTC;
	ret = obd_send(obd_packet_ecu, 1);

	/* Packet sent out successfully, wait for ECU response */
	if (ret == 0) {
		in_progress = TRUE;

		ret = EAGAIN;
	}

	return ret;
}

/*
 * Returns currently scanned PID number in autoscan mode.
 */
static int
obd_autoscan_get_curr_pid(void)
{
	return obd_pid_groups.list[obd_pid_groups.curr];
}

/*
 * Moves to the next PID in autoscan mode.
 */
static void
obd_autoscan_move_to_next_pid(void)
{
	int	i;

	/*
	 * Move to the next PID. As part of that process,
	 * re-calculate absolute position of current PID within PID list.
	 */
	obd_pid_groups.curr = 0;
	for (i = 0; i < OBD_PID_GROUP_NUM; i++) {
		obd_pid_groups.group[i].curr++;

		/* There is a PID to be processed in current group. */
		if (obd_pid_groups.group[i].curr <
		    obd_pid_groups.group[i].num) {
			obd_pid_groups.curr += obd_pid_groups.group[i].curr;

			break;
		}

		/*
		 * All PIDs from current group processed, reset
		 * 'current PID' pointer and jump to the next group.
		 */
		obd_pid_groups.group[i].curr = -1;
		obd_pid_groups.curr += obd_pid_groups.group[i].num;
	}

	/*
	 * If all PIDs in all groups processed, start from scratch next time.
	 * To determine that, check if 'current PID' points to the last
	 * PID in the list.
	 */
	if (obd_pid_groups.curr < obd_pid_groups.num - 1) {
		return;
	}

	/* All PIDs processed, start from scratch next time. */
	for (i = 0; i < OBD_PID_GROUP_NUM; i++) {
		obd_pid_groups.group[i].curr = -1;
	}

	return;
}

/*
 * Handles OBD communication with ECU.
 */
static int
obd_comm_ecu_svc(void)
{
	static int ret;
	static int ln;
	static unsigned char *d;
	static char hdr[8];

	int i, curr_pid, curr_mode;

	switch (obd_ecu_st) {
	/* machine idle */
	case OBD_ECU_ST_IDLE:
		break;

	/* ask ECU for either current or "freeze frame" PID value */
	case OBD_ECU_ST_GETPID:
		curr_pid = obd_pid;
		curr_mode = OBD_GET_MODE_FROM_PID(curr_pid);

		/* Wait until PID value is received or error occurs. */
		ret = obd_ecu_get_pid(curr_mode, curr_pid, &d, &ln);

		/* Operation in progress, try again later. */
		if (ret == EAGAIN) {
			break;
		}

		/* Operation finished, send result to master. */
		obd_ecu_st = OBD_ECU_ST_SENDPID;

		break;

	/* Get permanent/confirmed DTC. */
	case OBD_ECU_ST_GETPERMDTC:
		/* Wait until DTC is received or error occurs. */
		ret = obd_ecu_get_dtc(obd_dtc_num, &d, &ln);

		/* Operation still in progress, try again later. */
		if (ret == EAGAIN) {
			break;
		}

		/* Operation finished, send result to master. */
		obd_ecu_st = OBD_ECU_ST_SENDDTC;

		break;

	/* Reset/clear DTCs, freeze frames, ... */
	case OBD_ECU_ST_RESETDTC:
		/* Wait until DTCs are clear. */
		ret = obd_ecu_reset_dtc();

		/* Operation still in progress, try again later. */
		if (ret == EAGAIN) {
			break;
		}

		/* Operation finished, send result to master. */
		obd_ecu_st = OBD_ECU_ST_SENDRESETDTCRES;

		break;

	/* Send PID value to master. */
	case OBD_ECU_ST_SENDPID:
		/* Wait until previous data response is sent to master. */
		if (mcom_response_inuse(&obd_resp_data)) {
			break;
		}

		/* PID value obtained, pass it to the master. */
		if (ret == 0) {
			/* Copy PID value to response data buffer. */
			for (i = 0; i < ln; i++) {
				obd_resp_data_buf[i] = d[i];
			}

			/* Prepare data header. */
			curr_pid = obd_pid;

			if (OBD_IS_FREEZE_FRAME) {
				hdr[0] = OBD_CMD_GETFFPID;
				uint2hex(0, hdr + 1, 1);
				uint2hex(obd_freeze_frame_num, hdr + 3, 1);
				uint2hex(curr_pid, hdr + 5, 1);
				hdr[7] = '\0';
			} else {
				hdr[0] = OBD_CMD_GETCURPID;
				uint2hex(0, hdr + 1, 1);
				uint2hex(curr_pid, hdr + 3, 1);
				hdr[5] = '\0';
			}

			obd_send_data_response_to_master(hdr, ln);
		} else {
			/* Send NAK to master. */
			obd_resp_data_buf[0] = mcom_err_translate(ret) & 0xff;

			/*
			 * Using obd_resp_data to send NAK to master,
			 * since we are sure it is available.
			 */
			obd_send_data_response_to_master(MCOM_RESP_NAK, 1);
		}

		obd_ecu_st = OBD_ECU_ST_IDLE;

		break;

	/* Send DTC to master. */
	case OBD_ECU_ST_SENDDTC:
		/* Wait until previous data response is sent to master. */
		if (mcom_response_inuse(&obd_resp_data)) {
			break;
		}

		/* DTC obtained, pass it to the master. */
		if (ret == 0) {
			/* Copy DTC to response data buffer. */
			for (i = 0; i < ln; i++) {
				obd_resp_data_buf[i] = d[i];
			}

			hdr[0] = OBD_CMD_GETPERMDTC;
			uint2hex(0, hdr + 1, 1);
			hdr[3] = '\0';

			obd_send_data_response_to_master(hdr, ln);
		} else {
		/* Send NAK to master. */
			obd_resp_data_buf[0] = mcom_err_translate(ret) & 0xff;

			/*
			 * Using obd_resp_data to send NAK to master, since
			 * we are sure it is available. Thus, no need to
			 * check if the operation succeeded.
			 */
			obd_send_data_response_to_master(MCOM_RESP_NAK, 1);
		}

		obd_ecu_st = OBD_ECU_ST_IDLE;

		break;

	/* Send result of DTC reset operation to master. */
	case OBD_ECU_ST_SENDRESETDTCRES:
		/* Wait until previous data response is sent to master. */
		if (mcom_response_inuse(&obd_resp_data)) {
			break;
		}

		/* DTC reset operation succeeded, send ACK to master. */
		if (ret == 0) {
			obd_send_ack_response_to_master();
		} else {
		/* Send NAK to master. */
			obd_resp_data_buf[0] = mcom_err_translate(ret) & 0xff;

			/*
			 * Using obd_resp_data to send NAK to master, since
			 * we are sure it is available. Thus, no need to
			 * check if the operation succeeded.
			 */
			obd_send_data_response_to_master(MCOM_RESP_NAK, 1);
		}

		obd_ecu_st = OBD_ECU_ST_IDLE;

		break;
	} /* switch */

	return 0;
}

/*
 * Takes care of sending response to master. Two responses might be scheduled
 * for transmission - ack/nak one and data one.
 * ack/nak response takes precedence over data response, since it is short,
 * thus it will occupy transmitter for shorter time.
 */
static int
obd_comm_master_svc(void)
{
	/* Wait for various conditions before sending ACK/NAK to master */
	switch (obd_comm_st) {
		case OBD_COMM_ST_IDLE:
			break;

		/* Wait until KWP 2000 module is done with configuration. */
		case OBD_COMM_ST_WAIT4KWP2KCONFDONE:
			/*
			 * For now configuration of KWP 2000 module
			 * is immediate, so no need to wait. Though
			 * it may change in future.
			 */
			obd_send_ack_response_to_master();

			obd_comm_st = OBD_COMM_ST_IDLE;
			break;
	} /* switch */

	return 0;
}

/*
 * Main service routine - called periodically from port_task().
 */
int
obd_svc(void)
{
	/* Handle OBD communication with ECU */
	obd_comm_ecu_svc();

	/* Send response to master */
	obd_comm_master_svc();

	return 0;
}

/*
 * Configure the OBD communication mode.
 * CAN configuration completes before returning.
 *
 * Returns:
 *   0       Communication mode selected successfully.
 *   EINVAL  Invalid packet length or unsupported communication mode.
 *   EIO     CAN configuration failed.
 */
static int
obd_set_comm_mode(OBD_COMM_MODE mode)
{
	int err = 0;
	CAN_COMM_SPEED can_speed;
	int filter_mode;
	UINT32 filter, mask;
#ifdef KWP2K_MODULE
	int kwp_mode = KWP2K_MODE_DEBUG;
#endif

	if ((mode < 0) || (mode >= OBD_COMM_MODE_NUMBER_OF_MODES)) {
		return EINVAL;
	}

	switch (mode) {
	/* Auto mode - TODO */
	case OBD_COMM_MODE_AUTO:
		/* obd_[send|recv] must be initialized to something. */
		obd_send = can_obd_send;
		obd_recv = can_obd_recv;

		break;

#ifdef KWP2K_MODULE
	/* KWP2000 normal or mixed with CAN */
	case OBD_COMM_MODE_KWP2K_NORM:
	case OBD_COMM_MODE_KWP2K_MIXED:
		kwp_mode = KWP2K_MODE_ENHANCED;

	/* KWP 2000 debug */
	case OBD_COMM_MODE_KWP2K_DEBUG:
		/*
		 * Initialize pointers to functions for sending and receiving
		 * OBD packets.
		 */
		obd_send = kwp2k_ul_send;
		obd_recv = kwp2k_obd_recv;

		err = kwp2k_set_mode(kwp_mode);

		/* Failed to configure KWP2000 mode, do not proceed. */
		if (err != 0) {
			break;
		}

		/*
		 * Not operating in KWP2000/CAN mixed mode, so just wait
		 * until KWP2000 configuration is finished.
		 */
		if (mode != OBD_COMM_MODE_KWP2K_MIXED) {
			obd_comm_st = OBD_COMM_ST_WAIT4KWP2KCONFDONE;

			break;
		}

		/*
		 * Operating in mixed mode, configure CAN as well.
		 * Accept frames with SID addresses 0x2C0 - 0x2CF.
		 */
		err = can_configure(MODE_LISTEN_ONLY, SPEED_500k, 0x01,
		    0x2c0, 0x7f0);

		break;
#else
	/* KWP2000 support not compiled in */
	case OBD_COMM_MODE_KWP2K_NORM:
	case OBD_COMM_MODE_KWP2K_MIXED:
	case OBD_COMM_MODE_KWP2K_DEBUG:
		err = EINVAL;
		break;
#endif /* KWP2K_MODULE */

	/* Controller Area Network (CAN) */
	case OBD_COMM_MODE_CAN_SID_250:
	case OBD_COMM_MODE_CAN_EID_250:
	case OBD_COMM_MODE_CAN_SID_500:
	case OBD_COMM_MODE_CAN_EID_500:
		/*
		 * Initialize pointers to functions for sending and receiving
		 * OBD packets.
		 */
		obd_send = can_obd_send;
		obd_recv = can_obd_recv;

		/* Configure speed. */
		if ((mode == OBD_COMM_MODE_CAN_SID_250) ||
		    (mode == OBD_COMM_MODE_CAN_EID_250)) {
			can_speed = SPEED_250k;
		} else {
			can_speed = SPEED_500k;
		}

		/*
		 * Configure acceptance filter to accept diagnostic messages.
		 *
		 * In case of SID tester sends frames with diagnostic
		 * functional address 0x7DF. Besides that ECUs also accept
		 * 0x7E0 - 0x7E7 range of physical addresses and respond
		 * with physical addresses in range of 0x7E8 - 0x7EF.
		 *
		 * For EID, following CAN IDs are specified by standard:
		 *   0x18DB33F1 - CAN identifier for functionally address
		 *                request messages sent by the external
		 *                test equipment.
		 *   0x18DAxxF1 - Physical request CAN identifier
		 *                from the external test equipment to ECU #xx.
		 *   0x18DAF1xx - Physical response CAN identifier from ECU #xx
		 *                to the external test equipment.
		 */
		if ((mode == OBD_COMM_MODE_CAN_SID_250) ||
		    (mode == OBD_COMM_MODE_CAN_SID_500)) {
			filter_mode = 0x01;
			filter = 0x7df;
			mask = 0x7c0;
		} else {
			filter_mode = 0x03;
			filter = 0x18daf100;
			mask = 0x1ff80000;
		}

		/*
		 * Configure CAN module:
		 *  - "Normal Operation" mode
		 *  - set communication speed
		 *  - configure acceptance filter
		 */
		err = can_configure(MODE_NORMAL, can_speed, filter_mode,
		    filter, mask);

		break;

	/* Just to satisfy the compiler. */
	case OBD_COMM_MODE_NUMBER_OF_MODES:
		break;
	} /* switch */

	if (err == 0) {
		obd_comm_mode = mode;
	}

	return err;
}

/*
 * Configure the OBD communication mode.
 * CAN configuration completes before returning.
 *
 * Returns:
 *   0       Communication mode selected successfully.
 *   EINVAL  Invalid packet length or unsupported communication mode.
 *   EIO     CAN configuration failed.
 */
static int
obd_conf(char *data, int ln)
{
	int mode, err;

	if (ln != 2)
		return EINVAL;

	mode = hex2ulong(data, 2);

	err = obd_set_comm_mode(mode);

	return err;
}

/* global functions */

/*
 * Return TRUE if ECU responds to PID requests.
 */
BOOL
obd_ecu_online(void)
{
	return (ecu_online);
}

/*
 * Return TRUE if CAN traffic has recently been detected.
 * ECU does not have to respond to OBD requests.
 */
BOOL
obd_can_active(void)
{
	return (can_active);
}

/*
 * Restore CAN configuration before returning to autonomous mode.
 * A preceding CAN or OBD command may have changed the communication
 * mode, bit rate or acceptance filter.
 *
 * Returns:
 *   0       CAN successfully configured.
 *   EBUSY   OBD communication is still in progress.
 *   EINVAL  Invalid CAN configuration.
 *   EIO     CAN configuration failed.
 */
int
obd_autoscan_prepare(void)
{
	if (!obd_is_idle() ||
	    obd_autoscan_state != OBD_AUTOSCAN_IDLE) {
		return (EBUSY);
	}

	return (obd_set_comm_mode(OBD_COMM_MODE_CAN_SID_500));
}

/*
 * Start autonomous PID acquisition.
 * Wake the task to start its periodic timer.
 */
void
obd_autoscan_start(void)
{
	if (obd_autoscan_state != OBD_AUTOSCAN_IDLE)
		return;

	obd_autoscan_state = OBD_AUTOSCAN_AUTONOMOUS;

	xTaskNotifyGive(obd_autoscan_handle);
}

/*
 * Stop autonomous or interactive PID acquisition.
 *
 * Wake the task immediately instead of waiting for the
 * next sampling interval. Return EAGAIN until the task
 * has completed its current exchange and released CAN.
 */
int
obd_autoscan_stop(void)
{
	obd_autoscan_state_t state = obd_autoscan_state;

	if (state == OBD_AUTOSCAN_AUTONOMOUS ||
	    state == OBD_AUTOSCAN_INTERACTIVE) {
		obd_autoscan_state = OBD_AUTOSCAN_STOPPING;

		xTaskNotifyGive(obd_autoscan_handle);
	}

	return (state == OBD_AUTOSCAN_IDLE ? 0 : EAGAIN);
}

/*
 * Return TRUE while interactive autoscan owns CAN or
 * its stop request is waiting for acknowledgement.
 *
 * Called from port_task() only.
 */
BOOL
obd_interactive_busy(void)
{
	return (cm_get_mode() == CM_MODE_ASSISTED &&
	    (obd_autoscan_state != OBD_AUTOSCAN_IDLE ||
	    obd_interactive_stop_ack));
}

/*
 * Forward interactive autoscan results to master.
 *
 * Stop acquisition when the TCP connection is lost.
 * Acknowledge an explicit stop request only after the
 * autoscan task has completed its current CAN transaction.
 *
 * Called from port_task() without blocking.
 */
void
obd_interactive_svc(BOOL connected)
{
	if (!obd_interactive_busy()) {
		return;
	}

	/* Do not leave acquisition running without a master. */
	if (!connected) {
		obd_interactive_stop_ack = FALSE;
		(void)obd_autoscan_stop();

		return;
	}

	/* Wait until the autoscan task has released CAN. */
	if (obd_interactive_stop_ack) {
		if (obd_autoscan_state != OBD_AUTOSCAN_IDLE) {
			return;
		}

		if (obd_send_ack_response_to_master() == 0) {
			obd_interactive_stop_ack = FALSE;
		}

		return;
	}

	/* Forward one pending PID response or error. */
	if (obd_autoscan_state == OBD_AUTOSCAN_INTERACTIVE) {
		obd_autoscan_send_sample();
	}
}

/*
 * Callback routine processing received CAN frames.
 */
int
obd_can_rx_cb(can_frame_t *rxm)
{
	int i, j;
	int id = CAN_GET_ID(rxm);
	int mapln = sizeof (obd_can_map_verso) / sizeof (struct obd_can_map);
	const struct obd_can_map *map = obd_can_map_verso;

	/*
	 * There is nothing to do if we are not operating
	 * in KWP2000/CAN mixed mode.
	 */
	if (obd_comm_mode != OBD_COMM_MODE_KWP2K_MIXED) {
		return 0;
	}

	/* Populate OBD PIDs from given frame. */
	for (i = 0; i < mapln; i++) {
		long value = 0;

		/* Frame not interesting, skip it. */
		if (map[i].canid != id) {
			continue;
		}

		/* Transform data from raw CAN data to OBD PID. */
		for (j = 0; j < map[i].ln; j++) {
			value *= 256L;
			value += rxm->data[map[i].offset + j];
		}

		value += map[i].add;
		value *= map[i].mul;
		value /= map[i].div;

		for (j = map[i].ln - 1; j >= 0; j--) {
			obd_can_pid_values[i].data[j] = value % 256L;
			value /= 256L;
		}

		/* From now consider the data valid. */
		obd_can_pid_values[i].valid = TRUE;
	}

	return 0;
}

/*
 * Configures sample rate for PID autoscan mode.
 *
 * If ascii is TRUE, data are expected in form of HEX ASCII string;
 * as byte array otherwise.
 *
 * Returns:
 *        0 - configuration succeeded
 *   EINVAL - input data invalid
 */
int
obd_autoscan_conf_sr(void *data, BOOL ascii)
{
	/* Get [ms] sample rate and convert it to [us]. */
	if (ascii) {
		obd_sr = hex2ulong((char *)data, 4);
	} else {
		unsigned char *ba = data;

		obd_sr = 256 * (unsigned long)ba[0] + (unsigned long)ba[1];
	}

	/* ms -> us */
	obd_sr *= 1000;

	return 0;
}

/*
 * Configures PID groups for autoscan mode.
 *
 * If ascii is TRUE, data are expected in form of HEX ASCII string;
 * as byte array otherwise.
 *
 * Returns:
 *        0 - configuration succeeded
 *   EINVAL - input data invalid
 */
int
obd_autoscan_conf_pidg(void *data, int ln, BOOL ascii)
{
	int i;
	char *ca = data;
	unsigned char *ba = data;
	int numpids = ascii ? (ln / 2) - 3 : ln - 3;

	/*
	 * Populate group information and list of scanned PIDs.
	 * As part of that process, calculate total number
	 * of scanned PIDs.
	 */
	obd_pid_groups.num = 0;
	for (i = 0; i < OBD_PID_GROUP_NUM; i++) {
		/* Get number of PIDs in a group. */
		obd_pid_groups.group[i].num = ascii ?
		    hex2ulong(&ca[2 * i], 2) : ba[i];

		obd_pid_groups.num +=
		    obd_pid_groups.group[i].num;

		/* Initialize index of current PID */
		obd_pid_groups.group[i].curr = -1;
	}

	/* Start scan from the first PID in 'fast' group. */
	obd_autoscan_move_to_next_pid();

	/*
	 * The highest priority group must be never empty.
	 * Gaps are not supported either.
	 */
	if ((obd_pid_groups.group[0].num == 0) ||
	    ((obd_pid_groups.group[1].num == 0) &&
	    (obd_pid_groups.group[2].num != 0))) {
		return EINVAL;
	}

	/* Too many PIDs, abort. */
	if (obd_pid_groups.num > OBD_PID_LIST_LN) {
		return EINVAL;
	}

	/*
	 * Total number of PIDs does not match summ
	 * of PIDs in particular groups, abort.
	 */
	if (obd_pid_groups.num != numpids) {
		return EINVAL;
	}

	if (ascii) {
		hex2ucharbuf(&ca[6], obd_pid_groups.list, ln - 6);
	} else {
		for (i = 0; i < ln - 3; i++) {
			obd_pid_groups.list[i] = ba[i + 3];
		}
	}

	return 0;
}

/*
 * Returns TRUE if OBD module is currently IDLE.
 * FALSE otherwise.
 */
BOOL
obd_is_idle(void) {
	return (obd_ecu_st == OBD_ECU_ST_IDLE);
}

/*
 * Processes query from master targeted to ECU module
 */
int
obd_process_query(char *data, int ln)
{
	int err;
	int i;
	BOOL translate_err = TRUE;
	BOOL respond_with_ack = TRUE;
	BOOL respond_now = TRUE;

	/* Verify that the command is targeted to OBD submodule */
	if (data[0] != ECU_OBD_ID) {
		obd_send_nak_response_to_master(MCOM_NAK_UNKNOWN_IDCMD);

		return 0;
	}

	/*
	 * Autonomous acquisition has exclusive access to CAN.
	 */
	if (cm_get_mode() == CM_MODE_AUTONOMOUS) {
		obd_send_nak_response_to_master(MCOM_NAK_MODULE_BUSY);

		return (0);
	}

	/*
	 * While interactive acquisition is running, accept
	 * only a request to stop it.
	 */
	if (obd_interactive_busy() &&
	    !(data[1] == OBD_CMD_GETCURPIDS && ln == 2 &&
	    obd_autoscan_state == OBD_AUTOSCAN_INTERACTIVE)) {
		obd_send_nak_response_to_master(MCOM_NAK_MODULE_BUSY);

		return (0);
	}

	/* Handle OBD commands */
	switch (data[1]) {
		/* Configure the module. */
		case OBD_CMD_CONF:
			err = obd_conf(&data[2], ln - 2);

			if (err != 0) {
				respond_with_ack = FALSE;
			} else if (obd_comm_st != OBD_COMM_ST_IDLE) {
				/*
				 * Only a configuration explicitly deferred
				 * by the lower layer needs a later response.
				 */
				respond_now = FALSE;
			}

			break;

		/* Get "freeze frame" PID value */
		case OBD_CMD_GETFFPID:
			/* Module currently busy. */
			if (!obd_is_idle()) {
				err = EBUSY;
				respond_with_ack = FALSE;

				break;
			}

			/* We will obtain just one PID value. */
			obd_freeze_frame_num = hex2ulong(&data[2], 2);
			/* PID number */
			obd_pid = hex2ulong(&data[4], 2);

			/* Let OBD service respond. */
			respond_now = FALSE;

			obd_ecu_st = OBD_ECU_ST_GETPID;

			break;

		/* Get current PID value */
		case OBD_CMD_GETCURPID:
			/* Module currently busy. */
			if (!obd_is_idle()) {
				err = EBUSY;
				respond_with_ack = FALSE;

				break;
			}

			/* We will obtain just one PID value. */
			/* Asking for current, not "freeze frame" data. */
			obd_freeze_frame_num = -1;
			/* PID number */
			obd_pid = hex2ulong(&data[4], 2);

			/* Let OBD service respond. */
			respond_now = FALSE;

			obd_ecu_st = OBD_ECU_ST_GETPID;

			break;

		/* Activate/deactivate PID auto-scan mode. */
		case OBD_CMD_GETCURPIDS:
			/* Empty PID list requests autoscan termination. */
			if (ln == 2) {
				if (obd_autoscan_state ==
				    OBD_AUTOSCAN_INTERACTIVE) {
					/*
					 * Acknowledge the request once
					 * the task has released CAN.
					 */
					obd_interactive_stop_ack = TRUE;
					(void)obd_autoscan_stop();
					respond_now = FALSE;
				} else if (!obd_is_idle()) {
					err = EBUSY;
					respond_with_ack = FALSE;
				}

				break;
			}

			/*
			 * Interactive acquisition is available only
			 * in assisted mode while OBD is idle.
			 */
			if (cm_get_mode() != CM_MODE_ASSISTED ||
			    !obd_is_idle() ||
			    obd_comm_st != OBD_COMM_ST_IDLE ||
			    obd_autoscan_state != OBD_AUTOSCAN_IDLE) {
				err = EBUSY;
				respond_with_ack = FALSE;
				break;
			}

			/*
			 * The ISO-TP acquisition backend currently
			 * supports standard CAN IDs at 500 kbit/s.
			 */
			if (obd_comm_mode != OBD_COMM_MODE_CAN_SID_500) {
				err = EINVAL;
				respond_with_ack = FALSE;
				break;
			}

			/*
			 * Require a sampling interval, three group
			 * lengths and at least one PID.
			 */
			if (ln < 14 || (ln & 1) != 0 ||
			    ln > 12 + 2 * OBD_PID_LIST_LN) {
				err = EINVAL;
				respond_with_ack = FALSE;
				break;
			}

			/* Validate hexadecimal input before conversion. */
			for (i = 2; i < ln; i++) {
				if (!isxdigit((unsigned char)data[i])) {
					break;
				}
			}

			if (i != ln) {
				err = EINVAL;
				respond_with_ack = FALSE;
				break;
			}

			/* Set PID sampling interval. */
			err = obd_autoscan_conf_sr(&data[2], TRUE);
			if (err != 0 || obd_sr == 0) {
				err = EINVAL;
				respond_with_ack = FALSE;
				break;
			}

			/* Populate PID groups. */
			err = obd_autoscan_conf_pidg(&data[6], ln - 6, TRUE);
			if (err != 0) {
				respond_with_ack = FALSE;
				break;
			}

			/*
			 * Restore CAN configuration in case it was
			 * changed by a preceding raw CAN command.
			 */
			err = obd_set_comm_mode(OBD_COMM_MODE_CAN_SID_500);
			if (err != 0) {
				respond_with_ack = FALSE;
				break;
			}

			/* Start a new interactive acquisition. */
			pkt_num = 1;
			obd_interactive_stop_ack = FALSE;
			obd_autoscan_state = OBD_AUTOSCAN_INTERACTIVE;

			xTaskNotifyGive(obd_autoscan_handle);

			break;

		/* Get permanent/confirmed DTC. */
		case OBD_CMD_GETPERMDTC:
			/* DTC number to be read. */
			obd_dtc_num = hex2ulong(&data[2], 2);

			obd_ecu_st = OBD_ECU_ST_GETPERMDTC;

			/* Let OBD service respond. */
			respond_now = FALSE;

			break;

		/* Reset/clear DTCs, freeze frames, ... */
		case OBD_CMD_RESETDTC:
			obd_ecu_st = OBD_ECU_ST_RESETDTC;

			/* Let OBD service respond. */
			respond_now = FALSE;

			break;

		/* unknown command */
		default:
			err = MCOM_NAK_UNKNOWN_IDCMD;
			translate_err = FALSE;
			respond_with_ack = FALSE;

			break;
	} /* switch */

	/* Do not respond now, OBD service will take care of that */
	if (!respond_now)
		return 0;

	/*
	 * Send response to master indicating that command was processed.
	 */
	if (respond_with_ack) {
		obd_send_ack_response_to_master();
	} else {
		/* Translate error code if appropriate. */
		if (translate_err)
			err = mcom_err_translate(err);

		obd_send_nak_response_to_master(err);
	}

	return 0;
}

/*
 * Print minimum, average and maximum time in microseconds.
 */
static void
obd_stat_print(int (*printstr)(const char *), const char *name,
    const obd_time_stat_t *stat)
{
	char s[128];

	if (stat->cnt == 0) {
		snprintf(s, sizeof (s), "%-16s no samples\r\n", name);
	} else {
		snprintf(s, sizeof (s),
		    "%-16s %8" PRIu64 " %8" PRIu64 " %8" PRIu64
		    " %10" PRIu32 "\r\n",
		    name, stat->min, stat->sum / stat->cnt,
		    stat->max, stat->cnt);
	}

	(void)printstr(s);
}

/*
 * Display the histogram of absolute sampling period
 * deviations, including cumulative percentages.
 */
static void
obd_stat_print_hist(int (*printstr)(const char *),
    const obd_autoscan_stat_t *stat)
{
	char s[128];
	char range[32];
	uint32_t total = stat->period.cnt;
	uint32_t count;
	uint32_t cumulative = 0;
	uint32_t pct;
	uint32_t cpct;
	uint32_t lower = 0;
	size_t i;

	(void)printstr("\r\nSampling period deviation histogram"
	    "\r\n");

	if (total == 0) {
		(void)printstr("No samples\r\n");
		return;
	}

	(void)printstr("-----------------------------------------"
	    "--------------\r\n");
	(void)printstr("Deviation [us]       Count"
	    "    Percent    Cumulative\r\n");
	(void)printstr("-----------------------------------------"
	    "--------------\r\n");

	for (i = 0; i < OBD_PERIOD_BINS; i++) {
		count = stat->period_hist[i];
		cumulative += count;

		/*
		 * Calculate percentages in hundredths of a percent.
		 * Use 64-bit arithmetic to avoid overflow.
		 */
		pct = ((uint64_t)count * 10000 + total / 2) /
		    total;
		cpct = ((uint64_t)cumulative * 10000 + total / 2) /
		    total;

		if (i < OBD_PERIOD_LIMITS) {
			snprintf(range, sizeof (range),
			    "%" PRIu32 "-%" PRIu32,
			    lower, obd_period_limits[i]);
			lower = obd_period_limits[i] + 1;
		} else {
			snprintf(range, sizeof (range),
			    ">%" PRIu32, lower - 1);
		}

		snprintf(s, sizeof (s),
		    "%-15s %10" PRIu32
		    " %6" PRIu32 ".%02" PRIu32 "%%"
		    " %9" PRIu32 ".%02" PRIu32 "%%\r\n",
		    range, count, pct / 100, pct % 100,
		    cpct / 100, cpct % 100);

		(void)printstr(s);
	}

	(void)printstr("-----------------------------------------"
	    "--------------\r\n");
}

/*
 * Display autonomous PID acquisition timing statistics.
 *
 * Take a consistent snapshot before printing. Never hold
 * the lock while sending data to the diagnostic terminal.
 */
void
obd_print_diag_info(int (*printstr)(const char *))
{
	obd_autoscan_stat_t stat;
	char s[128];

	portENTER_CRITICAL(&obd_stat_lock);
	stat = obd_stat;
	portEXIT_CRITICAL(&obd_stat_lock);

	(void)printstr("\r\nOBD autoscan statistics\r\n");

	snprintf(s, sizeof (s),
	    "Sampling period: %" PRIu32 " us\r\n",
	    stat.period_us);
	(void)printstr(s);

	(void)printstr("-----------------------------------------"
	    "--------------\r\n");

	(void)printstr("Time [us]             Min      Avg"
	    "      Max      Count\r\n");

	(void)printstr("-----------------------------------------"
	    "--------------\r\n");

	obd_stat_print(printstr, "Timer latency", &stat.timer);
	obd_stat_print(printstr, "Task latency", &stat.task);
	obd_stat_print(printstr, "Period", &stat.period);
	obd_stat_print(printstr, "TX time", &stat.tx);
	obd_stat_print(printstr, "RX time", &stat.rx);
	obd_stat_print(printstr, "Total time", &stat.total);

	(void)printstr("-----------------------------------------"
	    "--------------\r\n");

	snprintf(s, sizeof (s),
	    "Overruns:        %" PRIu32 "\r\n"
	    "Max pending:     %" PRIu32 "\r\n"
	    "Dropped:         %" PRIu32 "\r\n",
	    stat.overruns, stat.max_pending, stat.dropped);
	(void)printstr(s);

	snprintf(s, sizeof (s),
	    "Errors:          %" PRIu32 "\r\n"
	    "Timestamps lost: %" PRIu32 "\r\n",
	    stat.errors, stat.ts_lost);
	(void)printstr(s);

	obd_stat_print_hist(printstr, &stat);
}

/*
 * Initialization routine
 */
int
obd_init(void)
{
	uint8_t *storage;
	int err;

	/* Initialize ECU state machine. */
	obd_ecu_st = OBD_ECU_ST_IDLE;

	/* Initialize autoscan state. */
	obd_autoscan_state = OBD_AUTOSCAN_IDLE;
	obd_interactive_stop_ack = FALSE;

	/* Initialize state machine sending response to master. */
	obd_comm_st = OBD_COMM_ST_IDLE;

	/* Set id of module in response structure. */
	mcom_response_init(&obd_resp_ack_nak, MCOMM_ECU_ID);
	mcom_response_init(&obd_resp_data, MCOMM_ECU_ID);

	/* Initialize packet sequence. */
	pkt_num = 1;

	/* Select CAN 11bit ID, 500kbit as default communication layer. */
	err = obd_set_comm_mode(OBD_COMM_MODE_CAN_SID_500);
	if (err != 0) {
		return (err);
	}

	/* Set default sample rate during periodic PID acquisition to 50ms. */
	obd_sr = 50 * 1000;

	/* Timer initially expired. */
	esp_timer_set(&obd_timer, 0);

	/*
	 * Keep the queue control structure in internal RAM.
	 * Allocate sample storage in external PSRAM.
	 */
	storage = heap_caps_malloc(OBD_AUTOSCAN_SAMPLE_QUEUE_SIZE *
	    sizeof (obd_autoscan_sample_t),
	    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
	if (storage == NULL) {
		ESP_LOGE("obd", "Cannot allocate sample queue in PSRAM");
		return (ENOMEM);
	}

	/* Create the autoscan sample queue before starting its producer. */
	obd_autoscan_sample_queue = xQueueCreateStatic(
	    OBD_AUTOSCAN_SAMPLE_QUEUE_SIZE,
	    sizeof (obd_autoscan_sample_t), storage,
	    &obd_autoscan_sample_queue_control);
	if (obd_autoscan_sample_queue == NULL) {
		heap_caps_free(storage);
		return (ENOMEM);
	}

	/* Create auto-scan task. */
	if (xTaskCreatePinnedToCore(obd_autoscan_task, "obd_autoscan",
	    OBD_AUTOSCAN_STACK_SIZE, NULL, OBD_AUTOSCAN_PRIORITY,
	    &obd_autoscan_handle, 1) != pdPASS) {
		vQueueDelete(obd_autoscan_sample_queue);
		obd_autoscan_sample_queue = NULL;
		heap_caps_free(storage);
		return (ENOMEM);
	}

	return 0;
}
