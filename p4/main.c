/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * main.c
 */

#include "term.h"
#include "kvdb.h"

#define SLEN(s) ( safe_strlen(s) + 1 )

#define TEST(f,m)						\
	do {							\
		uint64_t t = ref_time();			\
		if (f()) {					\
			t = ref_time() - t;			\
			term_color(TERM_COLOR_RED);		\
			term_bold();				\
			printf("\t [FAIL] ");			\
			term_reset();				\
			printf("%20s %6.1fs\n", (m), 1e-6*t);	\
		}						\
		else {						\
			t = ref_time() - t;			\
			term_color(TERM_COLOR_GREEN);		\
			term_bold();				\
			printf("\t [PASS] ");			\
			term_reset();				\
			printf("%20s %6.1fs\n", (m), 1e-6*t);	\
		}						\
	} while (0)

static const char *PATHNAME;

/**
 * Opens an empty database: erases any state saved by an earlier test or run
 * first.  Tests of save/restore use kvdb_open() directly to keep the state.
 */

static struct kvdb *
open_fresh(void)
{
	if (kvdb_format(PATHNAME)) {
		TRACE(0);
		return NULL;
	}
	return kvdb_open(PATHNAME);
}

static void
mk_object(char *key,
	  char *val,
	  uint64_t key_len,
	  uint64_t val_len,
	  uint64_t *key_len_,
	  uint64_t *val_len_,
	  uint64_t i,
	  char code)
{
	const uint64_t MIN_LEN = 16;
	char key_[16], val_[16];
	uint64_t j, h;

	assert( MIN_LEN < key_len );
	assert( MIN_LEN < val_len );

	srand((int)i + 100);
	h = ((uint64_t)rand() << 32) + (uint64_t)rand();
	(*key_len_) = MIN_LEN + (h % (key_len - MIN_LEN));
	(*val_len_) = MIN_LEN + (h % (val_len - MIN_LEN));
	for (j=0; j<(*key_len_); ++j) {
		key[j] = (char)(h % 256);
	}
	for (j=0; j<(*val_len_); ++j) {
		val[j] = (char)(h % 256);
	}
	safe_sprintf(key_, MIN_LEN, "k%lu", (unsigned long)i);
	safe_sprintf(val_, MIN_LEN, "%c%lu", code, (unsigned long)i);
	memmove(key + (*key_len_) - MIN_LEN, key_, safe_strlen(key_));
	memmove(val + (*val_len_) - MIN_LEN, val_, safe_strlen(val_));
}

static int
read_write(const uint64_t N, const uint64_t K, const uint64_t V)
{
	uint64_t i, j, key_len, val_len, val_len_;
	void *key, *val, *val_;
	struct kvdb *kvdb;

	key = val = val_ = NULL;
	if (!(kvdb = open_fresh())) {
		TRACE(0);
		return -1;
	}
	if (!(key = malloc(K)) || !(val = malloc(V)) || !(val_ = malloc(V))) {
		kvdb_close(kvdb);
		FREE(key);
		FREE(val);
		FREE(val_);
		TRACE("out of memory");
		return -1;
	}

	/* insert */

	for (i=0; i<N; ++i) {
		mk_object(key, val, K, V, &key_len, &val_len, i, 'i');
		val_len_ = V;
		if (kvdb_insert(kvdb, key, key_len, val, val_len) ||
		    kvdb_lookup(kvdb, key, key_len, val_, &val_len_) ||
		    (val_len != val_len_) ||
		    memcmp(val, val_, val_len_) ||
		    ((i + 1) != kvdb_size(kvdb)) ||
		    (0 != kvdb_waste(kvdb))) {
			kvdb_close(kvdb);
			FREE(key);
			FREE(val);
			FREE(val_);
			TRACE("software");
			return -1;
		}
	}

	/* lookup */

	for (i=0; i<N; ++i) {
		j = rand() % N;
		mk_object(key, val, K, V, &key_len, &val_len, j, 'i');
		val_len_ = V;
		if (kvdb_lookup(kvdb, key, key_len, val_, &val_len_) ||
		    (val_len != val_len_) ||
		    memcmp(val, val_, val_len_) ||
		    (N != kvdb_size(kvdb)) ||
		    (0 != kvdb_waste(kvdb))) {
			kvdb_close(kvdb);
			FREE(key);
			FREE(val);
			FREE(val_);
			TRACE("software");
			return -1;
		}
	}
	kvdb_close(kvdb);
	FREE(key);
	FREE(val);
	FREE(val_);
	return 0;
}

static int read_write_large(void)  { return read_write(1234, 1234, 1234); }
static int read_write_small(void)  { return read_write(1234,  123,  123); }
static int read_write_single(void) { return read_write(   1,   23,   23); }

static int
heavy_rewrite(void)
{
	const char * const KEY = "KEY";
	uint64_t i, n, val_len_;
	char val[64], val_[64];
	struct kvdb *kvdb;

	n = 9876;
	if (!(kvdb = open_fresh())) {
		TRACE(0);
		return -1;
	}
	for (i=0; i<n; ++i) {
		safe_sprintf(val, sizeof (val), "v%lu", (unsigned long)i);
		val_len_ = sizeof (val_);
		if (kvdb_update(kvdb, KEY, SLEN(KEY), val, SLEN(val)) ||
		    kvdb_lookup(kvdb, KEY, SLEN(KEY), val_, &val_len_) ||
		    (SLEN(val) != val_len_) ||
		    memcmp(val, val_, val_len_) ||
		    (1 != kvdb_size(kvdb)) ||
		    (i != kvdb_waste(kvdb))) {
			kvdb_close(kvdb);
			TRACE("software");
			return -1;
		}
	}
	kvdb_close(kvdb);
	return 0;
}

static int
basic_logic(void)
{
	const char * const KEY = "KEY";
	const char * const VAL1 = "VAL";
	const char * const VAL2 = "val2";
	const char * const VAL3 = "val2VAL";
	struct kvdb *kvdb;
	uint64_t val_len;
	char val[32];

	if (!(kvdb = open_fresh())) {
		TRACE(0);
		return -1;
	}
	if ((0 != kvdb_size(kvdb)) || (0 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* invalid lookup */

	val_len = 0;
	if ((+1 != kvdb_lookup(kvdb, KEY, SLEN(KEY), 0, 0)) ||
	    (+1 != kvdb_lookup(kvdb, KEY, SLEN(KEY), 0, &val_len)) ||
	    (+1 != kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len)) ||
	    (0 != kvdb_size(kvdb)) ||
	    (0 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* invalid replace */

	if ((+1 != kvdb_replace(kvdb, KEY, SLEN(KEY), VAL1, SLEN(VAL1))) ||
	    (0 != kvdb_size(kvdb)) ||
	    (0 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* insert, lookup, re-insert, lookup */

	val_len = sizeof (val);
	if (kvdb_insert(kvdb, KEY, SLEN(KEY), VAL1, SLEN(VAL1)) ||
	    kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL1) != val_len) ||
	    memcmp(VAL1, val, val_len) ||
	    (+1 != kvdb_insert(kvdb, KEY, SLEN(KEY), VAL1, SLEN(VAL1))) ||
	    kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL1) != val_len) ||
	    memcmp(VAL1, val, val_len) ||
	    (1 != kvdb_size(kvdb)) ||
	    (0 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* replace, lookup, re-insert, lookup */

	val_len = sizeof (val);
	if (kvdb_replace(kvdb, KEY, SLEN(KEY), VAL2, SLEN(VAL2)) ||
	    kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL2) != val_len) ||
	    memcmp(VAL2, val, val_len) ||
	    (+1 != kvdb_insert(kvdb, KEY, SLEN(KEY), VAL2, SLEN(VAL2))) ||
	    kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL2) != val_len) ||
	    memcmp(VAL2, val, val_len) ||
	    (1 != kvdb_size(kvdb)) ||
	    (1 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* update, lookup, re-insert, lookup */

	val_len = sizeof (val);
	if (kvdb_update(kvdb, KEY, SLEN(KEY), VAL3, SLEN(VAL3)) ||
	    kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL3) != val_len) ||
	    memcmp(VAL3, val, val_len) ||
	    (+1 != kvdb_insert(kvdb, KEY, SLEN(KEY), VAL3, SLEN(VAL3))) ||
	    kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL3) != val_len) ||
	    memcmp(VAL3, val, val_len) ||
	    (1 != kvdb_size(kvdb)) ||
	    (2 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* lookup */

	val_len = sizeof (val);
	if (kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL3) != val_len) ||
	    memcmp(VAL3, val, val_len) ||
	    (1 != kvdb_size(kvdb)) ||
	    (2 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* remove */

	val_len = sizeof (val);
	if (kvdb_remove(kvdb, KEY, SLEN(KEY), val, &val_len) ||
	    (SLEN(VAL3) != val_len) ||
	    memcmp(VAL3, val, val_len) ||
	    (+1 != kvdb_lookup(kvdb, KEY, SLEN(KEY), val, &val_len)) ||
	    (0 != kvdb_size(kvdb)) ||
	    (3 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);
	return 0;
}

/**
 * Small save/restore test: mix every mutation, close, reopen and check that
 * the values, size and waste all survive; then mutate more and repeat.
 */

static int
persist_basic(void)
{
	const char * const KEY1 = "key1";
	const char * const KEY2 = "key2";
	const char * const KEY3 = "key3";
	struct kvdb *kvdb;
	uint64_t val_len;
	char val[32];

	if (!(kvdb = open_fresh())) {
		TRACE(0);
		return -1;
	}
	if (kvdb_insert(kvdb, KEY1, SLEN(KEY1), "one", 4) ||
	    kvdb_insert(kvdb, KEY2, SLEN(KEY2), "two", 4) ||
	    kvdb_insert(kvdb, KEY3, SLEN(KEY3), "three", 6) ||
	    kvdb_replace(kvdb, KEY1, SLEN(KEY1), "uno", 4) ||
	    kvdb_update(kvdb, KEY2, SLEN(KEY2), "dos", 4) ||
	    kvdb_remove(kvdb, KEY3, SLEN(KEY3), 0, 0) ||
	    (2 != kvdb_size(kvdb)) ||
	    (3 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);

	/* restored state must match exactly, removed key stays removed */

	if (!(kvdb = kvdb_open(PATHNAME))) {
		TRACE(0);
		return -1;
	}
	val_len = sizeof (val);
	if ((2 != kvdb_size(kvdb)) ||
	    (3 != kvdb_waste(kvdb)) ||
	    kvdb_lookup(kvdb, KEY1, SLEN(KEY1), val, &val_len) ||
	    (4 != val_len) || memcmp("uno", val, val_len) ||
	    kvdb_lookup(kvdb, KEY2, SLEN(KEY2), val, &val_len) ||
	    (4 != val_len) || memcmp("dos", val, val_len) ||
	    (+1 != kvdb_lookup(kvdb, KEY3, SLEN(KEY3), val, &val_len)) ||
	    (+1 != kvdb_replace(kvdb, KEY3, SLEN(KEY3), "x", 2))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}

	/* the restored database stays fully usable: re-add the removed key */

	if (kvdb_insert(kvdb, KEY3, SLEN(KEY3), "tres", 5) ||
	    (+1 != kvdb_insert(kvdb, KEY1, SLEN(KEY1), "x", 2)) ||
	    (3 != kvdb_size(kvdb)) ||
	    (3 != kvdb_waste(kvdb))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);

	/* second restore: state saved by a run that itself was restored */

	if (!(kvdb = kvdb_open(PATHNAME))) {
		TRACE(0);
		return -1;
	}
	val_len = sizeof (val);
	if ((3 != kvdb_size(kvdb)) ||
	    (3 != kvdb_waste(kvdb)) ||
	    kvdb_lookup(kvdb, KEY3, SLEN(KEY3), val, &val_len) ||
	    (5 != val_len) || memcmp("tres", val, val_len)) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);
	return 0;
}

/**
 * An empty database must restore as empty (and still be usable), and a
 * format must really erase previously saved data.
 */

static int
persist_empty(void)
{
	const char * const KEY = "KEY";
	struct kvdb *kvdb;

	if (!(kvdb = open_fresh())) {
		TRACE(0);
		return -1;
	}
	kvdb_close(kvdb);
	if (!(kvdb = kvdb_open(PATHNAME)) ||
	    (0 != kvdb_size(kvdb)) ||
	    (0 != kvdb_waste(kvdb)) ||
	    kvdb_insert(kvdb, KEY, SLEN(KEY), "v", 2)) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);
	if (kvdb_format(PATHNAME) ||
	    !(kvdb = kvdb_open(PATHNAME)) ||
	    (0 != kvdb_size(kvdb)) ||
	    (+1 != kvdb_lookup(kvdb, KEY, SLEN(KEY), 0, 0))) {
		kvdb_close(kvdb);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);
	return 0;
}

/**
 * Large save/restore test with big, varying records that span many blocks.
 * Phase 1: insert N, update the even ones, remove every fifth; close.
 * Phase 2: reopen, verify everything, add more keys; close.
 * Phase 3: reopen, verify everything again.
 */

#define N 1234
#define K 1234
#define V 1234

static int
verify(struct kvdb *kvdb, uint64_t n, uint64_t size, uint64_t waste)
{
	uint64_t i, key_len, val_len, val_len_;
	void *key, *val, *val_;
	int rc, expect;

	key = malloc(K);
	val = malloc(V);
	val_ = malloc(V);
	rc = (!key || !val || !val_ ||
	      (size != kvdb_size(kvdb)) ||
	      (waste != kvdb_waste(kvdb))) ? -1 : 0;
	for (i=0; !rc && (i<n); ++i) {

		/* removed ? (+1)  updated ? (u...)  untouched ? (i...) */

		expect = (N > i && !(i % 5)) ? +1 : 0;
		mk_object(key, val, K, V, &key_len, &val_len, i,
			  (N > i && !(i % 2)) ? 'u' : 'i');
		val_len_ = V;
		if (expect != kvdb_lookup(kvdb, key, key_len, val_, &val_len_) ||
		    (!expect && ((val_len != val_len_) ||
				 memcmp(val, val_, val_len_)))) {
			rc = -1;
		}
	}
	FREE(key);
	FREE(val);
	FREE(val_);
	if (rc) {
		TRACE("software");
	}
	return rc;
}

static int
persist_large(void)
{
	uint64_t i, key_len, val_len, size, waste;
	void *key, *val;
	struct kvdb *kvdb;
	int rc;

	key = malloc(K);
	val = malloc(V);
	if (!key || !val || !(kvdb = open_fresh())) {
		FREE(key);
		FREE(val);
		TRACE("software");
		return -1;
	}

	/* phase 1 */

	rc = 0;
	for (i=0; !rc && (i<N); ++i) {
		mk_object(key, val, K, V, &key_len, &val_len, i, 'i');
		rc = kvdb_insert(kvdb, key, key_len, val, val_len);
	}
	for (i=0; !rc && (i<N); i+=2) {
		mk_object(key, val, K, V, &key_len, &val_len, i, 'u');
		rc = kvdb_update(kvdb, key, key_len, val, val_len);
	}
	for (i=0; !rc && (i<N); i+=5) {
		mk_object(key, val, K, V, &key_len, &val_len, i, 'u');
		rc = kvdb_remove(kvdb, key, key_len, 0, 0);
	}
	size = N - (N + 4) / 5;
	waste = (N + 1) / 2 + (N + 4) / 5;
	if (rc || verify(kvdb, N, size, waste)) {
		kvdb_close(kvdb);
		FREE(key);
		FREE(val);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);

	/* phase 2: restored state, then keep going */

	if (!(kvdb = kvdb_open(PATHNAME)) || verify(kvdb, N, size, waste)) {
		kvdb_close(kvdb);
		FREE(key);
		FREE(val);
		TRACE("software");
		return -1;
	}
	for (i=N; !rc && (i<(N+100)); ++i) {
		mk_object(key, val, K, V, &key_len, &val_len, i, 'i');
		rc = kvdb_insert(kvdb, key, key_len, val, val_len);
	}
	size += 100;
	if (rc || verify(kvdb, N + 100, size, waste)) {
		kvdb_close(kvdb);
		FREE(key);
		FREE(val);
		TRACE("software");
		return -1;
	}
	kvdb_close(kvdb);

	/* phase 3: state saved by a restored run */

	rc = (!(kvdb = kvdb_open(PATHNAME)) ||
	      verify(kvdb, N + 100, size, waste)) ? -1 : 0;
	kvdb_close(kvdb);
	FREE(key);
	FREE(val);
	return rc;
}

int
main(int argc, char *argv[])
{
	if (2 != argc) {
		printf("usage: %s block-device\n", argv[0]);
		return -1;
	}

	/* initialize */

	PATHNAME = argv[1];
	term_init(0);

	/* prelude */

	term_bold();
	term_color(TERM_COLOR_BLUE);
	printf("---------- TEST BEG ----------\n");
	term_reset();

	/* test */

	TEST(basic_logic, "basic_logic");
	TEST(heavy_rewrite, "heavy_rewrite");
	TEST(read_write_single, "read_write_single");
	TEST(read_write_small, "read_write_small");
	TEST(read_write_large, "read_write_large");
	TEST(persist_empty, "persist_empty");
	TEST(persist_basic, "persist_basic");
	TEST(persist_large, "persist_large");

	/* postlude */

	term_bold();
	term_color(TERM_COLOR_BLUE);
	printf("---------- TEST END ----------\n");
	term_reset();
	return 0;
}
