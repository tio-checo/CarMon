/*********************************************************************
 *
 * Support for PIC core functions.
 *
 *********************************************************************/

#ifndef __PIC_CORE_H
#define __PIC_CORE_H

#include <sys/time.h>

#include "GenericTypeDefs.h"

/* constants */
/* PIC core module commands */
#define	MCOMM_PCORE_CMD_SETTIME	'D'	/* set time and date */
#define	MCOMM_PCORE_CMD_GETTIME	'd'	/* get time and date */
#define	MCOMM_PCORE_CMD_GETTEMP	't'	/* get temperature from MCP9801 */
#define	MCOMM_PCORE_CMD_COMCFG	'C'	/* configure communication parameters */
#define	MCOMM_PCORE_CMD_CALCCRC	'c'	/* calculate CRC-CCITT checksum */
#define	MCOMM_PCORE_CMD_SETEEPAR	'E'	/* set EEPROM parameter */
#define	MCOMM_PCORE_CMD_GETEEPAR	'e'	/* get EEPROM parameter */
#define	MCOMM_PCORE_CMD_READI2C		'i'	/* read from I2C device */
#define	MCOMM_PCORE_CMD_WRITEI2C	'I'	/* write to I2C device */

/* types */

/* variables */
/* used to measure time spent in various functions. */
extern long pcore_gettime_time;

/* public functions */
/* Initialization routine. */
extern int pcore_init(void);

/* PIC core service routine */
extern int pcore_svc(void);

/* Reset pending protocol work from the RTL owner. */
extern void pcore_reset(void);

/* Processes query from master targeted to PIC core module */
extern int pcore_process_query(char *, int);

/* Reads date and time. Returns pointer to resulting string. */
extern char *pcore_gettime(void);

/* Return TRUE if the system clock has been initialized. */
extern BOOL pcore_time_valid(void);

/*
 * Initialize the system clock from an external UTC time source.
 * Called from port_task() only.
 *
 * Returns:
 *        0 - system clock initialized
 *   EINVAL - invalid timestamp
 * EALREADY - system clock already initialized
 *      EIO - system clock update failed
 */
extern int pcore_time_set_initial(const struct timeval *);

/*
 * Sets date and time. Validates provided data.
 * Returns EINVAL value if provided configuration is invalid.
 */
extern int pcore_settime(char *, int, BOOL, BOOL);
#endif /* __PIC_CORE_H */

