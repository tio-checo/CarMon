/*********************************************************************
 *
 * Support for system monitoring and diagnostic.
 *
 *********************************************************************/

#include "GenericTypeDefs.h"

#ifndef MCOM_TCP_MODULE
#include "xc.h"
#include "HardwareProfile/HardwareProfile.h"
#include "peripheral/uart.h"

#include "SD-SPI.h"
#include "FSIO.h"

#endif /* MCOM_TCP_MODULE */

#include "carmon_platform.h"

#include "mon.h"
#include "utils.h"

#ifdef MCOM_TCP_MODULE
#include "tcp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif /* MCOM_TCP_MODULE */

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef DLFS_MODULE
#include "dlfs.h"
#endif

#ifdef GPS_MODULE
#include "gps.h"
#endif

#ifdef PCF8563_MODULE
#include "pcf8563.h"
#endif

#ifdef EE24_MODULE
#include "ee24.h"
#endif

#ifdef OBD_MODULE
#include "obd.h"
#endif

/* type declarations */
/* Groups menu and related handler together. */
typedef struct mon_map_st2menu {
	const char	*menu;			/* menu */
	int		(*h)(unsigned char);	/* handler */
} mon_map_st2menu_t;

/* external functions */
/* print information about memory allocation requests */
extern int print_alloc_requests(int (*printstr)());
/* global variables */
/* used to measure time spent in various functions. */
extern long pcore_gettime_time;

/* local functions */
/* Handler for main menu. */
static int mon_main_menu(unsigned char);
/* Handler for SD card menu. */
static int mon_sd_menu(unsigned char);

#ifdef DLFS_MODULE
static int mon_sd_id_menu(unsigned char);
static int mon_sd_format_menu(unsigned char);
#endif

/* state machine states */
enum mon_st_menu_t {
MON_ST_IDLE = 0,	/* machine is IDLE */
MON_ST_ENTER,		/* enter diag mode */
MON_ST_MAIN,		/* main menu */
MON_ST_SD_CARD,		/* SD card menu */
MON_ST_SD_ID,		/* upload device ID entry */
MON_ST_SD_FORMAT	/* SD card format confirmation */
} mon_st_menu;

/* prompt */
#define MON_DIAG_PROMPT "> "
/* main menu */
#ifdef MCOM_TCP_MODULE
#define MON_DIAG_MAIN_MENU \
    "------------------------\n\r" \
    "[1] SD card\n\r" \
    "[a] OBD autoscan statistics\n\r" \
    "[g] GPS\n\r" \
    "[e] Dump EEPROM\n\r" \
    "[r] Read pcf8563 registers\n\r" \
    "[0] Quit diagnostic mode\n\r" \
    "------------------------\n\r"
#else
#define MON_DIAG_MAIN_MENU \
    "------------------------\n\r" \
    "[1] SD card\n\r" \
    "[3] Read Memory\n\r" \
    "[a] OBD autoscan statistics\n\r" \
    "[g] GPS\n\r" \
    "[e] Dump EEPROM\n\r" \
    "[t] Display time of the day\n\r" \
    "[T] Set date to 04/10/2013 17:00:00\n\r" \
    "[r] Read pcf8563 registers\n\r" \
    "[p] Function profiler\n\r" \
    "[0] Quit diagnostic mode\n\r" \
    "------------------------\n\r"
#endif /* MCOM_TCP_MODULE */

/* SD card submenu */
#ifdef FAT_MODULE
#define MON_DIAG_SD_MENU \
    "------------------------\n\r" \
    "[1] Status of SD card\n\r" \
    "[2] Initialize SD card\n\r" \
    "[3] List current directory\n\r" \
    "[4] Write test file Test-file.txt\n\r" \
    "[5] Read RFID log file rfid.log\n\r" \
    "[6] Print IO statistics\n\r" \
    "[7] Clear IO statistics\n\r" \
    "[0] Back\n\r" \
    "------------------------\n\r"
#elif defined DLFS_MODULE
#define MON_DIAG_SD_MENU \
    "------------------------\n\r" \
    "[1] Status of log media\n\r" \
    "[2] List of log files\n\r" \
    "[3] Display inode table\n\r" \
    "[4] Print IO statistics\n\r" \
    "[5] Set upload device ID and restart\n\r" \
    "[C] Clear IO statistics\n\r" \
    "[9] Format SD card and restart\n\r" \
    "[0] Back\n\r" \
    "------------------------\n\r"
#else
#error "No monitor menu defined for SD card."
#endif

#ifdef DLFS_MODULE
#define	MON_DIAG_SD_FORMAT_MENU \
    "WARNING: Formatting will erase all logs on the SD card!\r\n" \
    "Type FORMAT to confirm or press Enter to cancel.\r\n"
#endif

/* Association between state, menu and handler */
static mon_map_st2menu_t mon_st2menu_map[] = {
    {"", NULL},
    {"", NULL},
    {MON_DIAG_MAIN_MENU, mon_main_menu},
    {MON_DIAG_SD_MENU, mon_sd_menu},
#ifdef DLFS_MODULE
    {"New device ID (1-64 chars, '-' to cancel)\r\n", mon_sd_id_menu},
    {MON_DIAG_SD_FORMAT_MENU, mon_sd_format_menu},
#endif
};

/* Read memory menu  - NOT USED for now*/
/*
static const char *mon_diag_memory_menu = {
    "[0] Quit\n"
    "------------------------\n"
};
*/

/* local variables */
#ifdef MCOM_TCP_MODULE
/* Preserve the first output error until diagnostic mode is restarted. */
static int mon_tx_error;
#endif

/* TRUE if running in diagnostic mode */
static _Atomic(BOOL) mon_diag_mode_enabled;
#ifndef MCOM_TCP_MODULE
/* original communication speed of diagnostic communication port */
static int mon_old_speed;
#endif
/* state of main state machine */
static int mon_st;
/* diagnostic mode */
static unsigned char mon_diag_mode;

#ifdef DLFS_MODULE
static char mon_id[DLFS_DEVICE_ID_SIZE];
static size_t mon_id_len;
static BOOL mon_id_bad;

/* SD card format confirmation. */
static size_t mon_format_pos;
static BOOL mon_format_bad;
#endif

/* private functions */

/*
 * Wait for character. If block is TRUE, blocks if the receive buffer is empty.
 */
static int
mon_getchar(unsigned char *ch, BOOL block)
{
	(void)block;

	return (tcp_getchar(ch));
}

/*
 * Send a character to the diagnostic communication port.
 * TCP waits at most one second for FIFO space, yielding the CPU.
 * Success means queued for transmission, not received by the peer.
 */
static int
mon_putchar(unsigned char ch)
{
	TickType_t start;
	int err;

	if (mon_tx_error != 0) {
		return (mon_tx_error);
	}

	start = xTaskGetTickCount();

	for (;;) {
		if (!tcp_is_connected() || tcp_session_changed()) {
			err = ENOTCONN;
			break;
		}

		err = tcp_putchar(ch, FALSE);

		/* tcp_putchar() also returns zero when disconnected. */
		if (!tcp_is_connected() || tcp_session_changed()) {
			err = ENOTCONN;
			break;
		}

		if (err == 0) {
			return (0);
		}

		if (err != EAGAIN) {
			break;
		}

		if ((TickType_t)(xTaskGetTickCount() - start) >=
		    pdMS_TO_TICKS(1000)) {
			err = ETIMEDOUT;
			break;
		}

		vTaskDelay(1);
	}

	mon_tx_error = err;
	return (err);
}

/*
 * Prints string (array of chars terminated with '\0').
 */
static int
mon_print_str(const char *str)
{
	int i, err;

	for (i = 0; str[i] != '\0'; i++) {
		err = mon_putchar(str[i]);
		if (err != 0) {
			return (err);
		}
	}

	return (0);
}

#if defined(FAT_MODULE) && !defined(MCOM_TCP_MODULE)
/*
 * Prints information about directory or file.
 */
static int
mon_print_finfo(SearchRec *rec)
{
	char s[9];
	int i;

	s[1] = s[2] = s[8] = '\0';
	mon_print_str("\n\rFilename: ");
	for (i = 0; rec->utf16LFNfound[i] != 0 &&
	    i < rec->utf16LFNfoundLength ; i++) {
		s[0] = (char)(rec->utf16LFNfound[i] & 0x7f);
		mon_print_str(s);
	}

	mon_print_str("\n\rShort filename: ");
	mon_print_str(rec->filename);
	mon_print_str("\n\rAttributes: 0x");
	uint2hex(rec->attributes, s, 1);
	mon_print_str(s);
	mon_print_str("\n\rSize: 0x");
	uint2hex(rec->filesize, s, 4);
	mon_print_str(s);
	mon_print_str("\n\rTimestamp: 0x");
	uint2hex(rec->timestamp, s, 4);
	mon_print_str(s);

	return 0;
}
#endif /* FAT_MODULE && !MCOM_TCP_MODULE */

#ifndef MCOM_TCP_MODULE
/*
 * Sets communication speed (baudrate). Returns previous value.
 */
static int
mon_set_comm_speed(int speed)
{
	int old_speed = U1BRG;

	U1BRG = (SYS_FREQ / 16 / speed - 1);

	return old_speed;
}
#endif /* MCOM_TCP_MODULE */

/*
 * Handler for main menu.
 *
 */
static int
mon_main_menu(unsigned char ch)
{
	int next_st = MON_ST_MAIN;

#ifndef MCOM_TCP_MODULE
	time_t t;
	char *tstr;
	struct tm newtm;
	struct timeval newtv;

	char str[81];
#endif /*  MCOM_TCP_MODULE */

	/* Process input */
	switch (ch) {
	/* Leave diagnostic mode */
	case '0':
		mon_print_str("Leaving diagnostic mode...");
		next_st = -1;
		break;

	/* SD card */
	case '1':
		next_st = MON_ST_SD_CARD;
		break;

#ifndef  MCOM_TCP_MODULE
	/* Read memory - for now just print content of config regs */
	case '3':
		snprintf(str, sizeof (str), "DEVCFG3:   0x%08X\n\r", DEVCFG3);
		mon_print_str(str);

		snprintf(str, sizeof (str), "DEVCFG2:   0x%08X\n\r", DEVCFG2);
		mon_print_str(str);

		snprintf(str, sizeof (str), "DEVCFG1:   0x%08X\n\r", DEVCFG1);
		mon_print_str(str);

		snprintf(str, sizeof (str), "DEVCFG0:   0x%08X\n\r", DEVCFG0);
		mon_print_str(str);

		snprintf(str, sizeof (str), "DEVID:     0x%08X\n\r", DEVID);
		mon_print_str(str);

		snprintf(str, sizeof (str), "OSCCON:    0x%08X\n\r", OSCCON);
		mon_print_str(str);

		snprintf(str, sizeof (str), "U1OTGSTAT: 0x%08X\n\r",
		    U1OTGSTAT);
		mon_print_str(str);

		snprintf(str, sizeof (str), "U1OTGCON:  0x%08X\n\r", U1OTGCON);
		mon_print_str(str);

		snprintf(str, sizeof (str), "U1PWRC:    0x%08X\n\r", U1PWRC);
		mon_print_str(str);

		snprintf(str, sizeof (str), "U1CNFG1:   0x%08X\n\r", U1CNFG1);
		mon_print_str(str);

		snprintf(str, sizeof (str), "U1CON:     0x%08X\n\r", U1CON);
		mon_print_str(str);

		break;

	/* display time of the day */
	case 't':
		t = time(NULL);
		tstr = ctime(&t);
		mon_print_str("Date: ");

		if (tstr == NULL)
			mon_print_str("<NULL>");
		else
			mon_print_str(tstr);

		mon_print_str("\n\r");
		break;

	/* Set date to 04/10/2013 17:00:00 */
	case 'T':
		newtm.tm_sec = 0;
		newtm.tm_min = 0;
		newtm.tm_hour = 17;
		newtm.tm_mday = 10;
		newtm.tm_mon = 3;
		newtm.tm_year = 113;
		newtm.tm_isdst = 0;

		t = mktime(&newtm);

		if (t == (time_t) -1) {
			mon_print_str("Failed to set the date.\n\r");
		} else {
			newtv.tv_sec = t;
			newtv.tv_usec = 0;

			if (settimeofday(&newtv, NULL) == 0)
				mon_print_str("Date set.\n\r");
			else
				mon_print_str("Failed to store "
				    "the date.\n\r");
		}

		break;
#endif /*  MCOM_TCP_MODULE */

	/* Autonomous OBD acquisition statistics. */
	case 'a':
#ifdef OBD_MODULE
		obd_print_diag_info(mon_print_str);
#else
		mon_print_str("OBD not available\r\n");
#endif
		break;

	/* GPS module. */
	case 'g':
#ifdef GPS_MODULE
		gps_print_diag_info(mon_print_str);
#else
		mon_print_str("GPS not available\r\n");
#endif
		break;

	/* EEPROM */
	case 'e':
#ifdef EE24_MODULE
		ee24_print_diag_info(mon_print_str);
#else
		mon_print_str("EEPROM not available\r\n");
#endif
		break;

#ifndef  MCOM_TCP_MODULE
	/* Function profiler. */
	case 'p':
		snprintf(str, sizeof (str), "pcore_gettime(): %ld\r\n",
		    pcore_gettime_time);
		mon_print_str(str);

		pcore_gettime_time = 0;

		break;
#endif /* MCOM_TCP_MODULE */

	case 'r':
#ifdef PCF8563_MODULE
	/* Display pcf8563 RTC registers. */
		mon_print_str("pcf8563 read values\n\r");
		pcf8563_display_read_values(mon_print_str);
#else
	/* pcf8563 RTC not available */
		mon_print_str("pcf8563 RTC not available\n\r");
#endif
		break;

#if 0
	/* Display history of memory allocation requests */
	case 'm':
		print_alloc_requests(mon_print_str);
		break;
#endif

	/* Unknown input */
	default:
		next_st = -2;
	} /* switch */

	return next_st;
}

#ifdef DLFS_MODULE
/* Display the identifier cached by DLFS. */
static void
mon_sd_print_id(void)
{
	const char *id = dlfs_get_device_id();

	mon_print_str("Device ID: ");
	mon_print_str(id != NULL ? id : "(not set or unavailable)");
	mon_print_str("\r\n");
}

/* Consume one character per call. Leave ID entry only at end of line. */
static int
mon_sd_id_menu(unsigned char ch)
{
	int err;

	if (ch != '\r' && ch != '\n') {
		/* Discard the rest of an invalid line, including menu keys. */
		if (mon_id_bad) {
			return (MON_ST_SD_ID);
		}

		if (ch == '\b' || ch == 0x7f) {
			if (mon_id_len != 0) {
				mon_id_len--;
			}
		} else if (ch < ' ' || ch > '~' ||
		    mon_id_len >= sizeof (mon_id) - 1) {
			mon_id_bad = TRUE;
		} else {
			mon_id[mon_id_len++] = ch;
		}
		return (MON_ST_SD_ID);
	}

	/* Ignore CR/LF following the menu selection. */
	if (!mon_id_bad && mon_id_len == 0) {
		return (MON_ST_SD_ID);
	}

	if (mon_print_str("\r\n") != 0) {
		return (MON_ST_SD_ID);
	}

	if (mon_id_bad) {
		mon_print_str("Invalid or too long device ID.\r\n");
		return (MON_ST_SD_CARD);
	}

	mon_id[mon_id_len] = '\0';
	if (strcmp(mon_id, "-") == 0) {
		mon_print_str("Cancelled.\r\n");
		return (MON_ST_SD_CARD);
	}

	/* DLFS validates the ID and checks the card before writing. */
	err = dlfs_set_device_id(mon_id);
	switch (err) {
	case 0:
		mon_print_str("Device ID saved. Restarting...\r\n");
		vTaskDelay(pdMS_TO_TICKS(200));
		carmon_request_restart();
		return (MON_ST_SD_ID);

	case EINVAL:
		mon_print_str("Invalid device ID or sector address.\r\n");
		break;
	case ENODEV:
		mon_print_str("SD card not mounted.\r\n");
		break;
	case EPERM:
		mon_print_str("Unsupported card layout. Write refused.\r\n");
		break;
	case EILSEQ:
		mon_print_str("Invalid DLFS checksum. Write refused.\r\n");
		break;
	default:
		mon_print_str("SD card I/O error.\r\n");
		break;
	}

	return (MON_ST_SD_CARD);
}

/*
 * Confirm SD card formatting.
 *
 * Require an exact, case-sensitive match of the confirmation
 * string followed by Enter. Discard the remainder of an invalid
 * line so that it cannot be interpreted as menu commands.
 */
static int
mon_sd_format_menu(unsigned char ch)
{
	static const char confirm[] = "FORMAT";
	char str[81];
	int err;

	if (ch != '\r' && ch != '\n') {
		if (mon_format_bad) {
			return (MON_ST_SD_FORMAT);
		}

		/* Check the next character of the confirmation string. */
		if (mon_format_pos >= sizeof (confirm) - 1 ||
		    ch != confirm[mon_format_pos]) {
			mon_format_bad = TRUE;
		} else {
			mon_format_pos++;
		}

		return (MON_ST_SD_FORMAT);
	}

	/* Only the complete confirmation string is accepted. */
	if (mon_format_bad ||
	    mon_format_pos != sizeof (confirm) - 1) {
		mon_print_str("\r\nFormatting cancelled.\r\n");
		return (MON_ST_SD_CARD);
	}

	/* Do not proceed if communication with the master failed. */
	if (mon_print_str("\r\nFormatting media, "
	    "see console for progress...") != 0) {
		return (MON_ST_SD_CARD);
	}

	/* DLFS prints progress dots on the USB console. */
	(void)fputs("Formatting SD card ", stdout);
	(void)fflush(stdout);
	/* Flush the USB Serial/JTAG FIFO without a newline. */
	(void)fsync(fileno(stdout));
	err = dlfs_format();
	(void)puts(err == 0 ? " done.\n" : " failed.\n");

	if (err != 0) {
		snprintf(str, sizeof (str),
		    "failed with err %d\r\n", err);
		mon_print_str(str);
	} else {
		mon_print_str("done.\r\n");
	}

	/*
	 * Formatting invalidates the open log and pending buffers.
	 * Restart even after an error, since some sectors may
	 * already have been erased.
	 */
	mon_print_str("Restarting...\r\n");

	/* Allow the TCP task to transmit the result. */
	vTaskDelay(pdMS_TO_TICKS(200));
	carmon_request_restart();

	return (MON_ST_SD_FORMAT);
}
#endif /* DLFS_MODULE */

/*
 * Handler for SD card submenu.
 *
 * Returns FALSE, if we should go back to the main menu,
 * otherwise returns TRUE.
 */
static int
mon_sd_menu(unsigned char ch)
{
	int next_st = MON_ST_SD_CARD;

#ifdef FAT_MODULE
	char s[9];
	char str[81];

	SearchRec rec;
	unsigned char attributes = ATTR_MASK;
	FSFILE *fh;
	int err;
#elif defined DLFS_MODULE
	int i;
	char str[81];
#endif

	switch (ch) {
	/* Go back */
	case '0':
		next_st = MON_ST_MAIN;
		break;

#ifdef FAT_MODULE
	/* print SD card status */
	case '1':
		SD_CS_TRIS = 0;
		if (MDD_SDSPI_MediaDetect())
			mon_print_str("\n\rSD card present.\n\r");
		else
			mon_print_str("\n\rSD card not present.\n\r");

		break;

	/* Initialize SD card and filesystem API */
	case '2':
		if (FSInit())
			mon_print_str("\n\rSD card initialized.\n\r");
		else
			mon_print_str("\n\rSD card initialization"
			    " failed.\n\r");

		break;

	/* Display content of current directory */
	case '3':
		rec.filename[FILE_NAME_SIZE_8P3 + 1] = '\0';

		if (FindFirst("*.*", attributes, &rec) != 0) {
			mon_print_str("\n\rDirectory is empty.\n\r");
			break;
		} else {
			mon_print_finfo(&rec);
		}

		/* Keep listing files */
		while(FindNext(&rec) == 0) {
			mon_print_finfo(&rec);
		}

		mon_print_str("\n\r\n\r");

		break;

	/* Write chunk of data to test file */
	case '4':
		/* Open file for append. */
		mon_print_str("\n\rOpening file Test-file1.txt... ");
		fh = FSfopen("Test-file1.txt", "a");
		if (fh == NULL) {
			int err = FSerror();

			uint2hex(err, s, 2);
			s[4] = '\0';

			mon_print_str("Failed. err = 0x");
			mon_print_str(s);
			mon_print_str("\n\r");
					
			break;
		} else {
			mon_print_str("Done.");
		}

		/* Write chunk of data to the file. */
		mon_print_str("\n\rWriting to file... ");
		if (FSfwrite("Hello, world\n\r", 1, 14, fh) != 14) {
			int err = FSerror();

			uint2hex(err, s, 2);
			s[4] = '\0';

			mon_print_str("Failed. err = 0x");
			mon_print_str(s);
			mon_print_str("\n\r");
		} else {
			mon_print_str("Done.");
		}

		/* And finally close the file. */
		mon_print_str("\n\rClosing the file... ");
		if (FSfclose(fh) == 0) {
			mon_print_str("Done.\n\r");
		} else {
			int err = FSerror();

			uint2hex(err, s, 2);
			s[4] = '\0';

			mon_print_str("Failed. err = 0x");
			mon_print_str(s);
			mon_print_str("\n\r");
		}

		break;

	/* Read RFID log file */
	case '5':
		/* Open file for reading. */
		mon_print_str("\n\rOpening file rfid.log... ");
		fh = FSfopen("rfid.log", "r");
		if (fh == NULL) {
			err = FSerror();

			snprintf(str, sizeof (str),
			    "Failed. err = %d\n\r", err);

			mon_print_str(str);
					
			break;
		} else {
			mon_print_str("Done.\n\r");
		}

		/* Read the file. */
		mon_print_str("Reading the file...\n\r");

		do {
			int ln;

			ln = FSfread(str, 1, sizeof (str) - 1, fh);
			str[ln] = '\0';

			err = FSerror();

			if ((err != CE_GOOD) && (err != CE_EOF)) {
				snprintf(str, sizeof (str),
				    "\n\rFailed. err = %d\n\r", err);

				mon_print_str(str);

				break;
			}

			mon_print_str(str);
		} while (err != CE_EOF);

		if (err == CE_EOF)
			mon_print_str("\n\rDone.");

		/* And finally close the file. */
		mon_print_str("\n\rClosing the file... ");
		if (FSfclose(fh) == 0) {
			mon_print_str("Done.\n\r");
		} else {
			err = FSerror();

			snprintf(str, sizeof (str),
			    "Failed. err = %d\n\r", err);

			mon_print_str(str);
		}

		break;
	/* Display IO statistics */
	case '6':
		FSkstat_display(mon_print_str);
		break;

	/* Clear IO statistics */
	case '7':
		FSkstat_clear();
		break;

#elif defined DLFS_MODULE
	/* Display status of log media. */
	case '1':
		dlfs_display_media_status(mon_print_str);
		mon_sd_print_id();
		break;

	/* Display list of log files */
	case '2':
		mon_print_str("Log records\r\n<");

		for (i = 0; carmon_media_present() &&
		    i < DLFS_GET_MAX_INODES; i++) {
			unsigned long long b;

			/*
			 * If the inode is occupied by data block, continue
			 * with the next one.
			 * As a side effect, reads inode's sector
			 * into the buffer.
			 */
			if (dlfs_inode_used_by_db(i)) {
				continue;
			}

			/*
			 * Stop once the first unused inode is found.
			 * Expects that inode's sector resides in buffer.
			 */
			if (!dlfs_inode_in_use(i)) {
				break;
			}

			snprintf(str, sizeof (str), " %d", i);
			mon_print_str(str);

			/* Display number of blocks occupied by this inode */
			b = dlfs_blocks_in_use(i);

			/* Read error */
			if (!carmon_media_present()) {
				break;
			}

			snprintf(str, sizeof (str), "(%llu)", b);
			mon_print_str(str);
		}

		/* Read error */
		if (!carmon_media_present()) {
			mon_print_str("\r\nSD card read error, aborting.");
			break;
		}

		mon_print_str(" >\r\n");

		break;

	/* Display inode table */
	case '3': {
		char buf[256];
		size_t used = 0;

		if (mon_print_str("Inode table\r\n<") != 0) {
			return (next_st);
		}

		for (i = 0; carmon_media_present() &&
		    i < DLFS_GET_MAX_INODES; i++) {
			const char *entry;
			size_t len;

			if (dlfs_inode_in_use(i)) {
				entry = "I";
			} else if (dlfs_inode_used_by_db(i)) {
				entry = "D";
			} else if (dlfs_inode_is_free(i)) {
				entry = "*";
			} else if (!carmon_media_present()) {
				break;
			} else {
				(void)snprintf(str, sizeof (str), "?%d", i);
				entry = str;
			}

			/* Keep each entry intact and reserve room for NUL. */
			len = strlen(entry);
			if (used + len >= sizeof (buf)) {
				buf[used] = '\0';
				if (mon_print_str(buf) != 0) {
					return (next_st);
				}
				used = 0;
			}

			(void)memcpy(buf + used, entry, len);
			used += len;
		}

		/* Flush the last entries, also after a read error. */
		buf[used] = '\0';
		if (used != 0 && mon_print_str(buf) != 0) {
			return (next_st);
		}

		if (!carmon_media_present()) {
			mon_print_str("\r\nSD card read error, aborting.");
			break;
		}

		mon_print_str(" >\r\n");
		break;
	}

	/* Display IO statistics */
	case '4':
		dlfs_display_kstat(mon_print_str);
		break;

	/* Enter a new device ID. */
	case '5':
		mon_sd_print_id();
		mon_id_len = 0;
		mon_id_bad = FALSE;
		next_st = MON_ST_SD_ID;
		break;

	/* Clear IO statistics */
	case 'C':
		dlfs_kstat_clear();
		break;

	/* Request confirmation before formatting the SD card. */
	case '9':
		mon_sd_print_id();
		mon_format_pos = 0;
		mon_format_bad = FALSE;
		next_st = MON_ST_SD_FORMAT;
		break;

#else
#error "No monitor menu defined for SD card."
#endif

	/* Unknown input */
	default:
		next_st = -2;
	} /* switch */

	return next_st;
}

/* public functions */

/*
 * Service routine
 */
int
mon_svc(void)
{
	unsigned char ch;
	int next;

#ifdef MCOM_TCP_MODULE
	/* Stop diagnostic mode after a failed output operation. */
	if (mon_tx_error != 0) {
		(void)mon_diag_leave();
		return (mon_tx_error);
	}
#endif

	/*
	 * Diagnostic mode just entered, display main menu
	 * and enter the main state machine.
	 */
	if (mon_st == MON_ST_ENTER) {
		mon_print_str(MON_DIAG_MAIN_MENU);
		mon_print_str(MON_DIAG_PROMPT);

		mon_st = MON_ST_MAIN;
	} 

	/* Wait for user's input. */
	if (mon_getchar(&ch, FALSE) == EAGAIN) {
		return 0;
	}

	if (mon_st != MON_ST_SD_ID && mon_st != MON_ST_SD_FORMAT) {
		if (ch == '\r' || ch == '\n') {
			return (0);
		}
		mon_print_str("\r\n");
	}

	switch (mon_st) {
	/* Machine idle. */
	case MON_ST_IDLE:
		break;

	default:
		/* Handle current menu */
		next = mon_st2menu_map[mon_st].h(ch);

		/* Do not print a prompt after each character. */
		if ((mon_st == MON_ST_SD_ID || mon_st == MON_ST_SD_FORMAT) &&
		    next == mon_st) {
			return (0);
		}

		switch (next) {
		/* Leave diagnostic menu. */
		case -1:
			mon_diag_leave();
			break;

		/* Unknown input. Display menu again. */
		case -2:
			mon_print_str(mon_st2menu_map[mon_st].menu);
			mon_print_str(MON_DIAG_PROMPT);
			break;

		/* Handle menu transitions */
		default:
			/*
			 * If menu changed, display new menu and prompt.
			 * Otherwise, display just prompt.
			 */
			if (mon_st != next) {
				mon_st = next;

				mon_print_str(mon_st2menu_map[mon_st].menu);
			}

			mon_print_str(MON_DIAG_PROMPT);

			break;
		} /* switch */

		break;
	} /* switch */

	return 0;
}

/*
 * Initialize the module.
 */
int
mon_init(void)
{
	mon_st = MON_ST_IDLE;
	mon_diag_mode_enabled = FALSE;

#ifdef MCOM_TCP_MODULE
	mon_tx_error = 0;
#endif
	return (0);
}

/*
 * Enter diagnostic mode.
 */
int
mon_diag_enter(unsigned char mode)
{
	/* Validate the input before changing the monitor state. */
	if (mode != MON_DIAG_MODE_TCP) {
		return (EINVAL);
	}

	mon_diag_mode = mode;

#ifdef MCOM_TCP_MODULE
	mon_tx_error = 0;
#endif
	mon_diag_mode_enabled = TRUE;

	/* Wake up state machine. */
	mon_st = MON_ST_ENTER;

#ifndef MCOM_TCP_MODULE
	/*
	 * If communicating over UART, set communication speed
	 * and save the original one.
	 */
	if (mode == MON_DIAG_MODE_SER)
		mon_old_speed = mon_set_comm_speed(115200);
#endif

	return (0);
}

/*
 * Leave diagnostic mode.
 */
int
mon_diag_leave(void)
{
	mon_diag_mode_enabled = FALSE;

	/* Switch state machine to idle mode. */
	mon_st = MON_ST_IDLE;

#ifndef MCOM_TCP_MODULE
	if (mon_diag_mode != MON_DIAG_MODE_SER)
		return 0;

	/*
	 * If communicating over UART, set communication speed
	 * to previous value.
	 */
	mon_set_comm_speed(mon_old_speed);
#endif

	return (0);
}

/*
 * Return TRUE if running in diagnostic mode. Otherwise return FALSE.
 */
BOOL
mon_is_diag_mode(void)
{
	return mon_diag_mode_enabled;
}

