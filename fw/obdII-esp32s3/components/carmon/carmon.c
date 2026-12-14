/*********************************************************************
 *
 * Copyright(c) 2015, 2026
 *
 * Implements CarMon service.
 *
 * CarMon device can operate in following modes:
 *
 * o Autonomous
 *   Default mode entered after the device is powered up. The device operates
 *   according to previously configured instructions.
 *
 * o Configuration
 *
 * o Assisted
 *   The device is controlled from remote terminal.
 *
 *********************************************************************/

#include "GenericTypeDefs.h"

#include "bt.h"
#include "carmon.h"
#include "dlfs.h"
#include "ee24.h"
#include "gps.h"
#include "lcd_term.h"
#include "log_upload.h"
#include "master_comm.h"
#include "obd.h"
#include "pic_core.h"
#include "rt_light.h"
#include "utils.h"

#include "esp_log.h"
#include "esp_timer.h"

#include <errno.h>
#include <string.h>
#include <time.h>

/* constants */
/*
 * Defaults values for periodic acquisition mode.
 * Used in case EEPROM parameters are invalid.
 */
/*
 * Activates periodic acquisition of PID values.
 *  - sample rate:  10ms
 *  - Fast group (9 PIDs)
 *    0C - RPM
 *    10 - MAF
 *    23 - Rail pressure
 *    EF - DPF differential pressure
 *    11 - Absolute throttle position
 *    24 - O2 sensor 1 equivalence ratio and voltage
 *    2D - EGR error
 *    34 - O2 sensor 1 equivalence ratio and current
 *    4C - Commanded throttle actuator
 *
 *  - Medium group (6 PIDs)
 *    04 - Calculated load
 *    0B - Intake manifold absolute pressure
 *    0D - Vehicle speed
 *    2C - Commanded EGR
 *    49 - Accelerator pedal position D
 *    42 - Control module voltage
 *    
 *  - Slow group (6 PIDs)
 *    05 - Engine coolant temperature
 *    0F - Intake air temperature
 *    33 - Barometric pressure
 *    78 - EGT bank 1
 *    AD - Injector Feedback Values
 *    DD - DPF accumulation ratio
 */
#define	CM_AUTOSCAN_SR		"000A"
#define	CM_AUTOSCAN_PIDG	"0906060C1023EF11242D344C040B0D2C4942050F3378ADDD"

/* "sample rate" EEPROM parameter number */
#define CM_EEPAR_SR		1
/* "PID groups" EEPROM parameter number */
#define CM_EEPAR_PIDG		2

/* local macros */
/* sets car state */
#define CM_CAR_SET_STATE(st)	cm_car_state |= (st)
/* clears car state */
#define CM_CAR_CLR_STATE(st)	cm_car_state &= (~(st))
/* returns TRUE is particular state is set */
#define CM_STATE_IS_SET(st)	(cm_car_state & (st))

/* DPF distance conversion constant */
#define CM_DPF_DIST_CONV	360000UL

/* Carmon Event IDs */
/* Distance from the last DPF rejuvenation */
#define CM_CME_ID_DPF_DIST	"DPFDIST"

/* dlfs kstats logged every minute */
#define CM_LOG_PERIOD	60 * 1000000UL

/* types */
/* States in 'Configuration' mode */
typedef enum _cm_conf_state_t {
	CM_CONF_ST_IDLE,
	CM_CONF_ST_INIT,
	CM_CONF_ST_RUNNING
} cm_conf_state_t;

/* States in 'Autonomous' mode */
typedef enum _cm_auto_state_t {
	CM_AUTO_ST_IDLE,
	CM_AUTO_ST_WAIT4CORESVC,
	CM_AUTO_ST_INIT,
	CM_AUTO_ST_RUNNING,
	CM_AUTO_ST_WAIT4IDLE
} cm_auto_state_t;

/* States in 'Assisted' mode */
typedef enum _cm_assisted_state_t {
	CM_ASSIST_ST_IDLE,
	CM_ASSIST_ST_INIT,
	CM_ASSIST_ST_RUNNING
} cm_assist_state_t;

/* local variables */
/* Monotonic time of the last DPF elapsed-time update, in microseconds. */
static int64_t cm_dpf_time;

/* car state - bit mask */
static unsigned int cm_car_state;

/* car state values */
static struct {
	unsigned int	load;		/* Calculated engine load */
	unsigned int	maf;		/* Mass air flow */
	unsigned int	vbat;		/* Control module voltage */
	int		water;		/* water coolant temperature */
	int		egt11;		/* exhaust gas temperature bank 11 */
	int		egt12;		/* exhaust gas temperature bank 12 */
	unsigned long	dpf_dt;		/* time in [us] since last speed info */
	unsigned long	dpf_speed;	/* last speed in [km/h] */
	unsigned long	dpf_dist;	/* distance since last DPF rejuv. */
	unsigned long	dpf_dist_saved;	/* last distance since last DPF rejuv.*/
	unsigned int	dpf_ar;		/* DPF accumulation ratio */
	int		dpf_dp;		/* DPF differential pressure */
} cm_stv;

/* structure holding ACK/NAK response to master */
static mcom_response_t cm_resp_ack_nak;
/* current mode of operation, also read by the OBD autoscan task. */
static _Atomic(cm_mode_t) cm_mode;
/* next mode of operation */
static cm_mode_t cm_next_mode;
/*
 * If set to TRUE, ACK/NAK is sent to master after transition
 * to another mode is finished.
 */
static BOOL cm_next_mode_send_ack;
/* current state when operating in configuration mode */
static cm_conf_state_t	cm_conf_st;
/* current state when operating in autonomous mode */
static cm_auto_state_t	cm_auto_st;
/* current state when operating in assisted mode */
static cm_assist_state_t	cm_assist_st;

/*
 * Log record - buffer needs to be big enough to be able to hold
 * all types of log records.
 */
static char log_record[150];

/* TRUE if log device available; FALSE otherwise. */
static BOOL cm_log_available;
/* Set to TRUE once the first ECU PID is logged to the log device. */
static BOOL cm_ecu_pid_logged;

/* Used for periodic log of dlfs kstats. */
static rtl_timer_t *cm_log_timer;

/* local functions */

/* Logs Carmon Event to log device. */
static void cm_log_cme(char *, unsigned int, unsigned int, const char *);

/* Logs dlfs kstats to log device. */
static void cm_log_dlfs_kstat(void);

/* Returns TRUE when log records may be created. */
static BOOL cm_log_enabled(void);

/*
 * Accumulate actual elapsed time between vehicle-speed samples.
 * Called from the same application task as PID processing.
 */
static void
cm_dpf_time_update(void)
{
	int64_t now;

	now = esp_timer_get_time();
	cm_stv.dpf_dt += (unsigned long)(now - cm_dpf_time);
	cm_dpf_time = now;
}

/*
 * Car state machine.
 * Determines current car state from available data.
 * Used by 'alarm' service to determine what kind of information
 * should be presented to user.
 */
static void
cm_update_car_state(unsigned char *d, int ln, const char *ts)
{
	/* Take desired action based on PID value received. */
	switch (d[0]) {
	/* Engine RPM */
	case OBD_PID_RPM: {
		/*
		 * Engine is considered running for RPM > 200.
		 * If engine is stopped, clear 'engine warmed' flag.
		 */
		if (OBD_GET_RPM_VALUE(d + 1) > 200) {
			/*
			 * Clear volatile state values if engine
			 * has just been started.
			 */
			if (!CM_STATE_IS_SET(CM_ENGINE_RUNNING)) {
				cm_stv.dpf_dt = 0;
				cm_stv.dpf_speed = 0;
			}

			CM_CAR_SET_STATE(CM_ENGINE_RUNNING);
		} else {
			/*
			 * If engine has just been stopped, then
			 *  - clear 'engine warmed' flag
			 *  - save nv state to EEPROM
			 */
			if (CM_STATE_IS_SET(CM_ENGINE_RUNNING)) {
				unsigned char *nv_state = ee24_get_nv_state();
				unsigned int dist = cm_stv.dpf_dist /
				    CM_DPF_DIST_CONV;

				/*
				 * Save km since the last DPF rejuvenation,
				 * MSB first.
				 */
				nv_state[0] = dist / 256;
				nv_state[1] = dist & 255;
				ee24_save_nv_state();

				CM_CAR_CLR_STATE(CM_ENGINE_WARMED);
			}

			CM_CAR_CLR_STATE(CM_ENGINE_RUNNING);
		}
	} break;

	/* Vehicle speed */
	case OBD_PID_SPEED: {
		unsigned int curr_speed = OBD_GET_SPEED_VALUE(d + 1);

		/* Vehicle is considered moving for SPEED > 0. */
		if (curr_speed > 0) {
			CM_CAR_SET_STATE(CM_VEHICLE_MOVING);
		} else {
			CM_CAR_CLR_STATE(CM_VEHICLE_MOVING);
		}

		/*
		 * Re-calculate distance since last DPF rejuvenation.
		 * But only if engine is running.
		 */
		if (CM_STATE_IS_SET(CM_ENGINE_RUNNING)) {
			cm_stv.dpf_dist += ((cm_stv.dpf_speed + curr_speed) *
			    cm_stv.dpf_dt) / 2000UL;

			/* Update state values. */
			cm_stv.dpf_speed = curr_speed;
			cm_stv.dpf_dt = 0;
		}
	} break;

	/*
	 * Calculated engine load
	 */
	case OBD_PID_LOAD: {
		cm_stv.load = OBD_GET_LOAD_VALUE(d + 1);
	} break;

	/*
 	 * Mass air flow
	 */
	case OBD_PID_MAF: {
		cm_stv.maf = OBD_GET_MAF_VALUE(d + 1);
	} break;

	/*
 	 * Control module voltage
	 */
	case OBD_PID_VBAT: {
		cm_stv.vbat = OBD_GET_VBAT_VALUE(d + 1);
	} break;

	/*
	 * Engine coolant temperature
	 */
	case OBD_PID_WATER: {
		cm_stv.water = OBD_GET_WATER_VALUE(d + 1);

		/*
		 * Engine is considered warmed once coolant temperature
		 * reaches 90 Celsius degrees.
		 * Reset when engine is stopped.
		 */
		if (cm_stv.water >= 90) {
			CM_CAR_SET_STATE(CM_ENGINE_WARMED);
		}
	} break;

	/*
 	 * DPF differential pressure
	 */
	case OBD_PID_DPFDP: {
		cm_stv.dpf_dp = OBD_GET_DPFDP_VALUE(d + 1);
	} break;

	/*
	 * DPF accumulation ratio & DPF rejuvenation status.
	 */
	case OBD_PID_DPFAR: {
		/* DPF accumulation ratio */
		cm_stv.dpf_ar = OBD_GET_DPFAR_VALUE(d + 1);

		/* DPF rejuvenation status */
		if (OBD_GET_DPF_REJUV_STS(d + 1)) {
			CM_CAR_SET_STATE(CM_DPF_REJUV_INPROGRESS);
		} else {
			/*
			 * If rejuvenation has just finished,
			 * let alarm module know it should display
			 * "distance since the last DPF rejuvenation"
			 * and reset it.
			 */
			if (CM_STATE_IS_SET(CM_DPF_REJUV_INPROGRESS) &&
			    cm_stv.dpf_ar == 0) {
				cm_stv.dpf_dist_saved =
				    cm_stv.dpf_dist / (CM_DPF_DIST_CONV * 10);
				cm_stv.dpf_dist = 0;
				CM_CAR_SET_STATE(CM_DISPLAY_DPF_DIST);

				/*
				 * Log distance from the last DPF rejuvenation.
				 */
				cm_log_cme(CM_CME_ID_DPF_DIST,
				    cm_stv.dpf_dist_saved, 2, ts);
			}

			/*
			 * "distance since the last DPF rejuvenation"
			 * is displayed right after DPF rejuvenation
			 * finishes as long as DPF accumulation ratio
			 * stays at 0%.
			 */
			if (CM_STATE_IS_SET(CM_DISPLAY_DPF_DIST) &&
			    cm_stv.dpf_ar > 0) {
				CM_CAR_CLR_STATE(CM_DISPLAY_DPF_DIST);
			}

			CM_CAR_CLR_STATE(CM_DPF_REJUV_INPROGRESS);
		}
	} break;
	} /* switch */
}

/*
 * Alarm service.
 * Every time OBD layer receives current PID value,
 * that value is passed to alarm framework which
 * detects events interesting to user and indicates
 * (e.g. via heartbeat LED) such event occurred.
 */
static void
cm_alarm_process(unsigned char *d, int ln)
{
	static int warn_phase = 0;
	char *fb_addr;
	int fb_size;

	/* Take desired action based on PID value received. */
	switch (d[0]) {
	/*
	 * EGT bank 1
	 *
	 * Inform user via LED if there is an active DPF regeneration
	 * currently in progress.
	 */
	case OBD_PID_EGT1:
		/*
		 * Extract value of EGT11 and EGT12 sensors from raw ECU data.
		 * Skip PID number and byte containing mask of supported EGT
		 * sensors. Result is in degree Celsius.
		 */
		cm_stv.egt11 = OBD_GET_EGT_VALUE(d + 2, 1);
		cm_stv.egt12 = OBD_GET_EGT_VALUE(d + 2, 2);

		/*
		 * State machine.
		 * Indicate EGT12 temperature on heartbeat LED.
		 * egt12 > 400 - LED blinking slowly
		 * egt12 > 500 - LED blinking quickly
		 * egt12 > 550 - LED permanently ON
		 */
		switch (warn_phase) {
		/* Initialization phase. */
		case 0:
			warn_phase = 1;
			break;

		/* Warning off. */
		case 1:
			if (cm_stv.egt12 > 400) {
				warn_phase = 2;
			}
			break;

		/* Warning phase 1 - LED slowly blinking. */
		case 2:
			if (cm_stv.egt12 < 380) {
				warn_phase = 1;
			}

			if (cm_stv.egt12 > 500) {
				warn_phase = 3;
			}
			break;

		/* Warning phase 2 - LED blinking quickly. */
		case 3:
			if (cm_stv.egt12 < 480) {
				warn_phase = 2;
			}

			if (cm_stv.egt12 > 550) {
				warn_phase = 4;
			}
			break;

		/* Warning phase 3 - LED permanently ON. */
		case 4:
			if (cm_stv.egt12 < 530) {
				warn_phase = 3;
			}
			break;

		/* Something went wrong - start from the scratch. */
		default:
			warn_phase = 0;
			break;
		} /* switch */

		/* Restore the alarm indication after an ECU outage. */
		switch (warn_phase) {
		case 1:
			rtl_hb_mode(HB_MODE_OFF, 0, 0);
			break;
		case 2:
			rtl_hb_mode(HB_MODE_TICKS, 500, 1);
			break;
		case 3:
			rtl_hb_mode(HB_MODE_TICKS, 125, 1);
			break;
		case 4:
			rtl_hb_mode(HB_MODE_ON, 0, 0);
			break;
		}

		break;

	/*
	 * Injector feedback value #1, #2, #3, #4
	 *
	 * Refresh terminal.
	 *
	 * If engine is running AND vehicle is stopped
	 * display injector feedback values.
	 *
	 * Otherwise display following information:
	 *
	 *  - row 1
	 *    - DPF rejuvenation status
	 *    - Coolant temperature
	 *    - Exhaust gas temperature EGT11
	 *      or distance since the last DPF rejuvenation
	 *    - DPF accumulation ratio
	 *    - GPS course
	 *  - row 2 - "99g 999hPa 100% " - idle
	 *            "99g 999hPa 13.8V" - running
	 *    - MAF - 0-99g
	 *    - DPF differential pressure - -50-999hPa
	 *    - LOAD (engine idle) - 0-100%
	 *      or battery voltage (running) - 10.0-15.0V
	 */
	case OBD_PID_INJFB:
		/*
		 * Obtain information about framebuffer.
		 * If that fails, then terminal is unavailable,
		 * in which case there is no point to proceed
		 * with the update.
		 */
		if (lcdterm_fb_info(&fb_addr, &fb_size) != 0) {
			break;
		}

		/*
		 * Make sure string has exactly 16x2 characters
		 * (which is size of LCD display).
		 * If string was shorter null terminator would
		 * be displayed as well (as bogus character).
		 */

		/*
		 * Display injector corrections if following conditions are met:
		 *   - engine running
		 *   - vehicle stopped
		 *   - DPF rejuvenation not running
		 *   - distance since the last rejuvenation not being displayed
		 */
		if ((CM_STATE_IS_SET(CM_ENGINE_RUNNING)) &&
		    !(CM_STATE_IS_SET(CM_VEHICLE_MOVING)) &&
		    !(CM_STATE_IS_SET(CM_DPF_REJUV_INPROGRESS)) &&
		    !(CM_STATE_IS_SET(CM_DISPLAY_DPF_DIST))) {
			/* row 1 */
			fb_addr[0] = ' ';
			long2str(OBD_GET_INJFB_VALUE(d + 1, 1), fb_addr + 1, 3,
			    FALSE);
			fb_addr[4] = ' ';
			long2str(OBD_GET_INJFB_VALUE(d + 1, 2), fb_addr + 5, 3,
			    FALSE);
			fb_addr[8] = ' ';
			long2str(OBD_GET_INJFB_VALUE(d + 1, 3), fb_addr + 9, 3,
			    FALSE);
			fb_addr[12] = ' ';
			long2str(OBD_GET_INJFB_VALUE(d + 1, 4), fb_addr + 13, 3,
			    FALSE);

			/* row 2 - "99g 999hPa 100% " */
			long2str(cm_stv.maf, fb_addr + 16, 2, FALSE);
			fb_addr[18] = 'g';
			long2str(cm_stv.dpf_dp, fb_addr + 19, 4, FALSE);
			fb_addr[23] = 'h';
			fb_addr[24] = 'P';
			fb_addr[25] = 'a';
			fb_addr[26] = ' ';
			long2str(cm_stv.load, fb_addr + 27, 3, FALSE);
			fb_addr[30] = '%';
			fb_addr[31] = ' ';
		} else {
			/* row 1 */
			fb_addr[0] = CM_STATE_IS_SET(CM_DPF_REJUV_INPROGRESS) ?
			    'R' : ' ';
			long2str(cm_stv.water, fb_addr + 1, 3, FALSE);
			fb_addr[4] = 0xdf;
			fb_addr[5] = ' ';

			long2str(cm_stv.egt11, fb_addr + 6, 3, FALSE);
			fb_addr[9] = 0xdf;

			if (CM_STATE_IS_SET(CM_DISPLAY_DPF_DIST)) {
				long2str(cm_stv.dpf_dist_saved, fb_addr + 10, 3,
				    FALSE);

				fb_addr[13]= 'k';
				fb_addr[14]= 'm';
			} else {
				fb_addr[10] = ' ';

				long2str(cm_stv.dpf_ar, fb_addr + 11, 3, FALSE);
				fb_addr[14] = '%';
			}

			fb_addr[15] = gps_get_status() > 0 ?
			    gps_get_course() : ' ';

			/* row 2 - "99g 999hPa 13.8V" */
			long2str(cm_stv.maf, fb_addr + 16, 2, FALSE);
			fb_addr[18] = 'g';
			long2str(cm_stv.dpf_dp, fb_addr + 19, 4, FALSE);
			fb_addr[23] = 'h';
			fb_addr[24] = 'P';
			fb_addr[25] = 'a';
			fb_addr[26] = ' ';
			long2str(cm_stv.vbat / 10, fb_addr + 27, 2, FALSE);
			fb_addr[29] = '.';
			long2str(cm_stv.vbat % 10, fb_addr + 30, 1, FALSE);
			fb_addr[31] = 'V';
		}

		break;

	/* No action is to be taken for provided PID. */
	default:
		break;
	}
}

/*
 * Initiates transition to another operating mode.
 */
static int
cm_request_mode_change(cm_mode_t next_mode, BOOL send_ack)
{
	cm_next_mode = next_mode;
	cm_next_mode_send_ack = send_ack;

	return 0;
}

/*
 * Finishes transition to another operating mode.
 */
static void
cm_finish_mode_change(void)
{
	cm_mode = cm_next_mode;
}

/*
 * Returns TRUE if mode change is requested. FALSE otherwise.
 */
static BOOL
cm_mode_change_requested(void)
{
	return (cm_next_mode != cm_mode);
}

/*
 * Sends ACK to master.
 */
static int
cm_send_ack_response_to_master(void)
{
	int err;

	err = mcom_prepare_ack_response(&cm_resp_ack_nak);

	if (err == 0) {
		mcom_queue_response(&cm_resp_ack_nak);
	}

	return err;
}

/*
 * Sends NAK to master.
 */
static int
cm_send_nak_response_to_master(unsigned char e)
{
	int err;

	err = mcom_prepare_nak_response(&cm_resp_ack_nak, e);

	if (err == 0) {
		mcom_queue_response(&cm_resp_ack_nak);
	}

	return err;
}

/*
 * If requested, inform master about result
 * of transition to different operating mode.
 */
static void
cm_send_change_mode_result_to_master(int res)
{
	/* Do not inform the master. */ 
	if (!cm_next_mode_send_ack) {
		return;
	}

	cm_next_mode_send_ack = FALSE;

	if (res == 0) {
		cm_send_ack_response_to_master();
	} else {
		cm_send_nak_response_to_master(mcom_err_translate(res));
	}
}

/*
 * Service routine handling 'Configuration mode'
 */
static int
cm_config_svc(void)
{
	switch (cm_conf_st) {
	/* Idle mode. */
	case CM_CONF_ST_IDLE:
		break;

	/* Prepare the device for working in 'configure' mode. */
	case CM_CONF_ST_INIT:
		/* Nothing to be done for now. */

		/* Send result of the operation to the master. */
		cm_send_change_mode_result_to_master(0);

		cm_conf_st = CM_CONF_ST_RUNNING;
		break;

	/*
	 * Now running in 'configure' mode...
	 * Run until mode transition is requested.
	 */
	case CM_CONF_ST_RUNNING:
		if (!cm_mode_change_requested()) {
			break;
		}

		/*
		 * Make sure we start with initialization phase
		 * next time assisted mode is entered.
		 */
		cm_conf_st = CM_CONF_ST_INIT;

		/* Finish transition. */
		cm_finish_mode_change();
		break;
	} /* switch */

	return 0;
}

/*
 * Process autoscanned PIDs. Drain the entire
 * queue when the autoscan task has acknowledged a stop.
 */
static void
cm_process_autoscan_samples(void)
{
	obd_autoscan_sample_t sample;

	/* Process all autoscanned PIDs - drain the queue */
	while (obd_autoscan_get_sample(&sample)) {
		/* Skip the positive-response service byte. */
		cm_obd_pid_callback(sample.data + 1, sample.len - 1,
		    &sample.received_at);
	}
}

/*
 * Service routine handling 'Autonomous mode'
 */
static int
cm_autonomous_svc(void)
{
	int err;

	switch (cm_auto_st) {
	/* Idle mode. */
	case CM_AUTO_ST_IDLE:
		break;

	/* Wait until core services are up and running */
	case CM_AUTO_ST_WAIT4CORESVC:
		/*
		 * Allow interactive operation even when core services
		 * cannot become ready.
		 */
		if (cm_mode_change_requested()) {
			cm_finish_mode_change();
			break;
		}

		if (!pcore_svc_online()) {
			break;
		}

		cm_auto_st = CM_AUTO_ST_INIT;

		break;

	/*
	 * Prepare the device for working in autonomous mode.
	 * Switch to 'assisted mode' in case initialization fails.
	 */
#if 0
	case CM_AUTO_ST_INIT: {
		int sr_ln, pidg_ln;
		unsigned char *sr_pv, *pidg_pv;

		/* Re-load nv state from EEPROM. */
		if (ee24_nv_state_valid()) {
			unsigned char *nv_state = ee24_get_nv_state();

			/* Distance in km since the last DPF rejuvenation. */
			cm_stv.dpf_dist = (nv_state[0] * 256 + nv_state[1]) *
			    CM_DPF_DIST_CONV;
		}

		/*
		 * Configure PID autoscan mode from EEPROM parameters.
		 * Fallback to default values in case EEPROM content is invalid.
		 */
		if ((ee24_getpar(CM_EEPAR_SR, &sr_ln, &sr_pv) == 0) &&
		    (ee24_getpar(CM_EEPAR_PIDG, &pidg_ln, &pidg_pv) == 0) &&
		    (obd_autoscan_conf_sr(sr_pv, FALSE) == 0) &&
		    (obd_autoscan_conf_pidg(pidg_pv, pidg_ln, FALSE) == 0) &&
		    (obd_autoscan_conf_mode(TRUE) == 0)) {
			/* Autonomous mode successfully initialized. */
			err = 0;
			cm_auto_st = CM_AUTO_ST_RUNNING;
		} else if ((obd_autoscan_conf_sr(CM_AUTOSCAN_SR, TRUE) == 0) &&
		    (obd_autoscan_conf_pidg(CM_AUTOSCAN_PIDG,
		    sizeof (CM_AUTOSCAN_PIDG) - 1, TRUE) == 0) &&
		    (obd_autoscan_conf_mode(TRUE) == 0)) {

			/* Autonomous mode successfully initialized. */
			err = 0;
			cm_auto_st = CM_AUTO_ST_RUNNING;
		} else {
			/* Initialization failed. Fall back to assisted mode. */
			err = EINVAL;
			cm_mode = cm_next_mode = CM_MODE_ASSISTED;
		}

		/* Send result of the operation to the master. */
		cm_send_change_mode_result_to_master(err);

	} break;
#else /* 0 */
	case CM_AUTO_ST_INIT: {
		int pidg_ln;
		unsigned char *pidg_pv;

		/* Re-load nv state from EEPROM. */
		if (ee24_nv_state_valid()) {
			unsigned char *nv_state = ee24_get_nv_state();

			/* Distance in km since the last DPF rejuvenation. */
			cm_stv.dpf_dist = (nv_state[0] * 256 + nv_state[1]) *
			    CM_DPF_DIST_CONV;
		}

		/* Load the PID groups before enabling the autoscan task. */
		err = ee24_getpar(CM_EEPAR_PIDG, &pidg_ln, &pidg_pv);
		if (err == 0 && pidg_ln >= OBD_PID_GROUP_NUM) {
			err = obd_autoscan_conf_pidg(pidg_pv, pidg_ln, FALSE);
		} else {
			err = EINVAL;
		}

		if (err != 0) {
			err = obd_autoscan_conf_pidg(CM_AUTOSCAN_PIDG,
			    sizeof (CM_AUTOSCAN_PIDG) - 1, TRUE);
		}

		if (err == 0) {
			obd_autoscan_start();
			cm_auto_st = CM_AUTO_ST_RUNNING;
		} else {
			cm_mode = cm_next_mode = CM_MODE_ASSISTED;
		}

		cm_send_change_mode_result_to_master(err);

	} break;
#endif /* 0 */
	/*
	 * Autonomous mode running...
	 * Run until mode transition is requested.
	 */
	case CM_AUTO_ST_RUNNING:
		/*
		 * If mode is to be changed,
		 * instruct obd module to enter idle mode.
		 */
		if (cm_mode_change_requested()) {
			cm_auto_st = CM_AUTO_ST_WAIT4IDLE;
		} else {
			/* Process autoscanned OBD PIDs */
			cm_process_autoscan_samples();
		}

		break;

	/* Wait until obd module enters idle mode. */
	case CM_AUTO_ST_WAIT4IDLE:
		if (obd_autoscan_stop() == EAGAIN) {
			break;
		}

		/* Process autoscanned OBD PIDs. */
		cm_process_autoscan_samples();

		/*
		 * OBD acquisition has stopped. Save queued sectors
		 * and the last partial sector before leaving this mode.
		 */
		err = cm_log_sync();

		/*
		 * Make sure we start with initialization phase
		 * next time autonomous mode is entered.
		 */
		cm_auto_st = CM_AUTO_ST_INIT;

		/*
		 * Finish transition even if synchronization failed,
		 * so storage errors do not prevent interactive operation.
		 */
		cm_finish_mode_change();

		/* Report the result after the mode has changed. */
		cm_send_change_mode_result_to_master(err);
		break;
	}

	return 0;
}

/*
 * Service routine handling 'Assisted mode'
 */
static int
cm_assisted_svc(void)
{
	switch (cm_assist_st) {
	/* Idle mode. */
	case CM_ASSIST_ST_IDLE:
		break;

	/* Prepare the device for working in assisted mode. */
	case CM_ASSIST_ST_INIT:
		/* Nothing to be done for now. */

		/* Send result of the operation to the master. */
		cm_send_change_mode_result_to_master(0);

		cm_assist_st = CM_ASSIST_ST_RUNNING;
		break;

	/*
	 * Assisted mode running...
	 * Run until mode transition is requested.
	 */
	case CM_ASSIST_ST_RUNNING:
		if (!cm_mode_change_requested()) {
			break;
		}

		/*
		 * Make sure we start with initialization phase
		 * next time assisted mode is entered.
		 */
		cm_assist_st = CM_ASSIST_ST_INIT;

		/* Finish transition. */
		cm_finish_mode_change();
		break;
	} /* switch */

	return 0;
}

/*
 * Configures module.
 * Returns:
 *        0 - configuration process successfully finished
 *   EAGAIN - configuration process successfully commenced
 *   EINVAL - input data invalid
 */
static int
cm_conf(char *data, int ln)
{
	int mode;

	if (ln != 2) {
		return EINVAL;
	}

	/* Operating mode. */
	mode = hex2ulong(data, 2);

	if ((mode < CM_MODE_CONFIGURE) || (mode > CM_MODE_ASSISTED)) {
		return EINVAL;
	}

	/* No change. */
	if (cm_mode == mode) {
		return 0;
	}

	/* Initiate transition, send result of the operation to the master. */
	cm_request_mode_change(mode, TRUE);

	return EAGAIN;
}

/*
 * Save CSV record to the SD card and remote server.
 *
 * Mirror the original CSV bytes without waiting for the network.
 * Preserve the DLFS return value; a full upload queue affects only its copy.
 * Called only from port_task(), like the original logging functions.
 */
static ssize_t
cm_log_write(const char *data, size_t len)
{
	(void)log_upload_enqueue(data, len);
	return (dlfs_write(0, data, len));
}

/* Logs PID value to log device. */
static BOOL
cm_log_pid(unsigned char *d, int ln, const char *ts)
{
	/*
	 * Save PID value to log device.
	 * Log record is in CSV format as specified in rfc4180:
	 *
	 * <timestamp>,ECU<mode><pid number>,<pid value>CRLF
	 *
	 * format of <timestamp>: YYYYMMDDhhmmssmmm
	 * <pid value> is in form of raw data received from ECU
	 *
	 */

	/*
	 * Log timestamp and PID address first. Resulting string
	 * fits the available buffer for sure, so no need to
	 * check for buffer overflow.
	 */
	log_record[0] = '\0';
	strcat(log_record, ts);
	strcat(log_record + 17, ",ECU01");
	uint2hex(d[0], log_record + 23, 1);
	log_record[25] = ',';

	/*
	 * Append PID value.
	 * Handle scenario when resulting log record does not fit
	 * a buffer. Log error string instead of PID value in such case.
	 */
	if (26 + 2 * (ln - 1) + 3 > sizeof (log_record)) {
		log_record[26] = '\0';
		strcat(log_record + 26, "ERR_OVERFLOW\r\n");
	} else {
		int i;
		size_t pos;

		for (i = 1, pos = 26; i < ln; i++, pos += 2) {
			uint2hex(d[i], log_record + pos, 1);
		}

		/* Append 'end of log record' marker. */
		log_record[pos++] = '\r';
		log_record[pos++] = '\n';
		log_record[pos] = '\0';
	}

	/*
	 * Write log record to log devices (SD card and remote server).
	 */
	return (cm_log_write(log_record, strlen(log_record)) > 0);
}

/* Logs GPS data to log device. */
static void
cm_log_gps(char *d)
{
	char *ts = pcore_gettime();

	/*
	 * Log record is in CSV format as specified in rfc4180:
	 *
	 * <timestamp>,GPS,<NMEA sentence>CRLF
	 *
	 * format of <timestamp>: YYYYMMDDhhmmssmmm
	 *
	 */

	/*
	 * timestamp and name-value pair are to be logged.
	 * strcat guarantees that the resulting string is NULL-terminated.
	 */
	log_record[0] = '\0';
	strcat(log_record, ts);
	strcat(log_record + 17, ",GPS,");
	strcat(log_record + 22, d);
	strcat(log_record, "\r\n");

	/*
	 * Write log record to log devices (SD card and remote server).
	 */
	cm_log_write(log_record, strlen(log_record));
}

/* Logs Carmon Event to log device. */
static void
cm_log_cme(char *event_id, unsigned int value, unsigned int ln, const char *ts)
{
	size_t pos;

	if (ts == NULL) {
		return;
	}

	/*
	 * Log record is in CSV format as specified in rfc4180:
	 *
	 * <timestamp>,CME,<event_id>,<value>CRLF
	 *
	 * format of <timestamp>: YYYYMMDDhhmmssmmm
	 *
	 */

	/*
	 * Log timestamp and Carmon Event mark first.
	 * Resulting string fits the available buffer for sure,
	 * so no need to check for buffer overflow.
	 */
	log_record[0] = '\0';
	strcat(log_record, ts);
	strcat(log_record + 17, ",CME,");

	/* Append event ID. */
	strcat(log_record + 22, event_id);

	/* Append CSV separator followed by 32-bit event value. */
	pos = 22 + strlen(event_id);
	strcat(log_record + pos, ",");
	pos++;
	uint2hex(value, log_record + pos, ln);
	pos += ln * 2;
	
	/* Append 'end of log record' marker. */
	log_record[pos++] = '\r';
	log_record[pos++] = '\n';

	/*
	 * Write log record to log devices (SD card and remote server).
	 */
	cm_log_write(log_record, pos);
}

/* Logs dlfs kstats to log device. */
static void
cm_log_dlfs_kstat(void)
{
	size_t pos;
	char *ts = pcore_gettime();

	/*
	 * Log record is in CSV format as specified in rfc4180:
	 *
	 * <timestamp>,CMK,DLFS,<value>CRLF
	 *
	 * format of <timestamp>: YYYYMMDDhhmmssmmm
	 *
	 */

	/*
	 * Log timestamp and kstat mark first.
	 * Resulting string fits the available buffer for sure,
	 * so no need to check for buffer overflow.
	 */
	log_record[0] = '\0';
	strcat(log_record, ts);
	strcat(log_record + 17, ",CMK,DLFS,");

	/* Append dlfs kstat. */
	strcat(log_record + 27, dlfs_create_kstat_log_record());
	pos = strlen(log_record);

	/* Append 'end of log record' marker. */
	log_record[pos++] = '\r';
	log_record[pos++] = '\n';

	/*
	 * Write log record to the log devices (SD card and remote server).
	 */
	cm_log_write(log_record, pos);
}

/*
 * Log records are created only in autonomous mode.
 */
static BOOL
cm_log_enabled(void)
{
	return (cm_log_available && cm_mode == CM_MODE_AUTONOMOUS);
}

/* public functions */

/*
 * Main service routine.
 * Called from application task context.
 */
int
cm_main_svc(void)
{
	cm_dpf_time_update();

	/*
	 * Start periodically log dlfs kstats once connection to ECU
	 * has been established.
	 */
	if (cm_log_enabled() && cm_ecu_pid_logged &&
	    rtl_timer_expired(cm_log_timer)) {
		rtl_timer_init(&cm_log_timer, CM_LOG_PERIOD);

		cm_log_dlfs_kstat();
	}

	/*
	 * Invoke appropriate service routine.
	 */
	switch (cm_mode) {
	case CM_MODE_CONFIGURE:
		cm_config_svc();
		break;

	case CM_MODE_AUTONOMOUS:
		cm_autonomous_svc();
		break;

	case CM_MODE_ASSISTED:
		cm_assisted_svc();
		break;
	}

	return 0;
}

/*
 * Processes query from master.
 */
int
cm_process_query(char *data, int ln)
{
	int err = 0;
	BOOL translate_err = TRUE;
	BOOL respond_with_ack = TRUE;
	BOOL respond_now = TRUE;

	/* Handle OBD commands */
	switch (data[0]) {
	/* Configure the module. */
	case CM_CMD_CONF:
		err = cm_conf(&data[1], ln - 1);

		if (err == EAGAIN) {
			/*
			 * Let OBD service respond later once
			 * configuration process is finished.
			 */
			respond_now = FALSE;
		} else if (err != 0) {
			/* Unrecoverable error. */
			respond_with_ack = FALSE;
		}

		break;

	/* unknown command */
	default:
		err = MCOM_NAK_UNKNOWN_IDCMD;
		translate_err = FALSE;
		respond_with_ack = FALSE;

		break;
	} /* switch */

	/* Do not respond now, Carmon service will take care of that. */
	if (!respond_now)
		return 0;

	/* Send response to master indicating that command was processed. */
	if (respond_with_ack) {
		cm_send_ack_response_to_master();
	} else {
		/* Translate error code if appropriate. */
		if (translate_err)
			err = mcom_err_translate(err);

		cm_send_nak_response_to_master(err);
	}

	return 0;
}

/*
 * Initialize logging after DLFS initialization.
 * Called once from task context before processing PID values.
 *
 * Returns 0 if the log was opened, otherwise an error from dlfs_open().
 * Actual writes to the card are handled by dlfs_flush_ul_svc().
 */
int
cm_log_init(void)
{
	int err;

	/* Create new log file. */
	err = dlfs_open("obd_log", O_CREAT);
	cm_log_available = (err == 0);

	/* No ECU PID logged yet. */
	cm_ecu_pid_logged = FALSE;

	/* Clear IO statistics. */
	dlfs_kstat_clear();

	return (err);
}

/*
 * Synchronize the log if logging is enabled.
 * Returns 0 if logging is disabled or synchronization succeeded,
 * otherwise an error from dlfs_sync().
 */
int
cm_log_sync(void)
{
	if (!cm_log_available) {
		return (0);
	}

	return (dlfs_sync(0));
}

/*
 * Initialize CarMon state and logging.
 * Unavailable storage does not prevent initialization.
 */
int
cm_init(void)
{
	int err;

	/* Enter 'autonomous mode' after power up. */
	cm_conf_st = CM_CONF_ST_INIT;
	cm_auto_st = CM_AUTO_ST_WAIT4CORESVC;
	cm_assist_st = CM_ASSIST_ST_INIT;
	cm_next_mode_send_ack = FALSE;
	cm_mode = cm_next_mode = CM_MODE_AUTONOMOUS;

	/* Set id of module in response structure. */
	mcom_response_init(&cm_resp_ack_nak, MCOMM_CM_ID);

	/* Initialize logging; continue even if storage is unavailable. */
	err = cm_log_init();
	if (err != 0) {
		ESP_LOGW("carmon", "Log initialization failed: %d", err);
	} else {
		ESP_LOGI("carmon", "OBD log opened");
	}

	/* Reset car state. */
	cm_car_state = 0;
	cm_stv.dpf_dt = 0;
	cm_stv.dpf_speed = 0;
	cm_stv.dpf_dist = 0;

	cm_dpf_time = esp_timer_get_time();

	/* Used for periodic log of dlfs kstats. */
	return (rtl_timer_init(&cm_log_timer, CM_LOG_PERIOD));

#if 0
	/* Register and enable main service routine. */
	rtl_svc_init("CarMon", cm_main_svc, TRUE, TRUE);
#endif
}

/* Returns current operating mode. */
cm_mode_t
cm_get_mode(void)
{
	return cm_mode;
}

/*
 * Process current PID in port_task(). The timestamp of a queued
 * sample is the time when the complete response was received.
 */
void
cm_obd_pid_callback(unsigned char *d, int ln, const struct timeval *received_at)
{
	static BOOL bt_suspended = FALSE;

	char received_ts[18];
	const char *ts = NULL;

	/* Include time spent waiting for the current PID response. */
	cm_dpf_time_update();

	/*
	 * Communication with ECU established - turn off Bluetooth module
	 * if operating in autonomous mode.
	 */
	if (!bt_suspended && cm_get_mode() == CM_MODE_AUTONOMOUS) {
		bt_suspended = TRUE;

		bt_suspend();
	}

	/* Log PID only when autonomous logging is enabled. */
	if (cm_log_enabled()) {
		if (received_at == NULL) {
			ts = pcore_gettime();
		} else {
			time_t sec = received_at->tv_sec;
			struct tm utc;

			if (gmtime_r(&sec, &utc) != NULL &&
			    strftime(received_ts, sizeof (received_ts),
			    "%Y%m%d%H%M%S", &utc) == 14) {
				long2str(received_at->tv_usec / 1000,
				    received_ts + 14, 3, TRUE);
				received_ts[17] = '\0';
				ts = received_ts;
			}
		}

		if (ts != NULL && cm_log_pid(d, ln, ts)) {
			cm_ecu_pid_logged = TRUE;
		}
	}

	/* Update car state. */
	cm_update_car_state(d, ln, ts);

	/* Pass received PID value to alarm framework. */
	cm_alarm_process(d, ln);
}

/*
 * Processes NMEA sentences received from GPS.
 * It is expected that they are provided in form of NULL-terminated strings.
 */
void
cm_gps_callback(char *d)
{
	/*
	 * Start logging NMEA sentences to the log device
	 * only after at least one ECU PID value has been logged.
	 * That assures that log inode is not wasted in case
	 * connection to ECU is not established before the logger
	 * is turned off.
	 */
	if (cm_log_enabled() && cm_ecu_pid_logged) {
		cm_log_gps(d);
	}
}
