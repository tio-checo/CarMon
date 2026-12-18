/*********************************************************************
 *
 * Implements GPS service
 *
 * Communicates with L80 Quectel GPS module via K-line.
 * Receives data in NMEA0183 format and logs them to the log device.
 *
 * Format of NMEA0183 sentence:
 *
 * $<nmea sentence>*<checksum>CRLF
 *
 * where <checksum> is calculated as XOR of ASCII codes
 * of characters enclosed between '$' and '*'.
 *
 *********************************************************************/


#include "carmon.h"
#include "carmon_platform.h"
#include "pic_core.h"
#include "utils.h"
#include "gps.h"
#include "pcf8563.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "esp_log.h"

/* local constants */
/* NMEA1083 definitions */
#define	GPS_NMEA_SOF		'$'	/* NMEA 'start of frame' */
#define	GPS_NMEA_CHSUM		'*'	/* NMEA 'start of checksum' */
#define	GPS_NMEA_EOF		'\r'	/* NMEA 'end of frame' */
#define	GPS_NMEA_FIELD_SEP	','	/* NMEA field separator */
#define	GPS_NMEA_GGA		"GPGGA"	/* GGA sentence signature */
#define	GPS_NMEA_GSA		"GPGSA"	/* GSA sentence signature */
#define	GPS_NMEA_RMC		"GPRMC"	/* RMC sentence signature */

/* states of the main state machine */
#define	GPS_ST_WAIT4SOF		0	/* waits for NMEA SOF */
#define	GPS_ST_SENTENCE		1	/* receives NMEA sentence */

/* local variables */
/* State of GPS state machine. */
static int gps_st;

/* Status of GPS device. */
static int gps_status;

/* Course - obtained from RMC sentence. */
static int gps_course;

/* Set to TRUE once HW clock has been synced with GPS. */
static BOOL gps_rtc_updated;

/* Number of checksum errors. */
static unsigned long gps_chsum_err;

/*
 * Buffer holding received NMEA sentence.
 * Per NMEA standard, the sentence should not be longer
 * then 80 characters exluding terminating <CR><LF>.
 * Add a little bit more to be on a safe side.
 */
static char gps_nmea_buf[100];

/* local functions */

/*
 * Returns TRUE if given buffer holds specified NMEA sentence;
 * FALSE otherwise.
 */
static BOOL
gps_is_nmea_sentence(const char *s)
{
	size_t l = strlen(s);

	/* start of frame is not subject of comparison */
	return (strncmp(gps_nmea_buf + 1, s, l) == 0);
}

/*
 * Returns pointer to the specified field within
 * provided NMEA sentence;
 * NULL if the field is not present or is empty.
 */
static char *
gps_get_nmea_field(char *s, int n)
{
	int i;

	/* Seek for n-th field in the sentence. */
	for (i = 0; i < n && s != NULL; i++) {
		char *curr_pos = s;

		s = strchr(curr_pos, GPS_NMEA_FIELD_SEP);

		/* Move to the field content. */
		if (s != NULL) {
			s++;
		}
	}

	/*
	 * Return NULL if given sentence does not contain
	 * n-th field or n-th field is empty.
	 */
	if (s == NULL ||
	    s[0] == GPS_NMEA_FIELD_SEP ||
	    s[0] == GPS_NMEA_CHSUM ||
	    s[0] == '\0') {
		return NULL;
	}

	return s;
}

/*
 * If system clock has not been initialized yet,
 * update it from the first valid RMC record.
 * Synchronize the external RTC independently of the system clock.
 */
static void
gps_update_rtc(char *s)
{
	char *t = gps_get_nmea_field(s, 1);
	char *sts = gps_get_nmea_field(s, 2);
	char *d = gps_get_nmea_field(s, 9);
	struct tm utc = { 0 }, check;
	struct timeval tv = { 0 };
	char *p;
	long scale;

	/* Initialize RTC only once */
	if (gps_rtc_updated && pcore_time_valid()) {
		return;
	}

	if (sts == NULL || sts[0] != 'A' || sts[1] != ',' ||
	    t == NULL || d == NULL || strspn(t, "0123456789") != 6 ||
	    strspn(d, "0123456789") != 6 ||
	    (d[6] != ',' && d[6] != '*')) {
		return;
	}

	/* Convert the optional fractional seconds to microseconds. */
	p = t + 6;
	if (*p == '.') {
		p++;
		if (*p < '0' || *p > '9')
			return;

		scale = 100000;
		while (*p >= '0' && *p <= '9') {
			tv.tv_usec += (*p++ - '0') * scale;
			scale /= 10;
		}
	}
	if (*p != ',') {
		return;
	}

	/* RMC supplies DDMMYY and HHMMSS in UTC. */
	utc.tm_year = 100 + (int)dec2ulong(d + 4, 2);
	utc.tm_mon = (int)dec2ulong(d + 2, 2) - 1;
	utc.tm_mday = dec2ulong(d, 2);
	utc.tm_hour = dec2ulong(t, 2);
	utc.tm_min = dec2ulong(t + 2, 2);
	utc.tm_sec = dec2ulong(t + 4, 2);

	/*
	 * TZ is UTC0. Reject dates normalized by mktime()
	 * and dates before January 1, 2024.
	 */
	check = utc;
	tv.tv_sec = mktime(&check);
	if (tv.tv_sec < 1704067200LL || check.tm_year != utc.tm_year ||
	    check.tm_mon != utc.tm_mon || check.tm_mday != utc.tm_mday ||
	    check.tm_hour != utc.tm_hour || check.tm_min != utc.tm_min ||
	    check.tm_sec != utc.tm_sec) {
		return;
	}

	/* Initialize the system clock only once. */
	if (!pcore_time_valid() && pcore_time_set_initial(&tv) == 0) {
		ESP_LOGI("gps", "System time initialized from GPS (UTC)");
	}

	/* Synchronize the external RTC once after power-up. */
	if (!gps_rtc_updated && pcf8563_settime(&check) == 0) {
		gps_rtc_updated = TRUE;
	}
}

/*
 * GPS receive service routine
 */
static void
gps_rx_svc(unsigned char ch)
{
	/* Index in NMEA sentence buffer */
	static int i;

	BOOL is_gga, is_rmc, is_gsa;
	int chsum;

	switch (gps_st) {
	/* Wait for SOF */
	case GPS_ST_WAIT4SOF:
		if (ch != GPS_NMEA_SOF) {
			break;
		}

		/* SOF received, prepare sentence buffer. */
		gps_nmea_buf[0] = GPS_NMEA_SOF;
		i = 1;

		gps_st = GPS_ST_SENTENCE;

		break;

	/* Receives NMEA sentence. */
	case GPS_ST_SENTENCE:
		/*
		 * '\n' received in the middle of the sentence means
		 * that we have lost connection with the GPS BT module.
		 * Drop the ball in such case and wait for the new
		 * sentence which is to be received once the connection
		 * is established again.
		 */
		if (ch == '\n') {
			gps_st = GPS_ST_WAIT4SOF;

			break;
		}

		/*
		 * SOF received, start from scratch.
		 * Not likely, but also not impossible.
		 */
		if (ch == GPS_NMEA_SOF) {
			gps_nmea_buf[0] = GPS_NMEA_SOF;
			i = 1;

			break;
		}

		/*
		 * Received character is not an EOF mark,
		 * so it is part of a sentence. Store it to the buffer.
		 * If buffer is already full, then discard the character,
		 * but continue to receive the sentence.
		 * Last position in the buffer is reserved for NULL
		 * terminator.
		 */
		if (ch != GPS_NMEA_EOF) {
			if (i >= sizeof(gps_nmea_buf) - 1) {
				break;
			}

			gps_nmea_buf[i++] = ch;
			break;
		}

		/*
		 * Sentence complete.
		 * Verify that at least some data
		 * and check sum have been received.
		 */
		if (i < 4) {
			gps_st = GPS_ST_WAIT4SOF;

			break;
		}

		/*
		 * Calculate and verify check sum.
		 * If check sum is not present, discard the sentence.
		 */
		if (gps_nmea_buf[i - 3] != GPS_NMEA_CHSUM) {
			gps_st = GPS_ST_WAIT4SOF;

			break;
		}

		/* Extract check sum. */
		chsum = hex2ulong(gps_nmea_buf + i - 2, 2);

	 	/* Make sure string is null-terminated. */
		gps_nmea_buf[i] = '\0';

		/*
		 * Calculate the checksum and XOR it with expected value.
		 * Result of such operation should be zero.
		 * Skip start of frame.
		 */
		for (i = 1; gps_nmea_buf[i] != GPS_NMEA_CHSUM; i++) {
			chsum ^= gps_nmea_buf[i];
		}

		if (chsum != 0) {
			/* Increment error counter. */
			gps_chsum_err++;

			gps_st = GPS_ST_WAIT4SOF;

			break;
		}

		/*
		 * Checksum indicator received, sentence is complete.
		 * 'GPGGA', 'GPGSA' and 'GPRMC' sentences are logged,
		 * others are currently discarded.
		 */
		is_gga = gps_is_nmea_sentence(GPS_NMEA_GGA);
		is_gsa = gps_is_nmea_sentence(GPS_NMEA_GSA);
		is_rmc = gps_is_nmea_sentence(GPS_NMEA_RMC);
		if (is_gga || is_gsa || is_rmc) {
			cm_gps_callback(gps_nmea_buf);
		}

		/*
		 * GGA sentence:
		 * $GPGGA,<time>,<lat1>,<lat2>,<long1>,<long2>,<status>,...
		 * Determine status of GPS device.
		 */
		if (is_gga) {
			char *pos = gps_get_nmea_field(gps_nmea_buf, 6);

			/* Field containing status was found. */
			if (pos != NULL) {
				gps_status = pos[0] - '0';
			}
		}

		/*
		 * RMC sentence.
		 * $GPRMC,<HHMMSS>,<sts>,<lat1>,<lat2>,<long1>,<long2>,<speed>,
		 *        <track angle>,<DDMMYY>,<mag var>
		 *  - synchronize HW clock from GPS
		 *  - extract course
		 */
		if (is_rmc) {
			char *course;

			course = gps_get_nmea_field(gps_nmea_buf, 8);
			if (course != NULL) {
				gps_course = dec2ulong(course, 3);
			}

			gps_update_rtc(gps_nmea_buf);
		}

		/* Wait for another NMEA sentence. */
		gps_st = GPS_ST_WAIT4SOF;

		break;
	} /* switch */
}

/*
 * Receives character from K-line UART.
 * Return 0 if character has been received; EAGAIN otherwise.
 */
static int
gps_getchar_uart(unsigned char *ch)
{
    return gps_uart_read(ch);
}

/* global functions */

/*
 * Main service routine.
 *
 * Receives NMEA sentences from GPS and logs them to the log device.
 */
void
gps_main_svc(void)
{
	unsigned char ch;

	/*
	 * If there is a character from GPS module available,
	 * let receive service routine process it.
	 * Dry out HW receive buffer.
	 * GPS is connected via K-line.
	 */
	while (gps_getchar_uart(&ch) == 0) {
		gps_rx_svc(ch);
	}
}

/* Main initialization routine. */
int
gps_init(void)
{
    int err = gps_uart_init();
    if (err != 0) return err;

	/* Initialize GPS state machine. */
	gps_st = GPS_ST_WAIT4SOF;

	/* GPS not synced yet. */
	gps_status = 0;

	/* HW clock not synced yet. */
	gps_rtc_updated = FALSE;

	/* Clear check sum error counter. */
	gps_chsum_err = 0;

	return 0;
}

/* Returns TRUE if GPS device is synced; FALSE otherwise. */
int
gps_get_status(void)
{
	return gps_status;
}

/* Returns current course - obtained from RMC sentence. */
char
gps_get_course(void)
{
	static const char course_str[] =
	   {'S', 's', 'V', 'v', 'J', 'j', 'Z', 'z', 'S'};

	int i = (gps_course * 2 + 45) / 90;

	if (i < 0 || i > 8) {
		return 'u';
	}

	return course_str[i];
}

/*
 * Prints diagnostic information. 
 */
void
gps_print_diag_info(int (*print_str)(const char *))
{
	char s[sizeof(gps_nmea_buf) + 16];

	/* header */
	print_str("-------------------------------------\r\n");

	/* Number of checksum errors. */
	snprintf(s, sizeof(s), "Chsum errors: %lu\r\n", gps_chsum_err);
	print_str(s);
	
	/* GPS status */
	snprintf(s, sizeof(s), "GGA fix quality: %d\r\n", gps_status);
	print_str(s);

	/* HW clock synced with GPS? */
	snprintf(s, sizeof(s), "HW clock synced: %s\r\n",
	    gps_rtc_updated ? "Yes" : "No");
	print_str(s);

	/* Last received sentence - might be incomplete. */
	snprintf(s, sizeof(s), "s: %s\r\n", gps_nmea_buf);
	print_str(s);

	/* footer */
	print_str("-------------------------------------\n\r");	
}

/*
 * Suspends the module.
 */
int
gps_suspend(void)
{
    return gps_uart_suspend();
}

