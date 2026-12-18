/*********************************************************************
 *
 * Initialization of the system clock from NTP.
 *
 *********************************************************************/

#ifndef __NTP_H
#define __NTP_H

/*
 * Initialize the system clock from NTP if still unset.
 * Called periodically from port_task().
 */
extern void ntp_svc(void);

#endif /* __NTP_H */
