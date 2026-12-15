/*********************************************************************
 *
 * Support for LCD terminal connected via I2C bus.
 *
 *********************************************************************/

#ifndef __LCDTERM_H
#define __LCDTERM_H

#include "GenericTypeDefs.h"

#include <sys/time.h>
#include <time.h>

/* public functions */
/* Initialization routine. */
extern int lcdterm_init(void);

/*
 * Refresh the terminal from port_task(), never from an ISR.
 * Returns 0 on success or while waiting, otherwise an I2C error code.
 */
extern int lcdterm_svc(void);

/*
 * Returns information about framebuffer.
 *
 * Return values:
 *       0 - success
 */
extern int lcdterm_fb_info(char **, int *);

#endif /* __LCDTERM_H */

