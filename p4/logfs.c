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
 * The log is one ever-growing byte stream starting at device offset 0.
 * Two counters describe it (all offsets are log offsets):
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
				  logfs->flushed,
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
						 logfs->flushed,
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
						b * logfs->block,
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
	if (end > device_size(logfs->device)) {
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
