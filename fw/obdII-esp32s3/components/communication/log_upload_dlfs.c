/*
 * Read committed DLFS data from port_task() for the HTTPS uploader.
 */

#include "log_upload.h"
#include "sdkconfig.h"

#ifdef CONFIG_CARMON_UPLOAD_ENABLE
#include <errno.h>
#include <inttypes.h>
#include <string.h>

#include "dlfs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#define	LOG_UPLOAD_READ_SECTORS	CARMON_MEDIA_READ_MAX_SECTORS

static const char *log_upload_tag = "log_upload";

/*
 * Assemble complete CSV records at the server-confirmed position.
 * Call only from port_task(), after DLFS flushing and outside diagnostics.
 * Prefetch contiguous data sectors into a private PSRAM cache.
 * Discard cached sectors at each port_task() pass so appends stay visible.
 * An existing successor inode proves that the previous log is closed.
 * Incomplete trailing records remain on SD and are not uploaded.
 * Hand off one PSRAM buffer, including errors and empty batches.
 * Reading a batch does not advance the server-confirmed position.
 * Return true while this pass can continue processing the request.
 */
static bool
log_upload_read_step(size_t *remaining, bool refresh)
{
	static enum {
		LOG_UPLOAD_READ_IDLE,
		LOG_UPLOAD_READ_INODE,
		LOG_UPLOAD_READ_BOUNDARY,
		LOG_UPLOAD_READ_DATA,
		LOG_UPLOAD_READ_NEXT,
		LOG_UPLOAD_READ_REPLY
	} state = LOG_UPLOAD_READ_IDLE;
	static dlfs_sec_buf_t buf;
	static dlfs_sec_buf_t *cache;
	static uint64_t cache_sec;
	static size_t cache_count;
	static log_upload_progress_t progress;
	log_upload_batch_t *batch = log_upload_get_batch_buffer();
	static size_t len, complete, records;
	static uint64_t capacity, inode_sec, data_sec, check_sec;
	static uint64_t read_offset, next_sec;
	uint64_t block, sec, next_inode;
	size_t pos, used, count, i, blocks;
	int err = 0;

	if (refresh) {
		cache_count = 0;
	}
	if (batch == NULL) {
		return (false);
	}

	if (state == LOG_UPLOAD_READ_REPLY) {
		if (log_upload_publish_batch(batch)) {
			state = LOG_UPLOAD_READ_IDLE;
		}
		return (false);
	}
	if (state == LOG_UPLOAD_READ_IDLE) {
		if (!log_upload_take_progress(&progress)) {
			return (false);
		}
		if (!progress.have_inode) {
			progress.inode = 0;
		}
		batch->inode = progress.inode;
		batch->number = progress.next_batch;
		batch->ctime = 0;
		batch->offset = progress.offset;
		batch->error = 0;
		batch->len = 0;
		len = complete = records = 0;

		if (cache == NULL) {
			cache = heap_caps_malloc(LOG_UPLOAD_READ_SECTORS *
			    sizeof (*cache),
			    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
			if (cache == NULL) {
				err = ENOMEM;
				goto out;
			}
		}

		capacity = carmon_media_capacity();
		if (capacity < DLFS_1STINODE_SECTOR + DLFS_SECS_PER_INODE) {
			err = ENODEV;
			goto out;
		}
		if ((uint64_t)progress.inode >=
		    (capacity - DLFS_1STINODE_SECTOR) / DLFS_SECS_PER_INODE) {
			err = EINVAL;
			goto out;
		}
		inode_sec = DLFS_1STINODE_SECTOR +
		    (uint64_t)progress.inode * DLFS_SECS_PER_INODE;
		block = progress.offset / DLFS_MAX_DATA_LN;
		if (block > capacity - inode_sec - 1 ||
		    (block == capacity - inode_sec - 1 &&
		    progress.offset % DLFS_MAX_DATA_LN != 0)) {
			err = ERANGE;
			goto out;
		}
		data_sec = inode_sec + 1 + block;
		check_sec = inode_sec + DLFS_SECS_PER_INODE;
		read_offset = progress.offset;
		state = LOG_UPLOAD_READ_INODE;
	}

	if (state == LOG_UPLOAD_READ_NEXT &&
	    next_sec > capacity - DLFS_SECS_PER_INODE) {
		goto out;
	}

	/* The end of the card is also the end of available log data. */
	if (state == LOG_UPLOAD_READ_DATA && data_sec == capacity) {
		goto done;
	}
	if (state == LOG_UPLOAD_READ_INODE) {
		sec = inode_sec;
	} else if (state == LOG_UPLOAD_READ_BOUNDARY) {
		sec = check_sec;
	} else if (state == LOG_UPLOAD_READ_NEXT) {
		sec = next_sec;
	} else {
		sec = data_sec;
	}

	if (state == LOG_UPLOAD_READ_DATA && sec >= cache_sec &&
	    sec - cache_sec < cache_count) {
		memcpy(&buf, &cache[sec - cache_sec], sizeof (buf));
	} else {
		if (*remaining == 0) {
			return (false);
		}
		blocks = state == LOG_UPLOAD_READ_DATA ? *remaining : 1;
		if (blocks > capacity - sec) {
			blocks = (size_t)(capacity - sec);
		}
		cache_count = 0;
		err = dlfs_read_sectors(sec, cache, blocks);
		*remaining -= blocks;
		if (err != 0) {
			goto out;
		}
		cache_sec = sec;
		if (state == LOG_UPLOAD_READ_DATA) {
			cache_count = blocks;
		}
		memcpy(&buf, cache, sizeof (buf));
	}
	if (state == LOG_UPLOAD_READ_NEXT) {
		if (buf.buf_ul[0] == DLFS_DATA_UNUSED) {
			/* No successor yet: the current log may still grow. */
			goto out;
		}
		if (memcmp(buf.db.magic, DLFS_MAGIC_DB, DLFS_MAGIC_SIZE) == 0) {
			next_sec += DLFS_SECS_PER_INODE;
			return (true);
		}

		if (memcmp(buf.inode.magic, DLFS_MAGIC_INODE,
		    DLFS_MAGIC_SIZE) != 0) {
			ESP_LOGW(log_upload_tag,
			    "Invalid I-block: sector=%" PRIu64
			    ", magic=%02x %02x %02x %02x", sec,
			    (unsigned char)buf.buf[0],
			    (unsigned char)buf.buf[1],
			    (unsigned char)buf.buf[2],
			    (unsigned char)buf.buf[3]);

			err = EILSEQ;
			goto out;
		}

		next_inode = (next_sec - DLFS_1STINODE_SECTOR) /
		    DLFS_SECS_PER_INODE;
		if (next_inode > UINT32_MAX) {
			err = ERANGE;
			goto out;
		}
		if (len != 0) {
			ESP_LOGW(log_upload_tag, "Closed log inode=%" PRIu32
			    ": leaving %u incomplete CSV bytes on SD",
			    progress.inode, (unsigned int)len);
		}
		ESP_LOGI(log_upload_tag, "Next DLFS log: inode=%" PRIu32
		    " -> %" PRIu32, progress.inode, (uint32_t)next_inode);

		/* Keep the server-confirmed cursor unchanged. */
		progress.have_inode = true;
		progress.inode = (uint32_t)next_inode;
		progress.offset = 0;
		progress.next_batch = 1;
		batch->inode = progress.inode;
		batch->number = 1;
		batch->ctime = buf.inode.ctime;
		batch->offset = 0;
		batch->error = 0;
		batch->len = 0;
		inode_sec = next_sec;
		data_sec = inode_sec + 1;
		check_sec = inode_sec + DLFS_SECS_PER_INODE;
		read_offset = 0;
		len = complete = records = 0;
		state = LOG_UPLOAD_READ_DATA;
		return (true);
	}
	if (state == LOG_UPLOAD_READ_INODE) {
		if (memcmp(buf.inode.magic, DLFS_MAGIC_INODE,
		    DLFS_MAGIC_SIZE) != 0) {
			err = ENOENT;
			goto out;
		}
		batch->ctime = buf.inode.ctime;
		state = check_sec <= data_sec && check_sec < capacity ?
		    LOG_UPLOAD_READ_BOUNDARY : LOG_UPLOAD_READ_DATA;
		return (true);
	}
	if (state == LOG_UPLOAD_READ_BOUNDARY) {
		/* Do not seek through the beginning of another log. */
		if (memcmp(buf.db.magic, DLFS_MAGIC_DB, DLFS_MAGIC_SIZE) != 0) {
			if (check_sec == data_sec &&
			    read_offset % DLFS_MAX_DATA_LN == 0 &&
			    (buf.buf_ul[0] == DLFS_DATA_UNUSED ||
			    memcmp(buf.inode.magic, DLFS_MAGIC_INODE,
			    DLFS_MAGIC_SIZE) == 0)) {
				goto done;
			}
			err = ERANGE;
			goto out;
		}
		check_sec += DLFS_SECS_PER_INODE;
		if (check_sec > data_sec || check_sec >= capacity) {
			state = LOG_UPLOAD_READ_DATA;
		}
		return (true);
	}

	pos = (size_t)(read_offset % DLFS_MAX_DATA_LN);
	if (buf.buf_ul[0] == DLFS_DATA_UNUSED ||
	    (memcmp(buf.inode.magic, DLFS_MAGIC_INODE, DLFS_MAGIC_SIZE) == 0 &&
	    (data_sec - DLFS_1STINODE_SECTOR) % DLFS_SECS_PER_INODE == 0)) {
		if (pos != 0) {
			err = ERANGE;
			goto out;
		}
		goto done;
	}

	if (memcmp(buf.db.magic, DLFS_MAGIC_DB, DLFS_MAGIC_SIZE) != 0) {
		ESP_LOGW(log_upload_tag,
		    "Invalid D-block: sector=%" PRIu64
		    ", magic=%02x %02x %02x %02x", sec,
		    (unsigned char)buf.buf[0],
		    (unsigned char)buf.buf[1],
		    (unsigned char)buf.buf[2],
		    (unsigned char)buf.buf[3]);

		err = EILSEQ;
		goto out;
	}

	for (used = 0; used < DLFS_MAX_DATA_LN; used++) {
		if ((unsigned char)buf.db.data[used] == 0xff) {
			break;
		}
	}
	if (pos > used) {
		err = ERANGE;
		goto out;
	}

	count = used - pos;
	if (count > sizeof (batch->data) - len) {
		count = sizeof (batch->data) - len;
	}
	memcpy(batch->data + len, buf.db.data + pos, count);
	for (i = 0; i < count; i++) {
		if (batch->data[len + i] == '\n') {
			complete = len + i + 1;
			records++;
		}
	}
	len += count;
	read_offset += count;
	if (len == sizeof (batch->data) || used < DLFS_MAX_DATA_LN) {
		goto done;
	}
	data_sec++;
	return (true);

done:
	if (complete == 0) {
		if (len == sizeof (batch->data)) {
			err = EMSGSIZE;
			goto out;
		}
		/* Check inode slots at or after this log end. */
		block = (data_sec - DLFS_1STINODE_SECTOR +
		    DLFS_SECS_PER_INODE - 1) / DLFS_SECS_PER_INODE;
		next_sec = DLFS_1STINODE_SECTOR + block * DLFS_SECS_PER_INODE;
		state = LOG_UPLOAD_READ_NEXT;
		return (true);
	}
	if (batch->number == 0) {
		err = EOVERFLOW;
		goto out;
	}
	ESP_LOGI(log_upload_tag, "DLFS batch: inode=%" PRIu32
	    ", ctime=%" PRIu64 ", offset=%" PRIu64
	    ", bytes=%u, records=%u", progress.inode, batch->ctime,
	    progress.offset, (unsigned int)complete, (unsigned int)records);
out:
	if (err != 0) {
		ESP_LOGW(log_upload_tag, "DLFS batch failed: inode=%" PRIu32
		    ", offset=%" PRIu64 ", error=%d",
		    progress.inode, progress.offset, err);
	}
	batch->error = err;
	batch->len = err == 0 ? complete : 0;
	if (log_upload_publish_batch(batch)) {
		state = LOG_UPLOAD_READ_IDLE;
	} else {
		state = LOG_UPLOAD_READ_REPLY;
	}
	return (false);
}
#endif

/*
 * Read up to twenty sectors per port_task() pass using multi-block I/O.
 * Stop as soon as the reply is ready, including errors and empty batches.
 * Keep all SD access in port_task(), serialized with DLFS writes.
 */
void
log_upload_svc(void)
{
#ifdef CONFIG_CARMON_UPLOAD_ENABLE
	size_t remaining = LOG_UPLOAD_READ_SECTORS;
	unsigned int i;

	for (i = 0; i < LOG_UPLOAD_READ_SECTORS; i++) {
		if (!log_upload_read_step(&remaining, i == 0)) {
			break;
		}
	}
#endif
}
