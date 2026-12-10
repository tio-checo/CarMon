/*********************************************************************
 *
 * Definitions for CarMon service.
 *
 *********************************************************************/

#ifndef __CARMON_H
#define __CARMON_H

#include "GenericTypeDefs.h"

#include <sys/time.h>

/* Carmon module commands */
#define	CM_CMD_CONF		'C'	/* configure the module */

/* Car states */
#define CM_ENGINE_RUNNING	0x01	/* engine running */
#define CM_ENGINE_WARMED	0x02	/* coolant warmed */
#define CM_VEHICLE_MOVING	0x04	/* vehicle is moving */
#define CM_DPF_REJUV_INPROGRESS	0x08	/* DPF rejuvenation in progress */
#define CM_DISPLAY_DPF_DIST	0x10	/* display DPF distance since rejuv. */

/* types */
/* Operating modes. */
typedef enum _cm_mode_t {
	CM_MODE_CONFIGURE,
	CM_MODE_AUTONOMOUS,
	CM_MODE_ASSISTED
} cm_mode_t;

/* public functions */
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
 */
extern void cm_obd_pid_callback(unsigned char *, int,
    const struct timeval *);

/* Processes NMEA sentences received from GPS. */
extern void cm_gps_callback(char *);

/*
 * Main service routine.
 * Called from application task context.
 */
extern int cm_main_svc(void);

#endif /* __CARMON_H */
