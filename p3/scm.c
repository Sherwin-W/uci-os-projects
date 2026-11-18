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
	*   fstat() fills status with file info, returns 0 on success
	*   S_ISREG() is a macro that checks the bits in st_mode and is true for regular file
	*   open() returns a file descriptor which later calls refer to fd
	*   close() releases fd
	*   sbrk()
	*   mmap() makes file appear as memory
	*   munmap() removes mapping
	*   msync() forces changed memory to be written to disk
	*   ftruncate() sets file size
	*
	* sbrk() is not used: we map the file at a fixed address instead,
	* far away from the heap, so the two never collide.
	*/
 
 /* Fixed address (1 TiB). avl.c stores raw pointers inside the file,
		so the file must be mapped at the same address on every run. */
 #define SCM_ADDRESS ((void *)0x10000000000)
 
 /* Size given to a brand-new (empty) backing file: 16 MiB. */
 #define SCM_SIZE (16 * 1024 * 1024)
 
 /* Written at the start of the file so we can recognize our own files. */
 #define SCM_MAGIC "SCM0001"
 
 /* Sits in front of every allocation. It is 16 bytes, and every payload
		size is rounded to a multiple of 16, so every pointer we hand out
		is 16-byte aligned (the same guarantee normal malloc gives). */
 struct block {
	 size_t size; /* bytes of payload after this block header */
	 size_t free; /* 1 = free, 0 = in use */
 };
 
 /* Sits at the very start of the file. Also 16 bytes, so the first
		block right after it is still 16-byte aligned. */
 struct header {
	 char magic[8]; /* "SCM0001" once the file is initialized */
	 size_t used;   /* total payload bytes currently allocated */
 };
 
 /* Lives in normal (non-persistent) memory; one per open file. */
 struct scm {
	 int fd;                /* the open backing file */
	 size_t length;         /* how many bytes are mapped */
	 struct header *header; /* start of the mapping */
	 struct block *first;   /* first block, right after the header */
	 char *end;             /* one past the last usable byte */
 };
 
 #define BLOCK_SIZE sizeof (struct block)
 
 /* The next block starts right after this block's header and payload. */
 static struct block *
 next_block(struct block *block)
 {
	 char *payload = (char *)(block + 1);
	 return (struct block *)(payload + block->size);
 }
 
 struct scm *
 scm_open(const char *pathname, int truncate)
 {
	 struct scm *scm;
	 struct stat status;
	 void *mapping;
	 size_t usable;
 
	 scm = calloc(1, sizeof (struct scm));
	 if (!scm) {
		 TRACE("out of memory");
		 return NULL;
	 }
 
	 /* 1. Open (or create) the backing file. Check for reading and writing and creates if file does not exist. */
	 scm->fd = open(pathname, O_RDWR | O_CREAT, 0600);
	 if (scm->fd < 0) {
		 TRACE("open()");
		 free(scm);
		 return NULL;
	 }
 
	 /* 2. It must be a regular file, not a directory or device. fstat gets file info*/
	 if (fstat(scm->fd, &status) || !S_ISREG(status.st_mode)) {
		 TRACE("backing storage must be a regular file");
		 goto fail;
	 }
 
	 /* 3. A brand-new file has size 0, so give it some space. */
	 if (status.st_size == 0) {
		 if (ftruncate(scm->fd, SCM_SIZE)) {
			 TRACE("ftruncate()");
			 goto fail;
		 }
		 status.st_size = SCM_SIZE;
	 }
	 if ((size_t)status.st_size < sizeof (struct header) + 2 * BLOCK_SIZE) {
		 TRACE("file is too small");
		 goto fail;
	 }
	 scm->length = (size_t)status.st_size;
 
	 /* 4. Map the file into memory at our fixed address. MAP_SHARED
				 means writes to memory go back into the file. */
	 mapping = mmap(SCM_ADDRESS, scm->length, PROT_READ | PROT_WRITE,
						MAP_SHARED, scm->fd, 0);
	 if (mapping == MAP_FAILED) {
		 TRACE("mmap()");
		 goto fail;
	 }
	 /* The address is only a hint; if the kernel put us somewhere
			else, the saved pointers would be wrong, so give up. */
	 if (mapping != SCM_ADDRESS) {
		 munmap(mapping, scm->length);
		 TRACE("could not map at SCM_ADDRESS");
		 goto fail;
	 }
 
	 /* 5. Find the pieces of the layout: [header][block][payload]... */
	 scm->header = mapping;
	 scm->first = (struct block *)(scm->header + 1);
	 usable = (scm->length - sizeof (struct header)) / BLOCK_SIZE * BLOCK_SIZE;
	 scm->end = (char *)scm->first + usable;
 
	 /* 6. Fresh file (still all zeros) or --truncate: start over with
				 one big free block. Otherwise it must be one of our files. */
	 if (truncate || scm->header->magic[0] == '\0') {
		 memcpy(scm->header->magic, SCM_MAGIC, 8);
		 scm->header->used = 0;
		 scm->first->size = scm_capacity(scm);
		 scm->first->free = 1;
	 }
	 else if (memcmp(scm->header->magic, SCM_MAGIC, 8)) {
		 TRACE("not an SCM file; use --truncate to reset");
		 munmap(scm->header, scm->length);
		 goto fail;
	 }
	 return scm;
 
 fail:
	 close(scm->fd);
	 free(scm);
	 return NULL;
 }
 
 void
 scm_close(struct scm *scm)
 {
	 if (!scm) {
		 return;
	 }
	 /* Force everything in memory out to the file on disk. */
	 if (msync(scm->header, scm->length, MS_SYNC)) {
		 TRACE("msync()");
	 }
	 munmap(scm->header, scm->length);
	 close(scm->fd);
	 free(scm);
 }
 
 void *
 scm_malloc(struct scm *scm, size_t n)
 {
	 struct block *block;
	 struct block *rest;
 
	 /* Checking against capacity also stops the rounding below
			from overflowing on huge n. */
	 if (!scm || n == 0 || n > scm_capacity(scm)) {
		 return NULL;
	 }
 
	 /* Round up to a multiple of 16 to keep alignment. */
	 n = (n + BLOCK_SIZE - 1) / BLOCK_SIZE * BLOCK_SIZE;
 
	 /* First fit: take the first free block that is big enough. */
	 for (block = scm->first; (char *)block < scm->end;
				block = next_block(block)) {
		 if (!block->free || block->size < n) {
			/* Skip */
			 continue;
		 }
		 /* If the leftover can hold a block header plus at least
				16 bytes of payload, split it off as a new free block. */
		 if (block->size - n >= 2 * BLOCK_SIZE) {
			 rest = (struct block *)((char *)(block + 1) + n);
			 rest->size = block->size - n - BLOCK_SIZE;
			 rest->free = 1;
			 block->size = n;
		 }
		 block->free = 0;
		 scm->header->used += block->size;
		 return block + 1;
	 }
	 return NULL;
 }
 
 char *
 scm_strdup(struct scm *scm, const char *s)
 {
	 char *copy;
 
	 if (!s) {
		 return NULL;
	 }
	 copy = scm_malloc(scm, strlen(s) + 1); /* +1 for the '\0' */
	 if (!copy) {
		 return NULL;
	 }
	 strcpy(copy, s);
	 return copy;
 }
 
 void
 scm_free(struct scm *scm, void *p)
 {
	 struct block *block;
	 struct block *next;
 
	 if (!scm || !p) {
		 return;
	 }
 
	 /* Find the block whose payload is p and mark it free. */
	 for (block = scm->first; (char *)block < scm->end;
				block = next_block(block)) {
		 if ((void *)(block + 1) == p) {
			 if (!block->free) {
				 block->free = 1;
				 scm->header->used -= block->size;
			 }
			 break;
		 }
	 }
 
	 /* Merge neighboring free blocks into one bigger free block. */
	 block = scm->first;
	 while ((char *)block < scm->end) {
		 next = next_block(block);
		 if ((char *)next < scm->end && block->free && next->free) {
			 block->size += BLOCK_SIZE + next->size;
		 }
		 else {
			 block = next;
		 }
	 }
 }
 
 size_t
 /* running total of used payload bytes */
 scm_utilized(const struct scm *scm)
 {
	 if (!scm) {
		 return 0;
	 }
	 return scm->header->used;
 }
 
 size_t
 /* first payload to end of strip */
 scm_capacity(const struct scm *scm)
 {
	 if (!scm) {
		 return 0;
	 }
	 /* Payload space if the whole region were one free block. */
	 return (size_t)(scm->end - (char *)(scm->first + 1));
 }
 
 void *
 /* where avl lives */
 scm_mbase(struct scm *scm)
 {
	 if (!scm) {
		 return NULL;
	 }
	 /* Payload of the first block: where the program's first
			allocation (e.g. the AVL tree's root record) always lands. */
	 return scm->first + 1;
 }


