/*********************************************************************
 *
 * Helper functions
 *
 *********************************************************************/

#ifndef __HELPERS_H
#define __HELPERS_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/time.h>
#include <time.h>

#include "esp_timer.h"

/* constants */
#define US_PER_SECOND	1000000 /* # of microseconds per second */

/* functions */
/* Return current time with us resolution. */
extern int get_curr_hrtime(struct timeval *);

/* Return difference between current time and given time with us resolution. */
extern int get_diff_hrtime(struct timeval *, struct timeval *);

/* Compare two times with us resolution. */
extern int cmp_hrtime(struct timeval *, struct timeval *);

/* updatetimeofday() */
extern int updatetimeofday(time_t);

/*
 * Arm a timer -  time is relative to the current monotonic time.
 * Timeout is specified in microseconds.
 */
static inline void
esp_timer_set(int64_t *timer, int64_t timeout)
{
	*timer = esp_timer_get_time() + timeout;
}

/*
 * Return true if the timer has expired.
 */
static inline bool
esp_timer_expired(int64_t timer)
{
	return (esp_timer_get_time() >= timer);
}

/*
 * Return remaining time in microseconds or zero if expired.
 */
static inline int64_t
esp_timer_remaining(int64_t timer)
{
	int64_t remaining = timer - esp_timer_get_time();

	return (remaining > 0 ? remaining : 0);
}

#endif /* __HELPERS_H */

