/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * kvraw.h
 */

#ifndef _KVRAW_H_
#define _KVRAW_H_

#include "system.h"

struct kvraw;

struct kvraw *kvraw_open(const char *pathname);

void kvraw_close(struct kvraw *kvraw);

int kvraw_lookup(struct kvraw *kvraw,
		 void *key,
		 uint64_t *key_len, /* in/out */
		 void *val,
		 uint64_t *val_len, /* in/out */
		 uint64_t *off);    /* in/out */

int kvraw_append(struct kvraw *kvraw,
		 const void *key,
		 uint64_t key_len,
		 const void *val,
		 uint64_t val_len,
		 uint64_t *off);

/**
 * Returns the number of bytes in the log.  Zero means a fresh log, a
 * nonzero value means the state was restored from a previous run.
 */

uint64_t kvraw_size(const struct kvraw *kvraw);

/**
 * Advances *off from the start of one record to the start of the record
 * that follows it.  Walking from offset 0 until kvraw_size() visits every
 * record in the order it was appended.
 */

int kvraw_next(struct kvraw *kvraw, uint64_t *off);

/**
 * Erases saved state on the device so the next kvraw_open() starts fresh.
 */

int kvraw_format(const char *pathname);

#endif /* _KVRAW_H_ */
