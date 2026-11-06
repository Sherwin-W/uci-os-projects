/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * scm.c
 */

#define _GNU_SOURCE

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include "scm.h"

/**
 * Needs:
 *   fstat()
 *   S_ISREG()
 *   open()
 *   close()
 *   sbrk()
 *   mmap()
 *   munmap()
 *   msync()
 *   ftruncate()
 *
 * sbrk() is unnecessary: the file mapping is separate from the normal heap.
 */

/* Raw pointers in avl.c require the same address in every process. */
#define SCM_ADDRESS ((void *)((uintptr_t)0x10000000 * 4096))
#define SCM_SIZE    (16 * 1024 * 1024)
#define SCM_MAGIC   "SCM0001"

union block {
	struct {
		size_t size;
		size_t free;
	} info;
	long double alignment;
	void *pointer;
};

struct header {
	char magic[8];
	size_t length;
	size_t used;
};

#define UNIT sizeof (union block)
#define HEADER_SIZE ((sizeof (struct header) + UNIT - 1) / UNIT * UNIT)

struct scm {
	int fd;
	size_t length;
	struct header *header;
	union block *first;
	char *end;
};

static union block *
next_block(union block *block)
{
	return (union block *)((char *)(block + 1) + block->info.size);
}

/* Check persisted sizes before using them to walk through the mapping. */
static int
valid(const struct scm *scm)
{
	union block *block;
	size_t remaining, used;

	if (memcmp(scm->header->magic, SCM_MAGIC, 8) ||
	    (scm->header->length != scm->length)) {
		return 0;
	}
	used = 0;
	for (block = scm->first; (char *)block < scm->end;
	     block = next_block(block)) {
		remaining = (size_t)(scm->end - (char *)block);
		if ((remaining < 2 * UNIT) ||
		    (block->info.size < UNIT) || (block->info.size % UNIT) ||
		    (block->info.size > remaining - UNIT) ||
		    (block->info.free > 1)) {
			return 0;
		}
		if (!block->info.free) {
			used += block->info.size;
		}
	}
	return used == scm->header->used;
}

struct scm *
scm_open(const char *pathname, int truncate)
{
	struct header empty;
	struct stat status;
	struct scm *scm;
	void *mapping;

	if (!safe_strlen(pathname) || (sizeof (uintptr_t) < 8)) {
		TRACE("SCM needs a pathname and a 64-bit process");
		return NULL;
	}
	if (!(scm = calloc(1, sizeof (struct scm)))) {
		TRACE("out of memory");
		return NULL;
	}
	scm->fd = open(pathname, O_RDWR | O_CREAT | O_NONBLOCK, 0600);
	if (0 > scm->fd) {
		TRACE("open()");
		goto fail;
	}
	if (fstat(scm->fd, &status) || !S_ISREG(status.st_mode)) {
		TRACE("SCM backing storage must be a regular file");
		goto fail;
	}
	if (!status.st_size) {
		if (ftruncate(scm->fd, SCM_SIZE) || fstat(scm->fd, &status)) {
			TRACE("ftruncate()/fstat()");
			goto fail;
		}
	}
	if ((status.st_size < (off_t)(HEADER_SIZE + 2 * UNIT)) ||
	    ((uintmax_t)status.st_size > (uintmax_t)PTRDIFF_MAX)) {
		TRACE("invalid SCM file size");
		goto fail;
	}
	scm->length = (size_t)status.st_size;
	/* A hint never replaces an existing mapping, unlike MAP_FIXED. */
	mapping = mmap(SCM_ADDRESS, scm->length, PROT_READ | PROT_WRITE,
		       MAP_SHARED, scm->fd, 0);
	if (MAP_FAILED == mapping) {
		TRACE("mmap()");
		goto fail;
	}
	if (SCM_ADDRESS != mapping) {
		if (munmap(mapping, scm->length)) {
			TRACE("munmap()");
		}
		TRACE("SCM mapping address is unavailable");
		goto fail;
	}
	scm->header = mapping;
	scm->first = (union block *)((char *)mapping + HEADER_SIZE);
	scm->end = (char *)scm->first +
		(scm->length - HEADER_SIZE) / UNIT * UNIT;
	memset(&empty, 0, sizeof (empty));
	if (truncate || !memcmp(scm->header, &empty, sizeof (empty))) {
		memset(mapping, 0, scm->length);
		memcpy(scm->header->magic, SCM_MAGIC, 8);
		scm->header->length = scm->length;
		scm->first->info.size = scm_capacity(scm);
		scm->first->info.free = 1;
	}
	if (!valid(scm)) {
		TRACE("invalid SCM metadata; use --truncate to reset");
		goto fail;
	}
	return scm;

fail:
	if (scm->header && munmap(scm->header, scm->length)) {
		TRACE("munmap()");
	}
	if ((0 <= scm->fd) && close(scm->fd)) {
		TRACE("close()");
	}
	free(scm);
	return NULL;
}

void
scm_close(struct scm *scm)
{
	if (scm) {
		if (msync(scm->header, scm->length, MS_SYNC)) {
			TRACE("msync()");
		}
		if (munmap(scm->header, scm->length)) {
			TRACE("munmap()");
		}
		if (close(scm->fd)) {
			TRACE("close()");
		}
		free(scm);
	}
}

void *
scm_malloc(struct scm *scm, size_t n)
{
	union block *block, *rest;

	if (!scm || !n || (n > scm_capacity(scm))) {
		return NULL;
	}
	/* Capacity is a multiple of UNIT, so rounding cannot overflow. */
	n = (n + UNIT - 1) / UNIT * UNIT;
	for (block = scm->first; (char *)block < scm->end;
	     block = next_block(block)) {
		if (!block->info.free || (block->info.size < n)) {
			continue;
		}
		if (block->info.size - n >= 2 * UNIT) {
			rest = (union block *)((char *)(block + 1) + n);
			rest->info.size = block->info.size - n - UNIT;
			rest->info.free = 1;
			block->info.size = n;
		}
		block->info.free = 0;
		scm->header->used += block->info.size;
		return block + 1;
	}
	return NULL;
}

char *
scm_strdup(struct scm *scm, const char *s)
{
	char *copy;

	if (!s || !(copy = scm_malloc(scm, strlen(s) + 1))) {
		return NULL;
	}
	strcpy(copy, s);
	return copy;
}

void
scm_free(struct scm *scm, void *p)
{
	union block *block, *next;

	if (!scm || !p) {
		return;
	}
	/* Find the exact payload address; never dereference an unknown pointer. */
	for (block = scm->first; (char *)block < scm->end;
	     block = next_block(block)) {
		if ((void *)(block + 1) == p) {
			if (!block->info.free) {
				block->info.free = 1;
				scm->header->used -= block->info.size;
			}
			break;
		}
	}
	/* Merge adjacent free blocks so larger requests can reuse the space. */
	block = scm->first;
	while ((char *)block < scm->end) {
		next = next_block(block);
		if (((char *)next < scm->end) &&
		    block->info.free && next->info.free) {
			block->info.size += UNIT + next->info.size;
		}
		else {
			block = next;
		}
	}
}

size_t
scm_utilized(const struct scm *scm)
{
	return scm ? scm->header->used : 0;
}

size_t
scm_capacity(const struct scm *scm)
{
	return scm ? (size_t)(scm->end - (char *)(scm->first + 1)) : 0;
}

void *
scm_mbase(struct scm *scm)
{
	return scm ? scm->first + 1 : NULL;
}
