/*********************************************************************
 *
 * Implements dambi log-structured filesystem (DLFS).
 *
 * o Design
 *
 *   DLFS has been designed as a filesystem serving one particular
 *   purpose - to log various kind of data collected in car to
 *   block backend storage - currently represented by SD card.
 *
 *   The logging process is unattended and may run for a long time
 *   (months) before collected data are transferred from logging
 *   device to the main server.
 *   That means the logging mechanism (and thus also underlying
 *   filesystem) must be reliable and robust, so that risk of data
 *   loss is minimized. That among other things includes capability
 *   to deal with regular unplanned power outages - occurring
 *   when car ignition is turned off after engine is stopped.
 *
 *   To address that requirement (and as its name indicates)
 *   DLFS is designed as log-structured filesystem. That means
 *   data as well as metadata are written sequentially to backend
 *   storage, eliminating read-modify-write operations which
 *   (if interrupted due to power outage) may cause data or metadata
 *   corruption.
 *
 * o DLFS entities
 *
 *   superblock - Contains information about filesystem (e.g. version).
 *                Occupies one block device.
 *   inode      - Contains information about file (one continuous log
 *                record). Created each time new log record is started.
 *                Occupies one block on device.
 *   data block - Contains logged data.
 *                Occupies one block on device.
 *
 * o Implementation details
 *
 *   - dlfs_* functions which are exchanging data with backend media
 *     work in blocking mode. Thus, they should not be called from
 *     interrupt context.
 *   - The first 1 MB of the device is reserved and cleared
 *     during formatting to remove old partition tables and
 *     filesystem signatures. This prevents operating systems
 *     from mounting a previously formatted FAT volume.
 *   - Each block on device which is in-use by DLFS entity
 *     starts with 'magic word'. 'Magic word' identifies particular
 *     DLFS entity.
 *   - DLFS entities are appended with CRC checksum which is used
 *     to validate the entity.
 *   - Log record always starts at 1MB boundary - this is where
 *     inode is put, subsequently followed by data blocks.
 *     That speeds-up process of locating free slot when new log
 *     record is to be created as well as later simplifies process
 *     of assembling list of collected log records (which is equivalent
 *     of reading directory content).
 *
 *********************************************************************/

#include "GenericTypeDefs.h"

#include "dlfs.h"
#include "helpers.h"
#include "pic_core.h"
#include "utils.h"

#include "carmon_media.h"

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <errno.h>
#include <inttypes.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* constants */
#define	DLFS_FORMAT_PROGRESS_INTERVAL	1024	/* Inodes per dot */

/* macros */

/* Storage backend is independent of the original Microchip SD-SPI driver. */
/* Calculates inode position in sectors. inodes are numbered from 0. */
#define	DLFS_INODE2SEC(inode)	\
    ((inode) * DLFS_SECS_PER_INODE + DLFS_1STINODE_SECTOR)

/* No sector is currently cached. */
#define	DLFS_INVALID_SECTOR	(~0ULL)

/* Yield CPU every 100 ms to satisfy Watchdog */
#define	DLFS_FORMAT_YIELD_US	100000	/* 100 ms */

/* types */

/* local variables */

/* Statistics */
static struct dlfs_kstat_t {
	long		srn;		/* total number of sectors read */
	struct timeval	srt_min;	/* min sector read time */
	struct timeval	srt_max;	/* max sector read time */
	long		rsen;		/* read sector error counter */

	long		swn;		/* total number of sectors written */
	struct timeval	swt_min;	/* min sector write time */
	struct timeval	swt_max;	/* max sector write time */
	long		wsen;		/* write sector error counter */

	long		fln;		/* total number of dlfs_flush calls */
	long		fen;		/* number of failed dlfs_flush calls */

	long		ocn;		/* total numner of dlfs_open calls */
	long		oen;		/* total number of open errors */
	long		wcn;		/* total number of dlfs_write calls */
} dlfs_kstat;

/*
 * 'empty' media sector - all bits set to 'ones'
 * 'const' qualifier guarantees this structure resides in ROM
 */
static const char dlfs_empty_sec[DLFS_SECTOR_SIZE] =
    {[0 ... DLFS_SECTOR_SIZE - 1] = 0xff};

/* TRUE if log device present */
static BOOL dlfs_media_ready;

/* TRUE if log device mounted */
static BOOL dlfs_media_mounted;

/* Device ID obtained from the superblock during mount. */
static char dlfs_device_id[DLFS_DEVICE_ID_SIZE];

/* array of file descriptors */
static dlfs_file_t	dlfs_files[1];

/*
 * Separate read buffer and descriptor keep diagnostic reads
 * from changing the active log buffer and write position.
 */
static dlfs_sec_buf_t	dlfs_read_buf;
static dlfs_file_t	dlfs_read_file;

/*
 * Index of buffer cache lower currently being filled
 * by dlfs_write() calls.
 */
static int	dlfs_ll_write_buf_num;
/*
 * Index of buffer cache currently monitored by upper layer
 * service (taking care of flushing buffers to the media).
 */
static int	dlfs_ul_flush_buf_num;

/* Buffer cache allocated in external PSRAM. */
static dlfs_buf_cache_entry_t *dlfs_buf_cache;

/* local functions */

/*
 * Populates DLFS magic word.
 */
static void
dlfs_populate_magic(char target[DLFS_MAGIC_SIZE], const char *magic)
{
	int	i;

	for (i = 0; i < DLFS_MAGIC_SIZE; i++) {
		target[i] = magic[i];
	}
}

/*
 * Validate the CRC-CCITT stored in the last two bytes
 * of a DLFS sector, least significant byte first.
 *
 * Returns: TRUE if CRC is valid, FALSE otherwise.
 */
static BOOL
dlfs_crc_valid(void *d)
{
	unsigned char *buff = d;
	unsigned short crc;

	crc = crc_calc_array(buff, DLFS_SECTOR_SIZE - DLFS_CRC_SIZE,
	    0xffff);

	return (buff[DLFS_SECTOR_SIZE - 2] == (crc & 0xff) &&
	    buff[DLFS_SECTOR_SIZE - 1] == (crc >> 8));
}

/*
 * Validate the device ID used as an upload directory name.
 * Allow 1 to 64 alphanumeric characters, hyphens and
 * underscores. The first character must be alphanumeric.
 *
 * The superblock may contain an unterminated string.
 */
static BOOL
dlfs_device_id_valid(const char *id)
{
	size_t len;

	if (id == NULL) {
		return (FALSE);
	}

	len = strnlen(id, DLFS_DEVICE_ID_SIZE);

	if (len == 0 || len == DLFS_DEVICE_ID_SIZE) {
		return (FALSE);
	}

	if (id[0] == '-' || id[0] == '_') {
		return (FALSE);
	}

	return (strspn(id, "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789_-") == len);
}

/*
 * Return TRUE if the entire sector contains either
 * zeroes or ones.
 */
static BOOL
dlfs_sector_blank(const dlfs_sec_buf_t *buf)
{
	static const char zero_sec[DLFS_SECTOR_SIZE] = { 0 };

	return (memcmp(buf->buf, zero_sec, DLFS_SECTOR_SIZE) == 0 ||
	    memcmp(buf->buf, dlfs_empty_sec, DLFS_SECTOR_SIZE) == 0);
}

/*
 * Check whether the superblock can be safely written.
 * Legacy PIC32 cards may have an empty superblock.
 * In that case, verify the first inode instead.
 *
 * Returns: 0      - superblock may be written
 *          EPERM  - unknown or unsupported media layout
 *          EILSEQ - invalid checksum
 *          ENODEV - media not available
 *          EINVAL - invalid sector address
 *          EIO    - sector read failed
 */
static int
dlfs_check_sb_write(dlfs_sec_buf_t *buf)
{
	int err;

	/*
	 * Refuse to modify media containing a partition
	 * table, boot sector or other data in sector zero.
	 */
	err = dlfs_read_sectors(0, buf, 1);
	if (err != 0) {
		return (err);
	}

	if (!dlfs_sector_blank(buf)) {
		return (EPERM);
	}

	/* Read the existing superblock. */
	err = dlfs_read_sectors(DLFS_SB_SECTOR, buf, 1);
	if (err != 0) {
		return (err);
	}

	/*
	 * Accept a valid superblock of a supported version.
	 */
	if (memcmp(buf->sb.magic, DLFS_MAGIC_SB,
	    DLFS_MAGIC_SIZE) == 0) {
		if (buf->sb.version != DLFS_SB_VERSION) {
			return (EPERM);
		}

		if (!dlfs_crc_valid(buf)) {
			return (EILSEQ);
		}

		return (0);
	}

	/* Never overwrite an unrecognized sector. */
	if (!dlfs_sector_blank(buf)) {
		return (EPERM);
	}

	/*
	 * Legacy DLFS cards have no superblock.
	 * Verify the first inode before creating one.
	 */
	err = dlfs_read_sectors(DLFS_1STINODE_SECTOR, buf, 1);
	if (err != 0) {
		return (err);
	}

	if (memcmp(buf->inode.magic, DLFS_MAGIC_INODE,
	    DLFS_MAGIC_SIZE) != 0) {
		return (EPERM);
	}

	if (!dlfs_crc_valid(buf)) {
		return (EILSEQ);
	}

	return (0);
}

/*
 * Calculates 16bit CRC-CCITT for given sector and writes result
 * to the last two bytes.
 */
static void
dlfs_calc_crc(unsigned char *buff)
{
	unsigned short crc;

	crc = crc_calc_array(buff, DLFS_SECTOR_SIZE - DLFS_CRC_SIZE, 0xffff);

	/* LSB first */
	buff[DLFS_SECTOR_SIZE - 2] = crc & 0xff;
	buff[DLFS_SECTOR_SIZE - 1] = crc >> 8;
}

/*
 * Writes sector to media.
 *
 * Returns: 0      - sector was successfully written
 *          ENODEV - media not available
 *          EIO    - write operation failed
 */
static int
dlfs_write_sector_impl(unsigned long long secaddr, void *buff,
    BOOL calc_crc, BOOL allow_zero)
{
	struct timeval ct, dt;

	/* Media not available, do not proceed. */
	if (!dlfs_media_ready) {
		return ENODEV;
	}

	/* Calculate CRC */
	if (calc_crc) {
		dlfs_calc_crc(buff);
	}

	/*
	 * Invalidate the cached sector before modifying it on the card.
	 */
	if (dlfs_read_file.sec == secaddr) {
		dlfs_read_file.sec = DLFS_INVALID_SECTOR;
	}

	/* Capture current time for purposes of measuring statistics. */
	get_curr_hrtime(&ct);

	/* Writing to the MBR is allowed only during formatting. */
	if (!carmon_media_write_sector(secaddr, buff, allow_zero)) {
		/* Operation failed, mark backend storage as not available. */
		dlfs_media_mounted = FALSE;
		dlfs_media_ready = FALSE;

		/* Update statistics */
		dlfs_kstat.wsen++;

		return EIO;
	}

	/* Update statistics */
	dlfs_kstat.swn++;

	/* Calculate time difference. */
	get_diff_hrtime(&ct, &dt);

	/* Update min time if appropriate */
	if (cmp_hrtime(&dt, &dlfs_kstat.swt_min) == -1) {
		dlfs_kstat.swt_min = dt;
	}

	/* Update max time if appropriate */
	if (cmp_hrtime(&dt, &dlfs_kstat.swt_max) == 1) {
		dlfs_kstat.swt_max = dt;
	}

	return 0;
}

/*
 * Write a DLFS sector with MBR protection enabled.
 */
static int
dlfs_write_sector(unsigned long long secaddr, void *buff, BOOL calc_crc)
{
	return (dlfs_write_sector_impl(secaddr, buff, calc_crc, FALSE));
}

/*
 * Cleans up data block data buffer.
 */
static void
dlfs_clean_db_data(dlfs_db_t *db)
{
	memset(db->data, 0xff, sizeof (db->data));
}

/*
 * Attach media using the original PIC32 layout.
 * Legacy cards need not contain a valid superblock.
 *
 * A valid superblock provides the upload device ID.
 * Missing or invalid metadata must not prevent logging.
 *
 * Returns: 0      - media attached
 *          ENODEV - media not available
 *          EIO    - sector read failed
 *          EINVAL - media too small
 */
static int
dlfs_mount(void)
{
	dlfs_sb_t *sb;
	int err;

	dlfs_media_mounted = FALSE;

	/* Media not available, do not proceed. */
	if (!dlfs_media_ready) {
		return (ENODEV);
	}

	/* Require space for the reserved area and one complete inode slot. */
	if (carmon_media_capacity() <
	    DLFS_1STINODE_SECTOR + DLFS_SECS_PER_INODE) {
		return (EINVAL);
	}

	/* Load superblock. */
	err = dlfs_read_sector(DLFS_SB_SECTOR, &dlfs_read_file);
	if (err != 0) {
		return (err);
	}

	sb = &dlfs_read_file.sbufp->sb;

	/*
	 * Accept the device ID only if the superblock is valid.
	 * Older cards without a superblock remain usable.
	 */
	if (memcmp(sb->magic, DLFS_MAGIC_SB, DLFS_MAGIC_SIZE) == 0 &&
	    sb->version == DLFS_SB_VERSION &&
	    dlfs_crc_valid(sb) && dlfs_device_id_valid(sb->device_id)) {
		memcpy(dlfs_device_id, sb->device_id,
		    sizeof (dlfs_device_id));
	}

	dlfs_media_mounted = TRUE;

	return (0);
}

/*
 * Returns TRUE if specified block is occupied by data block;
 * FALSE otherwise.
 */
static BOOL
dlfs_block_is_db(unsigned long long sec)
{
	if (dlfs_read_sector(sec, &dlfs_read_file) != 0) {
		return FALSE;
	}

	return strncmp((char *)dlfs_read_file.sbufp->db.magic,
	    DLFS_MAGIC_DB, DLFS_MAGIC_SIZE) == 0;
}

/*
 * Returns number of the first free inode. -1 if all inodes are occupied.
 */
static int
dlfs_find_first_free_inode(void)
{
	int l, m, h;

	/*
	 * Handle corner cases when all or none inodes are available.
	 */
	if (dlfs_inode_is_free(0)) {
		return 0;
	}

	if (!dlfs_inode_is_free(DLFS_GET_MAX_INODES - 1)) {
		return -1;
	}

	/*
	 * Now we know that the first inode is occupied
	 * AND the last inode is available.
         * 
	 * Low marker points to the first inode
	 * High marker points to the last inode
	 * Middle marker points to the middle inode
	 */
	l = 0;
	h = DLFS_GET_MAX_INODES - 1;
	m = (l + h) / 2;

	/*
	 * Binary search for the free inode slot.
	 * Search until high marker points to the free inode
	 * which immediately follows the last used one.
	 */
	while (h - l > 1) {
		if (dlfs_inode_is_free(m)) {
			h = m;
		} else {
			l = m;
		}

		m = (l + h) / 2;
	}

	/*
	 * Low marker is now supposed to point to the last occupied inode
	 * and high marker to the first free inode. If that assumption
	 * is not met, then something went wrong.
	 */
	if (h - l != 1) {
		return -1;
	}

	/* Reuse the last used inode if it describes empty log. */
	if (dlfs_read_sector(DLFS_INODE2SEC(l) + 1, &dlfs_read_file) != 0) {
		return -1;
	}

	if (dlfs_read_file.sbufp->buf_ul[0] == DLFS_DATA_UNUSED) {
		return l;
	}

	/*
	 * Last used inode describes non-empty log,
	 * so return the first free inode.
	 */
	return h;
}

/*
 * Commence process of flushing current data block to the media.
 * Returns: 0     - success
 *          EBUSY - run out of free buffers
 */
static int
dlfs_flush(unsigned long long sec, BOOL write_eof_mark, BOOL update_inode_time)
{
	int fd = 0;
	int cbi = dlfs_ll_write_buf_num;
	int nbi = (cbi + 1) % DLFS_BUF_CACHE_SIZE;

	/* Update statistics. */
	dlfs_kstat.fln++;

	/*
	 * Return EBUSY if subsequent buffer is not available.
	 * That means we ran out of free buffers.
	 */
	if (dlfs_buf_cache[nbi].dirty) {
		/* Update statistics. */
		dlfs_kstat.fen++;

		return EBUSY;
	}

	/* Move to the next free sector buffer. */
	dlfs_files[fd].sbufp = &dlfs_buf_cache[nbi].sbuf;
	dlfs_ll_write_buf_num = nbi;

	dlfs_buf_cache[cbi].sec = sec;
	dlfs_buf_cache[cbi].write_eof_mark = write_eof_mark;
	dlfs_buf_cache[cbi].update_inode_time = update_inode_time;

	/* Mark current buffer 'dirty', i.e. to be flushed. */
	dlfs_buf_cache[cbi].dirty = TRUE;

	return 0; 
}

/* global functions */

/*
 * Initialization routine.
 *
 * Returns: 0      - media attached
 *          ENODEV - storage not available
 *          EIO    - sector read failed
 *          EINVAL - media too small
 *          ENOMEM - buffer cache allocation failed
 */
int
dlfs_init(void)
{
	int fd = 0;
	int i;

	/* Assume backend storage is not available. */
	dlfs_media_ready = FALSE;
	dlfs_media_mounted = FALSE;
	dlfs_device_id[0] = '\0';

	/* Initialize file descriptor. */
	dlfs_files[fd].sec = 0;
	dlfs_files[fd].pos = 0;

	/* Initialize the independent read descriptor. */
	dlfs_read_file.sec = DLFS_INVALID_SECTOR;
	dlfs_read_file.pos = 0;
	dlfs_read_file.sbufp = &dlfs_read_buf;

	/*
	 * Allocate buffer cache in external PSRAM.
	 * Reuse existing buffers if DLFS is reinitialized.
	 */
	if (dlfs_buf_cache == NULL) {
		dlfs_buf_cache = heap_caps_calloc(DLFS_BUF_CACHE_SIZE,
		    sizeof (*dlfs_buf_cache),
		    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
		if (dlfs_buf_cache == NULL) {
			return (ENOMEM);
		}
	}

	/*
	 * Initialize buffer cache framework.
	 */
	dlfs_ll_write_buf_num = 0;
	dlfs_ul_flush_buf_num = 0;
	for (i = 0; i < DLFS_BUF_CACHE_SIZE; i++) {
		dlfs_buf_cache[i].dirty = FALSE;
	}
	/* Pointer to buffer cache */
	dlfs_files[fd].sbufp = &dlfs_buf_cache[0].sbuf;

	/* Initialize structure for measuring IO statistics. */
	dlfs_kstat_clear();

	/* Initializes I/O lines connected to the media. */
	carmon_media_init();

	/*
	 * Determine if backend media is available.
	 * MDD_MediaInitialize() called as a side effect - among other things,
	 * obtains information about media size.
	 */
	if (!carmon_media_present()) {
		return ENODEV;
	}

	/* Mark backend storage as available. */
	dlfs_media_ready = TRUE;
	
	/*
	 * Make an attempt to "mount" media.
	 * As a side effect, sets dlfs_media_mounted.
	 */
	return (dlfs_mount());
}

/*
 * Return the device ID stored in the superblock.
 * Return NULL if the device ID is unavailable.
 */
const char *
dlfs_get_device_id(void)
{
	if (!dlfs_media_mounted || dlfs_device_id[0] == '\0') {
		return (NULL);
	}

	return (dlfs_device_id);
}

/*
 * Store the device ID in the superblock.
 *
 * Returns: 0      - success
 *          EINVAL - invalid device ID or sector address
 *          ENODEV - media not mounted
 *          EPERM  - unknown or unsupported media layout
 *          EILSEQ - invalid checksum
 *          EIO    - sector read or write failed
 */
int
dlfs_set_device_id(const char *id)
{
	dlfs_sec_buf_t buf;
	dlfs_sb_t *sb = &buf.sb;
	int err;

	if (!dlfs_media_mounted) {
		return (ENODEV);
	}

	if (!dlfs_device_id_valid(id)) {
		return (EINVAL);
	}

	/* Make sure the superblock can be safely written. */
	err = dlfs_check_sb_write(&buf);
	if (err != 0) {
		return (err);
	}

	/* Prepare the superblock. */
	memset(sb, 0, sizeof (*sb));
	dlfs_populate_magic(sb->magic, DLFS_MAGIC_SB);
	sb->version = DLFS_SB_VERSION;
	memcpy(sb->device_id, id, strlen(id) + 1);

	/* Calculate CRC and write the complete superblock. */
	err = dlfs_write_sector(DLFS_SB_SECTOR, sb, TRUE);
	if (err != 0) {
		return (err);
	}

	/* Update the cached ID only after a successful write. */
	memcpy(dlfs_device_id, sb->device_id,
	    sizeof (dlfs_device_id));

	return (0);
}

/*
 * Formats media.
 * Called from task context with logging and flushing stopped.
 * Restart the application before using DLFS again.
 *
 * The card is dedicated to DLFS. Clear the reserved area to
 * remove old partition tables and filesystem signatures.
 *
 * Returns: 0      - success
 *          ENODEV - storage not available
 *          EINVAL - media too small
 *          EIO    - sector write failed
 */
int
dlfs_format(void)
{
	static const unsigned char zero_sec[DLFS_SECTOR_SIZE] = { 0 };

	dlfs_sb_t sb = { 0 };
	int64_t yield_timer;
	unsigned long long i;
	int err;

	/* Media not available, do not proceed. */
	if (!dlfs_media_ready) {
		return (ENODEV);
	}

	/* Require space for at least one complete inode slot. */
	if (carmon_media_capacity() <
	    DLFS_1STINODE_SECTOR + DLFS_SECS_PER_INODE) {
		return (EINVAL);
	}

	esp_timer_set(&yield_timer, DLFS_FORMAT_YIELD_US);

	/*
	 * Clear the first 1 MB, including the MBR and any old
	 * filesystem boot sectors within the reserved area.
	 * Do not calculate CRC for these sectors.
	 */
	for (i = 0; i < DLFS_FDISK_SECTORS; i++) {
		err = dlfs_write_sector_impl(i, (void *)zero_sec, FALSE,
		    i == 0);
		if (err != 0) {
			return (err);
		}

		if (esp_timer_expired(yield_timer)) {
			vTaskDelay(1);
			esp_timer_set(&yield_timer, DLFS_FORMAT_YIELD_US);
		}
	}

	/*
	 * Discard the previous device ID before reusing inode
	 * numbers. A newly formatted card requires a new ID.
	 */
	err = dlfs_write_sector(DLFS_SB_SECTOR,
	    (void *)zero_sec, FALSE);
	if (err != 0) {
		return (err);
	}

	dlfs_device_id[0] = '\0';

	for (i = 0; i < DLFS_GET_MAX_INODES; i++) {
		unsigned long long inode_sec = DLFS_INODE2SEC(i);

		/* Erase inode slot and following data sector. */
		if (dlfs_write_sector(inode_sec, (void *)dlfs_empty_sec,
		    FALSE) != 0) {
			return (EIO);
		}

		if (dlfs_write_sector(inode_sec + 1, (void *)dlfs_empty_sec,
		    FALSE) != 0) {
			return (EIO);
		}

		/* Report progress only after both sectors are written. */
		if ((i + 1) % DLFS_FORMAT_PROGRESS_INTERVAL == 0) {
			(void)putchar('.');
			(void)fflush(stdout);
			/* Flush the USB Serial/JTAG FIFO without a newline. */
			(void)fsync(fileno(stdout));
		}

		/*
		 * Allow lower-priority tasks, including the idle task,
		 * to run during lengthy media formatting.
		 */
		if (esp_timer_expired(yield_timer)) {
			vTaskDelay(1);
			esp_timer_set(&yield_timer, DLFS_FORMAT_YIELD_US);
		}
	}

	/*
	 * Create a valid superblock with an empty device ID.
	 * Publish it only after formatting has completed.
	 */
	dlfs_populate_magic(sb.magic, DLFS_MAGIC_SB);
	sb.version = DLFS_SB_VERSION;

	return (dlfs_write_sector(DLFS_SB_SECTOR, &sb, TRUE));
}

/*
 * Opens file.
 *
 * Returns: 0      - success
 *          ENODEV - storage not available
 *          ENOSPC - media full
 *          EIO    - error encountered when reading/writing media
 */
int
dlfs_open(const char *path, int oflag)
{
	int inode;
	int fd = 0;
	unsigned long long inode_sec;

	/* Update statistics */
	dlfs_kstat.ocn++;

	/* Media not available, do not proceed. */
	if (!dlfs_media_ready) {
		/*dlfs_kstat.oen++;*/
		return ENODEV;
	}
	
	inode = dlfs_find_first_free_inode();

	/* Out of space, return. */
	if (inode == -1) {
		dlfs_kstat.oen++;
		return ENOSPC;
	}

	inode_sec = DLFS_INODE2SEC(inode);

	/* Initialize file descriptor. */
	dlfs_files[fd].sec = inode_sec + 1;
	dlfs_files[fd].pos = 0;

	/* Clean up data buffer. */
	dlfs_clean_db_data(&dlfs_files[fd].sbufp->db);

	/* Create new 'inode' and write it to the media. */
	/* Populate magic word. */
	dlfs_populate_magic(dlfs_files[fd].sbufp->inode.magic,
	    DLFS_MAGIC_INODE);

	/*
	 * Flush the inode sector to the media.
	 * Write EOF mark.
	 * Update inode time.
	 */
	return dlfs_flush(inode_sec, TRUE, TRUE);
}

/*
 * Reads sector from media.
 *
 * Returns: 0      - success
 *          ENODEV - media not available
 *          EIO    - read operation failed
 */
int
dlfs_read_sector(unsigned long long secaddr, dlfs_file_t *df)
{
	struct timeval ct, dt;

	/* Media not available, do not proceed. */
	if (!dlfs_media_ready) {
		return ENODEV;
	}

	/* Sector already cached in buffer, no need to read it again. */
	if (df->sec == secaddr) {
		return 0;
	}

	/* Capture current time for purposes of measuring statistics. */
	get_curr_hrtime(&ct);

	if (!carmon_media_read_sector(secaddr, (BYTE *)(df->sbufp->buf))) {
		/* Operation failed, mark backend storage as not available. */
		dlfs_media_mounted = FALSE;
		dlfs_media_ready = FALSE;

		/* Update statistics */
		dlfs_kstat.rsen++;

		return EIO;
	}

	/* Sector successfully read to buffer, update its descriptor. */
	df->sec = secaddr;
	df->pos = 0;

	/* Update statistics */
	dlfs_kstat.srn++;

	/* Calculate time difference. */
	get_diff_hrtime(&ct, &dt);

	/* Update min time if appropriate */
	if (cmp_hrtime(&dt, &dlfs_kstat.srt_min) == -1) {
		dlfs_kstat.srt_min = dt;
	}

	/* Update max time if appropriate */
	if (cmp_hrtime(&dt, &dlfs_kstat.srt_max) == 1) {
		dlfs_kstat.srt_max = dt;
	}

	return 0;
}

/*
 * Read consecutive raw sectors without using a file-descriptor cache.
 * Calls are serialized in port_task(); the destination may be in PSRAM.
 * Count sectors read and measure the complete multi-block transaction.
 *
 * Returns: 0 - success, ENODEV - media unavailable,
 *          EINVAL - invalid buffer/count/range, EIO - read failed.
 * The destination must be discarded on failure.
 */
int
dlfs_read_sectors(unsigned long long secaddr, void *data, size_t count)
{
	struct timeval ct, dt;
	uint64_t capacity;

	if (!dlfs_media_ready) {
		return (ENODEV);
	}
	capacity = carmon_media_capacity();
	if (data == NULL || count == 0 ||
	    count > SIZE_MAX / DLFS_SECTOR_SIZE ||
	    secaddr >= capacity || count > capacity - secaddr) {
		return (EINVAL);
	}

	get_curr_hrtime(&ct);
	if (!carmon_media_read_sectors(secaddr, data, count)) {
		dlfs_media_mounted = FALSE;
		dlfs_media_ready = FALSE;
		dlfs_kstat.rsen++;
		return (EIO);
	}

	dlfs_kstat.srn += count;
	get_diff_hrtime(&ct, &dt);
	if (cmp_hrtime(&dt, &dlfs_kstat.srt_min) == -1) {
		dlfs_kstat.srt_min = dt;
	}
	if (cmp_hrtime(&dt, &dlfs_kstat.srt_max) == 1) {
		dlfs_kstat.srt_max = dt;
	}

	return (0);
}

/*
 * Append data to the cache. port_task() serializes writes and
 * flushes pending sectors to the SD card.
 *
 * Returns: number of bytes successfully written.
 */
ssize_t
dlfs_write(int fildes, const void *buf, size_t nbyte)
{
	int fd = 0;
	int pos = dlfs_files[fd].pos;
	size_t written = 0;

	/* Update statistics */
	dlfs_kstat.wcn++;

	/* Media not available, do not proceed. */
	if (!dlfs_media_ready) {
		return 0;
	}

	/*
	 * We do not currently support records which
	 * do not fit into one sector.
	 */
	if (nbyte > DLFS_MAX_DATA_LN) {
		return 0;
	}

	/*
	 * Check if there is enough space in currenty processed sector.
	 * If not, then write as much bytes as possible to the current sector,
	 * flush it to the media and write the remaining portion of log record
	 * to the new sector.
	 */
	if (pos + nbyte > DLFS_MAX_DATA_LN) {
		/* Populate magic word. */
		dlfs_populate_magic(dlfs_files[fd].sbufp->db.magic,
		    DLFS_MAGIC_DB);

		/*
		 * Write as much as possible of the log record to the
 		 * current sector.
		 */
		written = DLFS_MAX_DATA_LN - pos;

		if (written > 0) {
			nbyte -= written;
			memcpy(dlfs_files[fd].sbufp->db.data + pos, buf,
			    written);
		}

		/*
		 * Flush the current sector to the media.
		 * Write 'EOF mark' sector as well.
		 * Do not update inode time.
		 * If flush operation fails, then do not write anything.
		 */
		if (dlfs_flush(dlfs_files[fd].sec, TRUE, FALSE) != 0) {
			return 0;
		}

		/* Start populating the next sector. */
		dlfs_files[fd].sec++;
		pos = dlfs_files[fd].pos = 0;
	}

	/* Copy rest of the data to the buffer. */
	memcpy(dlfs_files[fd].sbufp->db.data + pos, buf + written, nbyte);
	written += nbyte;

	/* Update index. */
	dlfs_files[fd].pos += nbyte;

	/*
	 * Write 'end of record' mark after the last written character.
	 * But only if there is a space for it.
	 */
	if (dlfs_files[fd].pos < DLFS_MAX_DATA_LN) {
		dlfs_files[fd].sbufp->db.data[dlfs_files[fd].pos] = 0xff;
	}
	
	return written;
}

/*
 * Synchronize an open log with the media.
 * Called from task context with other DLFS operations serialized.
 * Keep the partial buffer and write position for subsequent writes.
 *
 * Returns:
 *   0       Pending data successfully written.
 *   EBADF   Unsupported descriptor or no log opened.
 *   ENODEV  Storage not available.
 *   EAGAIN  System time has not been initialized.
 *   EIO     A sector write failed.
 */
int
dlfs_sync(int fildes)
{
	dlfs_file_t *df;
	int err;

	if (fildes != 0) {
		return (EBADF);
	}

	if (!dlfs_media_ready) {
		return (ENODEV);
	}

	df = &dlfs_files[fildes];
	if (df->sec < DLFS_1STINODE_SECTOR + 1) {
		return (EBADF);
	}

	/* Wait until the system clock has been initialized. */
	if (!pcore_time_valid()) {
		return (EAGAIN);
	}

	/*
	 * Flush queued sectors first. Their EOF markers must not
	 * overwrite the partial sector written below.
	 */
	while (dlfs_buf_cache[dlfs_ul_flush_buf_num].dirty) {
		dlfs_flush_ul_svc();

		if (!dlfs_media_ready) {
			return (EIO);
		}
	}

	/* No data in the current buffer. */
	if (df->pos == 0) {
		return (0);
	}

	dlfs_populate_magic(df->sbufp->db.magic, DLFS_MAGIC_DB);

	/* Mark the unused part of the last data block. */
	if (df->pos < DLFS_MAX_DATA_LN) {
		memset(df->sbufp->db.data + df->pos, 0xff,
		    DLFS_MAX_DATA_LN - df->pos);
	}

	/* Terminate the log before committing its last data block. */
	err = dlfs_write_sector(df->sec + 1,
	    (void *)dlfs_empty_sec, FALSE);
	if (err != 0) {
		return (err);
	}

	return (dlfs_write_sector(df->sec, df->sbufp->buf, TRUE));
}

/*
 * Upper layer service that takes care of flushing current data block
 * to the media.
 */
void
dlfs_flush_ul_svc(void)
{
	int cbi;

	/* Wait until both storage and system clock have been initialized. */
	if (!dlfs_media_ready || !pcore_time_valid()) {
		return;
	}

	cbi = dlfs_ul_flush_buf_num;

	/* Return if no sector is waiting to be written. */
	if (!dlfs_buf_cache[cbi].dirty) {
		return;
	}
	
	/* Write EOF mark if required. */
	if (dlfs_buf_cache[cbi].write_eof_mark) {
		dlfs_write_sector(dlfs_buf_cache[cbi].sec + 1,
		    (void *)dlfs_empty_sec, FALSE);
	}

	/* Update inode time if desired. */
	if (dlfs_buf_cache[cbi].update_inode_time) {
		dlfs_buf_cache[cbi].sbuf.inode.ctime =
		    (unsigned long long)time(NULL);
	}

	/* Now write data. */
	dlfs_write_sector(dlfs_buf_cache[cbi].sec, dlfs_buf_cache[cbi].sbuf.buf,
	    TRUE);

	/* Monitor next cache entry. */
	dlfs_ul_flush_buf_num = (cbi + 1) % DLFS_BUF_CACHE_SIZE;

	/* Release this cache entry for reuse. */
	dlfs_buf_cache[cbi].dirty = FALSE;
}

/*
 * Returns TRUE if specified inode slot is indeed occupied by inode
 * (it could be also used by data block); FALSE otherwise.
 */
BOOL
dlfs_inode_in_use(int in)
{
	/* Read sector which can hold an inode. */
	if (dlfs_read_sector(DLFS_INODE2SEC(in), &dlfs_read_file) != 0) {
		return FALSE;
	}

	return strncmp((char *)dlfs_read_file.sbufp->inode.magic,
	    DLFS_MAGIC_INODE, DLFS_MAGIC_SIZE) == 0;
}

/*
 * Returns TRUE if specified inode is occupied by data block. FALSE otherwise.
 */
BOOL
dlfs_inode_used_by_db(int in)
{
	return dlfs_block_is_db(DLFS_INODE2SEC(in));
}

/*
 * Returns TRUE if specified inode is free. FALSE otherwise.
 */
BOOL
dlfs_inode_is_free(int in)
{
	if (dlfs_read_sector(DLFS_INODE2SEC(in), &dlfs_read_file) != 0) {
		return FALSE;
	}

	return dlfs_read_file.sbufp->buf_ul[0] == DLFS_DATA_UNUSED;
}

/*
 * Returns number of sectors occupied by an inode.
 */
unsigned long long
dlfs_blocks_in_use(int in)
{
	unsigned long long in_use, l, i;
	BOOL is_db;
	int curr_inode;

	in_use = 0;

	/*
	 * First find number of subsequent inode slots which are
	 * occupied by data blocks.
	 */
	for (curr_inode = in + 1, is_db = TRUE; is_db; curr_inode++) {
		if ((is_db = dlfs_inode_used_by_db(curr_inode))) {
			in_use += DLFS_SECS_PER_INODE;
			/*
			 * The first block of the first inode slot
			 * is occupied by inode itself, subtract it.
			 */
			if (curr_inode == in + 1) {
				in_use--;
			}
		}
	}

	/* Now calculate number of data blocks occupied by last inode slot. */
	curr_inode -= 2;

	/*
	 * We can't use binary search, since the inode slot may contain
	 * data blocks from deleted log record, so we basically
	 * have to sequentially search for EOF mark.
	 */
	l = DLFS_INODE2SEC(curr_inode);
	/*
	 * The first block of the first inode slot is occupied by inode record,
	 * skip it.
	 */
	for (is_db = TRUE, i = curr_inode == in ? 1 : 0;
	    is_db && (i < DLFS_SECS_PER_INODE); i++) {
		if (dlfs_block_is_db(l + i)) {
			in_use++;
		} else {
			is_db = FALSE;
		}
	}

	return in_use;
}

/*
 * Clear statistics.
 */
int
dlfs_kstat_clear(void)
{
	dlfs_kstat.srn = dlfs_kstat.swn = 0;
	dlfs_kstat.rsen = dlfs_kstat.wsen = 0;

	dlfs_kstat.srt_min.tv_sec = dlfs_kstat.swt_min.tv_sec = 1000;
	dlfs_kstat.srt_min.tv_usec = dlfs_kstat.swt_min.tv_usec = 0;
	dlfs_kstat.srt_max.tv_sec = dlfs_kstat.swt_max.tv_sec = 0;
	dlfs_kstat.srt_max.tv_usec = dlfs_kstat.swt_max.tv_usec = 0;

	dlfs_kstat.fln = dlfs_kstat.fen = 0;
	dlfs_kstat.wcn = 0;

	return 0;
}

/*
 * Displays status of log device.
 */
void
dlfs_display_media_status(int (*print_str)(const char *))
{
	char s[81];

	/* header */
	print_str("-------------------------------------\n\r");

	/* Media status. */
	snprintf(s, sizeof (s),
	    "Media: %s\n\r", dlfs_media_ready ? "present" : "not present");
	print_str(s);

	/* Status of dlfs filesystem. */
	snprintf(s, sizeof (s),
	    "dlfs: %s\n\r", dlfs_media_mounted ? "mounted" : "not mounted");
	print_str(s);

	/* footer */
	print_str("-------------------------------------\n\r");
}

/*
 * Displays IO statistics.
 */
void
dlfs_display_kstat(int (*print_str)(const char *))
{
	char s[81];
	long fep;

	/* header */
	print_str("-------------------------------------\n\r");

	/* Read statistics. */
	snprintf(s, sizeof (s), "sectors read: %ld\n\r", dlfs_kstat.srn);
	print_str(s);

	snprintf(s, sizeof (s), "read errors: %ld\n\r", dlfs_kstat.rsen);
	print_str(s);

	snprintf(s, sizeof (s), "ior min time: %" PRIdMAX ".%03ld[ms]\n\r",
	    (intmax_t)(dlfs_kstat.srt_min.tv_sec * 1000 +
	    dlfs_kstat.srt_min.tv_usec / 1000),
	    dlfs_kstat.srt_min.tv_usec % 1000);
	print_str(s);

	snprintf(s, sizeof (s), "ior max time: %" PRIdMAX ".%03ld[ms]\n\r\n\r",
	    (intmax_t)(dlfs_kstat.srt_max.tv_sec * 1000 +
	    dlfs_kstat.srt_max.tv_usec / 1000),
	    dlfs_kstat.srt_max.tv_usec % 1000);
	print_str(s);

	/* Write statistics. */
	snprintf(s, sizeof (s), "flush calls: %ld\n\r", dlfs_kstat.fln);
	print_str(s);

	if (dlfs_kstat.fln != 0) {
		fep = (1000L * dlfs_kstat.fen) / dlfs_kstat.fln;
	} else {
		fep = 0;
	}
	snprintf(s, sizeof (s), "flush errors: %ld (%ld.%ld%%)\n\r",
	    dlfs_kstat.fen, fep / 10L, fep % 10L);
	print_str(s);
	
	snprintf(s, sizeof (s), "open calls: %ld\n\r", dlfs_kstat.ocn);
	print_str(s);
	snprintf(s, sizeof (s), "open errors: %ld\n\r", dlfs_kstat.oen);
	print_str(s);

	snprintf(s, sizeof (s), "write calls: %ld\n\r", dlfs_kstat.wcn);
	print_str(s);
	
	snprintf(s, sizeof (s), "sectors written: %ld\n\r", dlfs_kstat.swn);
	print_str(s);

	snprintf(s, sizeof (s), "write errors: %ld\n\r", dlfs_kstat.wsen);
	print_str(s);

	snprintf(s, sizeof (s), "iow min time: %" PRIdMAX ".%03ld[ms]\n\r",
	    (intmax_t)(dlfs_kstat.swt_min.tv_sec * 1000 +
	    dlfs_kstat.swt_min.tv_usec / 1000),
	    dlfs_kstat.swt_min.tv_usec % 1000);
	print_str(s);

	snprintf(s, sizeof (s), "iow max time: %" PRIdMAX ".%03ld[ms]\n\r",
	    (intmax_t)(dlfs_kstat.swt_max.tv_sec * 1000 +
	    dlfs_kstat.swt_max.tv_usec / 1000),
	    dlfs_kstat.swt_max.tv_usec % 1000);
	print_str(s);

	/* footer */
	print_str("-------------------------------------\n\r");
}

/*
 * Assembles kstat log record to be written to the log device.
 * Log record is null-terminated string in form of
 *   <version>,<fen>,<rsen>,<wsen>,<srt_max>,<swt_max>
 */
char *
dlfs_create_kstat_log_record(void)
{
	/* Each kstat value can occupy up to 9 positions in the record. */
	static char dlfs_log_record[9 * 5 + 2 + 1];

	int pos;
	unsigned long t;

	pos = 0;

	/* version */
	dlfs_log_record[pos++] = '1';
	dlfs_log_record[pos++] = ',';

	/* fen */
	pos += ulong2hexwolz(dlfs_kstat.fen, dlfs_log_record + pos);
	dlfs_log_record[pos++] = ',';

	/* rsen */
	pos += ulong2hexwolz(dlfs_kstat.rsen, dlfs_log_record + pos);
	dlfs_log_record[pos++] = ',';

	/* wsen */
	pos += ulong2hexwolz(dlfs_kstat.wsen, dlfs_log_record + pos);
	dlfs_log_record[pos++] = ',';

	/* srt_max in [ms] */
	t = dlfs_kstat.srt_max.tv_usec / 1000;
	if (dlfs_kstat.srt_max.tv_sec != 0) {
		t += dlfs_kstat.srt_max.tv_sec * 1000;
	}
	pos += ulong2hexwolz(t, dlfs_log_record + pos);
	dlfs_log_record[pos++] = ',';

	/* swt_max in [ms] */
	t = dlfs_kstat.swt_max.tv_usec / 1000;
	if (dlfs_kstat.swt_max.tv_sec != 0) {
		t += dlfs_kstat.swt_max.tv_sec * 1000;
	}
	pos += ulong2hexwolz(t, dlfs_log_record + pos);

	dlfs_log_record[pos] = '\0';

	/* clear srt_max and swt_max to let them capture new max value */
	dlfs_kstat.srt_max.tv_sec = dlfs_kstat.srt_max.tv_usec = 0;
	dlfs_kstat.swt_max.tv_sec = dlfs_kstat.swt_max.tv_usec = 0;

	return dlfs_log_record;
}
