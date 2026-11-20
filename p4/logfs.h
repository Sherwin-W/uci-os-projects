/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * logfs.h
 */

#ifndef _LOGFS_H_
#define _LOGFS_H_

#include "system.h"

struct logfs;

/**
 * Opens the block device specified in pathname for buffered I/O using an
 * append only log structure.  If the device holds a log saved by a previous
 * logfs_close(), that log is restored and appending continues after it.
 *
 * pathname: the pathname of the block device
 *
 * return: an opaque handle or NULL on error
 */

struct logfs *logfs_open(const char *pathname);

/**
 * Closes a previously opened logfs handle.
 *
 * logfs: an opaque handle previously obtained by calling logfs_open()
 *
 * Note: logfs may be NULL.
 */

void logfs_close(struct logfs *logfs);

/**
 * Random read of len bytes at location specified in off from the logfs.
 *
 * logfs: an opaque handle previously obtained by calling logfs_open()
 * buf  : a region of memory large enough to receive len bytes
 * off  : the starting byte offset
 * len  : the number of bytes to read
 *
 * return: 0 on success, otherwise error
 */

int logfs_read(struct logfs *logfs, void *buf, uint64_t off, size_t len);

/**
 * Append len bytes to the logfs.
 *
 * logfs: an opaque handle previously obtained by calling logfs_open()
 * buf  : a region of memory holding the len bytes to be written
 * len  : the number of bytes to write
 *
 * return: 0 on success, otherwise error
 */

int logfs_append(struct logfs *logfs, const void *buf, uint64_t len);

/**
 * Returns the current length of the log in bytes.  A freshly formatted log
 * has length 0; a log restored from a previous run has its old length.
 *
 * logfs: an opaque handle previously obtained by calling logfs_open()
 */

uint64_t logfs_size(struct logfs *logfs);

/**
 * Erases the saved state on the device so the next logfs_open() starts with
 * an empty log.  Must not be called while the device is open elsewhere.
 *
 * pathname: the pathname of the block device
 *
 * return: 0 on success, otherwise error
 */

int logfs_format(const char *pathname);

#endif /* _LOGFS_H_ */
