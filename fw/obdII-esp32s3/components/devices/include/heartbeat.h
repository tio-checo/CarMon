/*********************************************************************
 *
 * Support for heartbeat and hardware error indication.
 *
 *********************************************************************/

#ifndef __HEARTBEAT_H
#define	__HEARTBEAT_H

#include "esp_err.h"

/* Heartbeat modes. */
#define	HB_MODE_OFF		0
#define	HB_MODE_ON		1
#define	HB_MODE_FIFTY_FIFTY	2
#define	HB_MODE_TICKS		3

/* Heartbeat LED colors. */
#define	HB_COLOR_NONE		0x00
#define	HB_COLOR_GREEN		0x01
#define	HB_COLOR_RED		0x02
#define	HB_COLOR_YELLOW		(HB_COLOR_GREEN | HB_COLOR_RED)

/* public functions */

/*
 * Initialize heartbeat LED task.
 *
 * Returns:
 *   ESP_OK          Initialization successful.
 *   ESP_ERR_NO_MEM  Cannot create heartbeat task.
 */
extern esp_err_t hb_init(void);

/*
 * Configure heartbeat LED mode and color.
 *
 * HB_MODE_OFF          LED off.
 * HB_MODE_ON           LED continuously on.
 * HB_MODE_FIFTY_FIFTY  arg1 = blinking period in milliseconds.
 * HB_MODE_TICKS        arg1 = silent period in milliseconds,
 *                      arg2 = number of flashes per burst.
 *
 * Repeated requests for the same configuration do not restart
 * the heartbeat cycle.
 *
 * Returns 0 on success or EINVAL for invalid arguments.
 */
extern int hb_mode(int, int, int, int);

#endif /* __HEARTBEAT_H */
