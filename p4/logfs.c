/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * logfs.c
 */

#include <pthread.h>
#include "device.h"
#include "logfs.h"

#define WCACHE_BLOCKS 32
#define RCACHE_BLOCKS 256

#define SUPER_MAGIC "LOGFS001" /* 8 bytes, identifies a formatted device */

/* on-device superblock (stored in block 0, rest of the block is zero) */

struct super {
	char magic[8];
	uint64_t tail;                    /* log length in bytes */
};

/**
 * Needs:
 *   pthread_create()
 *   pthread_join()
 *   pthread_mutex_init()
 *   pthread_mutex_destroy()
 *   pthread_mutex_lock()
 *   pthread_mutex_unlock()
 *   pthread_cond_init()
 *   pthread_cond_destroy()
 *   pthread_cond_wait()
 *   pthread_cond_signal()
 */

/**
 * Design overview
 * ---------------
 * Device layout: block 0 is a superblock (magic + log length), written on
 * close and read on open so the log survives across runs.  Log offset X is
 * stored at device offset (block + X).
 *
 * The log is one ever-growing byte stream.  Two counters describe it (all
 * offsets below are log offsets):
 *
 *   0                    flushed                  tail
 *   |<-- on the device -->|<-- only in wbuf ------>|
 *
 *   - tail    : total bytes appended so far (the logical end of the log).
 *   - flushed : bytes already written to the device.  Always a multiple of
 *               the device block size, because O_DIRECT only writes whole,
 *               aligned blocks.  Hence a block is either entirely on the
 *               device or (at least partly) only in the write buffer.
 *
 * Write buffer (wbuf): a ring of WCACHE_BLOCKS blocks.  Log offset X lives
 * at wbuf[X % ring_bytes].  logfs_append() (producer) copies bytes in; a
 * background flusher thread (consumer) writes each completed block out.
 *
 * Read cache (rbuf): RCACHE_BLOCKS blocks, direct mapped by block number.
 * Only blocks fully below `flushed` are ever cached.  Because the log is
 * append-only a flushed block never changes, so cached copies cannot go
 * stale and no invalidation is needed.
 *
 * One mutex protects every field.  Two condition variables are used:
 *   work  : signaled when a block fills up (or on close)  -> wakes flusher
 *   space : signaled when the flusher frees a block       -> wakes appender
 */

struct logfs {
	struct device *device;
	uint64_t block;                   /* device block size, immutable */
	uint64_t ring;                    /* bytes in the write ring, immutable */

	void *wraw;                       /* malloc()ed region, for free() */
	void *rraw;                       /* malloc()ed region, for free() */
	char *wbuf;                       /* aligned write ring */
	char *rbuf;                       /* aligned read cache */

	uint64_t tail;                    /* bytes appended */
	uint64_t flushed;                 /* bytes on device (block multiple) */
	uint64_t rtag[RCACHE_BLOCKS];     /* block number held by each slot */
	char rvalid[RCACHE_BLOCKS];       /* is slot holding a block ? */

	int quit;                         /* tell the flusher to finish up */
	int error;                        /* sticky device write failure */

	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t work;
	pthread_cond_t space;
	int started;                      /* thread/mutex/conds were created */
};

/**
 * Background flusher: writes every completed block of the ring to the
 * device, oldest first, then advances `flushed` and wakes the appender.
 * Exits once quit is set and no complete block remains.  The final partial
 * block is handled by logfs_close().
 */
static void *
flusher(void *arg)
{
	struct logfs *logfs;
	int rc;

	logfs = (struct logfs *)arg;
	pthread_mutex_lock(&logfs->mutex);
	for (;;) {
		while (!logfs->quit && !logfs->error &&
		       (logfs->flushed + logfs->block) > logfs->tail) {
			pthread_cond_wait(&logfs->work, &logfs->mutex);
		}
		if (logfs->error ||
		    (logfs->flushed + logfs->block) > logfs->tail) {
			break; /* failed, or quitting with nothing full left */
		}

		/* The slot stays "occupied" until flushed advances, so it is
		   safe to drop the lock during the slow device write. */

		pthread_mutex_unlock(&logfs->mutex);
		rc = device_write(logfs->device,
				  logfs->wbuf + (logfs->flushed % logfs->ring),
				  logfs->block + logfs->flushed,
				  logfs->block);
		pthread_mutex_lock(&logfs->mutex);
		if (rc) {
			logfs->error = 1;
			TRACE("device_write()");
		}
		else {
			logfs->flushed += logfs->block;
		}
		pthread_cond_signal(&logfs->space);
	}
	pthread_cond_signal(&logfs->space); /* never leave an appender asleep */
	pthread_mutex_unlock(&logfs->mutex);
	return NULL;
}

/**
 * Restores the log state saved by a previous logfs_close().  A device with
 * no valid superblock is treated as an empty (fresh) log.  If the saved log
 * ends mid-block, that partial block is reloaded into the write ring so new
 * appends continue exactly where the old log stopped.
 */
static int
restore(struct logfs *logfs)
{
	struct super super;

	if (device_size(logfs->device) < (2 * logfs->block)) {
		TRACE("device too small");
		return -1;
	}
	if (device_read(logfs->device, logfs->rbuf, 0, logfs->block)) {
		TRACE(0);
		return -1;
	}
	memcpy(&super, logfs->rbuf, sizeof (super));
	if (memcmp(super.magic, SUPER_MAGIC, sizeof (super.magic))) {
		return 0; /* unformatted: start with an empty log */
	}
	if (super.tail > (device_size(logfs->device) - logfs->block)) {
		TRACE("corrupt superblock");
		return -1;
	}
	logfs->tail = super.tail;
	logfs->flushed = super.tail - (super.tail % logfs->block);
	if (logfs->tail != logfs->flushed) {
		if (device_read(logfs->device,
				logfs->wbuf + (logfs->flushed % logfs->ring),
				logfs->block + logfs->flushed,
				logfs->block)) {
			TRACE(0);
			return -1;
		}
	}
	return 0;
}

int
logfs_format(const char *pathname)
{
	struct device *device;
	void *raw, *buf;
	size_t align;
	int rc;

	assert( safe_strlen(pathname) );

	if (!(device = device_open(pathname))) {
		TRACE(0);
		return -1;
	}
	align = MAX(page_size(), (size_t)device_block(device));
	if (!(raw = malloc((size_t)device_block(device) + align))) {
		device_close(device);
		TRACE("out of memory");
		return -1;
	}
	buf = memory_align(raw, align);
	memset(buf, 0, (size_t)device_block(device));
	rc = device_write(device, buf, 0, device_block(device));
	FREE(raw);
	device_close(device);
	if (rc) {
		TRACE(0);
		return -1;
	}
	return 0;
}

struct logfs *
logfs_open(const char *pathname)
{
	struct logfs *logfs;
	size_t align;

	assert( safe_strlen(pathname) );

	if (!(logfs = malloc(sizeof (struct logfs)))) {
		TRACE("out of memory");
		return NULL;
	}
	memset(logfs, 0, sizeof (struct logfs));
	if (!(logfs->device = device_open(pathname))) {
		logfs_close(logfs);
		TRACE(0);
		return NULL;
	}
	logfs->block = device_block(logfs->device);
	logfs->ring = logfs->block * WCACHE_BLOCKS;

	/* O_DIRECT needs block aligned buffers: over-allocate, then align */

	align = MAX(page_size(), (size_t)logfs->block);
	logfs->wraw = malloc((size_t)logfs->ring + align);
	logfs->rraw = malloc((size_t)(logfs->block * RCACHE_BLOCKS) + align);
	if (!logfs->wraw || !logfs->rraw) {
		logfs_close(logfs);
		TRACE("out of memory");
		return NULL;
	}
	logfs->wbuf = (char *)memory_align(logfs->wraw, align);
	logfs->rbuf = (char *)memory_align(logfs->rraw, align);
	if (restore(logfs)) {
		logfs_close(logfs);
		TRACE(0);
		return NULL;
	}

	/* synchronization and the flusher thread */

	if (pthread_mutex_init(&logfs->mutex, NULL)) {
		logfs_close(logfs);
		TRACE("pthread_mutex_init()");
		return NULL;
	}
	if (pthread_cond_init(&logfs->work, NULL) ||
	    pthread_cond_init(&logfs->space, NULL)) {
		pthread_mutex_destroy(&logfs->mutex);
		logfs_close(logfs);
		TRACE("pthread_cond_init()");
		return NULL;
	}
	if (pthread_create(&logfs->thread, NULL, flusher, logfs)) {
		pthread_cond_destroy(&logfs->work);
		pthread_cond_destroy(&logfs->space);
		pthread_mutex_destroy(&logfs->mutex);
		logfs_close(logfs);
		TRACE("pthread_create()");
		return NULL;
	}
	logfs->started = 1;
	return logfs;
}

void
logfs_close(struct logfs *logfs)
{
	struct super super;
	uint64_t used;

	if (logfs) {
		if (logfs->started) {

			/* stop the flusher after it drains all full blocks */

			pthread_mutex_lock(&logfs->mutex);
			logfs->quit = 1;
			pthread_cond_signal(&logfs->work);
			pthread_mutex_unlock(&logfs->mutex);
			pthread_join(logfs->thread, NULL);

			/* write the final partial block, zero padded */

			used = logfs->tail - logfs->flushed;
			if (used && !logfs->error) {
				memset(logfs->wbuf +
				       (logfs->flushed % logfs->ring) + used,
				       0,
				       (size_t)(logfs->block - used));
				if (device_write(logfs->device,
						 logfs->wbuf +
						 (logfs->flushed % logfs->ring),
						 logfs->block + logfs->flushed,
						 logfs->block)) {
					TRACE(0);
					logfs->error = 1;
				}
			}

			/* save the log length last, once all data is on disk */

			if (!logfs->error) {
				memset(logfs->rbuf, 0, (size_t)logfs->block);
				memcpy(super.magic, SUPER_MAGIC, sizeof (super.magic));
				super.tail = logfs->tail;
				memcpy(logfs->rbuf, &super, sizeof (super));
				if (device_write(logfs->device,
						 logfs->rbuf,
						 0,
						 logfs->block)) {
					TRACE(0);
				}
			}
			pthread_cond_destroy(&logfs->work);
			pthread_cond_destroy(&logfs->space);
			pthread_mutex_destroy(&logfs->mutex);
		}
		device_close(logfs->device);
		FREE(logfs->wraw);
		FREE(logfs->rraw);
		memset(logfs, 0, sizeof (struct logfs));
	}
	FREE(logfs);
}

int
logfs_read(struct logfs *logfs, void *buf, uint64_t off, size_t len)
{
	uint64_t b, n, slot;
	char *dst;

	assert( logfs );
	assert( !len || buf );

	dst = (char *)buf;
	pthread_mutex_lock(&logfs->mutex);
	if ((off + len) > logfs->tail) {
		pthread_mutex_unlock(&logfs->mutex);
		TRACE("read past end of log");
		return -1;
	}
	while (len) {
		n = MIN((uint64_t)len, logfs->block - (off % logfs->block));
		if (off >= logfs->flushed) {

			/* not on the device yet: serve from the write ring */

			memcpy(dst, logfs->wbuf + (off % logfs->ring), (size_t)n);
		}
		else {

			/* fully flushed block: use / fill the read cache */

			b = off / logfs->block;
			slot = b % RCACHE_BLOCKS;
			if (!logfs->rvalid[slot] || (logfs->rtag[slot] != b)) {
				if (device_read(logfs->device,
						logfs->rbuf + slot * logfs->block,
						logfs->block + b * logfs->block,
						logfs->block)) {
					pthread_mutex_unlock(&logfs->mutex);
					TRACE(0);
					return -1;
				}
				logfs->rtag[slot] = b;
				logfs->rvalid[slot] = 1;
			}
			memcpy(dst,
			       logfs->rbuf + slot * logfs->block +
			       (off % logfs->block),
			       (size_t)n);
		}
		dst += n;
		off += n;
		len -= (size_t)n;
	}
	pthread_mutex_unlock(&logfs->mutex);
	return 0;
}

int
logfs_append(struct logfs *logfs, const void *buf, uint64_t len)
{
	const char *src;
	uint64_t n, end;

	assert( logfs );
	assert( !len || buf );

	src = (const char *)buf;
	pthread_mutex_lock(&logfs->mutex);

	/* the device must also hold the zero padded final block */

	end = logfs->tail + len;
	end = (end + logfs->block - 1) / logfs->block * logfs->block;
	if ((end + logfs->block) > device_size(logfs->device)) {
		pthread_mutex_unlock(&logfs->mutex);
		TRACE("device full");
		return -1;
	}
	while (len) {

		/* ring full ? wait for the flusher to free a block */

		while (!logfs->error &&
		       (logfs->tail - logfs->flushed) >= logfs->ring) {
			pthread_cond_wait(&logfs->space, &logfs->mutex);
		}
		if (logfs->error) {
			pthread_mutex_unlock(&logfs->mutex);
			TRACE("device write failed");
			return -1;
		}

		/* copy as much as fits in the current block and the ring */

		n = MIN(len, logfs->block - (logfs->tail % logfs->block));
		n = MIN(n, logfs->ring - (logfs->tail - logfs->flushed));
		memcpy(logfs->wbuf + (logfs->tail % logfs->ring),
		       src,
		       (size_t)n);
		logfs->tail += n;
		src += n;
		len -= n;
		if (!(logfs->tail % logfs->block)) { /* block just completed */
			pthread_cond_signal(&logfs->work);
		}
	}
	pthread_mutex_unlock(&logfs->mutex);
	return 0;
}

uint64_t
logfs_size(struct logfs *logfs)
{
	uint64_t size;

	assert( logfs );

	pthread_mutex_lock(&logfs->mutex);
	size = logfs->tail;
	pthread_mutex_unlock(&logfs->mutex);
	return size;
}
