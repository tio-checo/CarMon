/*********************************************************************
 *
 * Definitions for dambi log-structured filesystem.
 *
 *********************************************************************/

#ifndef __DLFS_H
#define __DLFS_H

#include "GenericTypeDefs.h"
#include "carmon_media.h"

#include <sys/types.h>
#include <stddef.h>

/* constants */
/*
 * Flag values accessible only to dlfs_open()
 */
#define	DLFS_O_CREAT		0x100	/* open with file create */

/* size of device block */
#define	DLFS_SECTOR_SIZE	512

/* last two bytes are dedicated to CRC */
#define	DLFS_CRC_SIZE		2

/* Max length of one contiguous data record. */
#define	DLFS_MAX_DATA_LN	506

/* Number of sectors between two subsequent inodes */
#define	DLFS_SECS_PER_INODE	(1024 * 1024 / DLFS_SECTOR_SIZE)
/* Space reserved to account for concept of fdisk partitions */
#define	DLFS_FDISK_SECTORS	DLFS_SECS_PER_INODE
/* Sector holding super-block */
#define	DLFS_SB_SECTOR		DLFS_FDISK_SECTORS
/* Start of the first inode. */
#define	DLFS_1STINODE_SECTOR	(DLFS_FDISK_SECTORS + DLFS_SECS_PER_INODE)

/* size of magic word */
#define	DLFS_MAGIC_SIZE		4
/* magic string identifying superblock */
#define	DLFS_MAGIC_SB		"DFSS"
/* magic string identifying inode */
#define	DLFS_MAGIC_INODE	"DFSI"
/* magic string identifying data block */
#define	DLFS_MAGIC_DB		"DFSD"
/* Unused data payload */
#define	DLFS_DATA_UNUSED	((unsigned long)-1)

/* Superblock version supporting upload device ID. */
#define	DLFS_SB_VERSION		1

/* Maximum device ID length including terminating NUL. */
#define	DLFS_DEVICE_ID_SIZE	65

/* number of cached sector buffers */
#define	DLFS_BUF_CACHE_SIZE	32

/* types */

/* superblock - 512 bytes in total */
typedef struct {
	char		magic[4];	/* 4b - superblock identifier */
	unsigned long	version;	/* 4b - filesystem version */
	/* 65b - ID string - used as name of upload directory */
	char		device_id[DLFS_DEVICE_ID_SIZE];
	char		dummy[437];
	unsigned short	crc;		/* 2b - checksum */
} dlfs_sb_t;

/* filesystem inode - 512 bytes in total */
typedef struct {
	char 			magic[4];	/* 4b - inode identifier */
	char			dummy1[4];	/* 4b - dummy */
	unsigned long long 	ctime;		/* 8b - creation time in UTC */
	char			dummy2[494];
	unsigned short	crc;			/* 2b - checksum */
} dlfs_inode_t;

/* file data block - 512 bytes in total */
typedef struct {
	char	magic[4];		/*   4b - dblock identifier */
	char	data[DLFS_MAX_DATA_LN];	/* 506b - data */
	unsigned short	crc;		/*   2b - checksum */
} dlfs_db_t;

_Static_assert(sizeof (dlfs_sb_t) == 512,
    "Invalid DLFS superblock size");
_Static_assert(offsetof(dlfs_sb_t, device_id) == 8,
    "Invalid DLFS device ID offset");
_Static_assert(offsetof(dlfs_sb_t, crc) == 510,
    "Invalid DLFS superblock CRC offset");
_Static_assert(sizeof (dlfs_inode_t) == 512,
    "Invalid DLFS inode size");
_Static_assert(sizeof (dlfs_db_t) == 512,
    "Invalid DLFS data block size");

_Static_assert(offsetof(dlfs_inode_t, ctime) == 8,
    "Invalid DLFS inode time offset");
_Static_assert(offsetof(dlfs_inode_t, crc) == 510,
    "Invalid DLFS inode CRC offset");

/* sector buffer - can be interpreted in several ways */
typedef union {
	char			buf[DLFS_SECTOR_SIZE];
	unsigned long		buf_ul[DLFS_SECTOR_SIZE /
					    sizeof (unsigned long)];
	dlfs_inode_t		inode;
	dlfs_db_t		db;
	dlfs_sb_t		sb;
} dlfs_sec_buf_t;

_Static_assert(sizeof (dlfs_sec_buf_t) == 512,
    "Invalid DLFS sector buffer size");

/* structure holding state of open file */
typedef struct {
	unsigned long long	sec;	/* current sector number */
	unsigned short		pos;	/* current position within sector */
	dlfs_sec_buf_t		*sbufp;	/* pointer to sector buffer */
} dlfs_file_t;

/* structure holding data block to be flushed to the media */
typedef struct {
	/*
	 * TRUE indicates that sector should be flushed to the media.
	 * Reset to FALSE once sector is written to the media.
	 */
	BOOL			dirty;
	/* Setting to TRUE writes empty sector after data one as EOF mark. */
	BOOL			write_eof_mark;
	/* Setting to TRUE update inode time stamp before inode is written. */
	BOOL			update_inode_time;
	unsigned long long	sec;	/* sector number */

	dlfs_sec_buf_t		sbuf;	/* sector buffer */
} dlfs_buf_cache_entry_t;

/* macros */
/* Calculates theoretical maximum number of inodes for mounted media. */
#define	DLFS_GET_MAX_INODES	\
    ((carmon_media_capacity() - DLFS_1STINODE_SECTOR) / DLFS_SECS_PER_INODE)

/* public functions */

/* Initialization routine. */
extern int dlfs_init(void);

/*
 * Return the device ID stored in the superblock.
 * Return NULL if the device ID is unavailable.
 */
extern const char *dlfs_get_device_id(void);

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
extern int dlfs_set_device_id(const char *);

/* Formats media; restart before using DLFS again. */
extern int dlfs_format(void);

/* Opens file. */
extern int dlfs_open(const char *, int);

/* Reads sector from physical media */
extern int dlfs_read_sector(unsigned long long, dlfs_file_t *);

/* Read consecutive raw sectors; discard destination contents on failure. */
extern int dlfs_read_sectors(unsigned long long, void *, size_t);

/* Writes data to the file. */
extern ssize_t dlfs_write(int, const void *, size_t);

/*
 * Synchronize an open log from task context, preserving write position.
 * Returns 0 on success; EBADF, ENODEV, EAGAIN or EIO on failure.
 */
extern int dlfs_sync(int);

/*
 * Returns TRUE if specified inode is in use. FALSE otherwise.
 */
extern BOOL dlfs_inode_in_use(int);

/*
 * Returns TRUE if specified inode is occupied by data block. FALSE otherwise.
 */
extern BOOL dlfs_inode_used_by_db(int);

/*
 * Returns TRUE if specified inode is free. FALSE otherwise.
 */
extern BOOL dlfs_inode_is_free(int);

/* Returns number of blocks occupied by an inode. */
extern unsigned long long dlfs_blocks_in_use(int);

/* Clear statistics. */
extern int dlfs_kstat_clear(void);

/* Displays IO statistics. */
extern void dlfs_display_kstat(int (*)(const char *));

/* Displays log media status. */
extern void dlfs_display_media_status(int (*)(const char *));

/*
 * Upper layer service that takes care of flushing current data block
 * to the media.
 */
extern void dlfs_flush_ul_svc(void);

/* Assembles kstat log record to be written to log device. */
extern char * dlfs_create_kstat_log_record(void);
#endif /* __DLFS_H */
