/*********************************************************************
 *
 * Definitions for CarMon service.
 *
 *********************************************************************/

#ifndef __CARMON_H
#define __CARMON_H

#include "GenericTypeDefs.h"

#include <sys/time.h>

/* constants */

/* Carmon module commands */
#define	CM_CMD_CONF		'C'	/* configure the module */

/* Car states */
#define CM_ENGINE_RUNNING	0x01	/* engine running */
#define CM_ENGINE_WARMED	0x02	/* coolant warmed */
#define CM_VEHICLE_MOVING	0x04	/* vehicle is moving */
#define CM_DPF_REJUV_INPROGRESS	0x08	/* DPF rejuvenation in progress */
#define CM_DISPLAY_DPF_DIST	0x10	/* display DPF distance since rejuv. */

/* Hardware error flags */
#define	CM_ERR_SD		0x01	/* SD card or DLFS unavailable */
#define	CM_ERR_EEPROM		0x02	/* EEPROM unavailable */
#define	CM_ERR_RTC		0x04	/* RTC unavailable */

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

/* types */
/* Operating modes. */
typedef enum _cm_mode_t {
	CM_MODE_CONFIGURE,
	CM_MODE_AUTONOMOUS,
	CM_MODE_ASSISTED
} cm_mode_t;

/* public functions */

/* Set one or more hardware error flags. */
extern void cm_error_set(unsigned int);

/* Clear one or more hardware error flags. */
extern void cm_error_clear(unsigned int);

/* Return currently active hardware error flags. */
extern unsigned int cm_error_get(void);

/*
 * Initialize logging after DLFS initialization.
 * Returns 0 on success, otherwise an error from dlfs_open().
 */
extern int cm_log_init(void);

/*
 * Synchronize the log if logging is enabled.
 * Returns 0 if logging is disabled or synchronization succeeded,
 * otherwise an error from dlfs_sync().
 */
extern int cm_log_sync(void);

/*
 * Initialize CarMon state and logging.
 * Unavailable storage does not prevent initialization.
 */
extern int cm_init(void);

/* Returns current operating mode. */
extern cm_mode_t cm_get_mode(void);

/* Processes query from master. */
extern int cm_process_query(char *, int);

/*
 * Process a PID and its raw data. If received_at is NULL,
 * use the current time for logging.
 * Samples received before clock initialization are not logged.
 */
extern void cm_obd_pid_callback(unsigned char *, int,
    const struct timeval *, BOOL);

/* Processes NMEA sentences received from GPS. */
extern void cm_gps_callback(char *);

/*
 * Main service routine.
 * Called from application task context.
 */
extern int cm_main_svc(void);

#endif /* __CARMON_H */
