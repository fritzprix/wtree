/*
 * test_same_thread.c — sanity check: allocate/free on the SAME thread.
 *
 * Baseline for issue #9 (fritzprix/wtree): verifies that the allocator's
 * basic malloc/free paths work at all before testing cross-thread frees.
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "yamalloc.h"

#define N_SMALL 512
#define N_LARGE 64
#define SMALL_SZ 16
#define LARGE_SZ 4096

static void* small_ptrs[N_SMALL];
static void* large_ptrs[N_LARGE];

static int test_small_roundtrip(void) {
	for(int i = 0; i < N_SMALL; i++) {
		small_ptrs[i] = yam_malloc(SMALL_SZ);
		if(!small_ptrs[i]) { printf("FAIL: yam_malloc(%d) returned NULL\n", SMALL_SZ); return -1; }
		memset(small_ptrs[i], (int)(i & 0xff), SMALL_SZ);
	}
	for(int i = 0; i < N_SMALL; i++) {
		unsigned char* p = (unsigned char*) small_ptrs[i];
		for(int j = 0; j < SMALL_SZ; j++) {
			if(p[j] != (unsigned char)(i & 0xff)) {
				printf("FAIL: small chunk %d corrupted at byte %d\n", i, j);
				return -1;
			}
		}
	}
	for(int i = 0; i < N_SMALL; i++) yam_free(small_ptrs[i]);
	printf("PASS: small (%d B x %d) alloc/free same-thread\n", SMALL_SZ, N_SMALL);
	return 0;
}

static int test_large_roundtrip(void) {
	for(int i = 0; i < N_LARGE; i++) {
		large_ptrs[i] = yam_malloc(LARGE_SZ);
		if(!large_ptrs[i]) { printf("FAIL: yam_malloc(%d) returned NULL\n", LARGE_SZ); return -1; }
		memset(large_ptrs[i], (int)(i & 0xff), LARGE_SZ);
	}
	for(int i = 0; i < N_LARGE; i++) {
		unsigned char* p = (unsigned char*) large_ptrs[i];
		for(int j = 0; j < LARGE_SZ; j++) {
			if(p[j] != (unsigned char)(i & 0xff)) {
				printf("FAIL: large chunk %d corrupted at byte %d\n", i, j);
				return -1;
			}
		}
	}
	for(int i = 0; i < N_LARGE; i++) yam_free(large_ptrs[i]);
	printf("PASS: large (%d B x %d) alloc/free same-thread\n", LARGE_SZ, N_LARGE);
	return 0;
}

static int test_realloc_memalign(void) {
	void* p = yam_malloc(64);
	memset(p, 0x5a, 64);
	p = yam_realloc(p, 512);
	if(!p) { printf("FAIL: realloc returned NULL\n"); return -1; }
	for(int i = 0; i < 64; i++) {
		if(((unsigned char*)p)[i] != 0x5a) { printf("FAIL: realloc lost data\n"); return -1; }
	}
	yam_free(p);

	/* small (quantum) chunk realloc must preserve contents (issue: the
	 * quantum size lookup used to return 0, so realloc copied nothing) */
	void* s = yam_malloc(16);
	if(!s) { printf("FAIL: small malloc for realloc test\n"); return -1; }
	memset(s, 0xa5, 16);
	void* s2 = yam_realloc(s, 32);
	if(!s2) { printf("FAIL: small realloc returned NULL\n"); return -1; }
	for(int i = 0; i < 16; i++) {
		if(((unsigned char*)s2)[i] != 0xa5) {
			printf("FAIL: small realloc lost data (byte %d = %02x)\n", i, ((unsigned char*)s2)[i]);
			return -1;
		}
	}
	yam_free(s2);

	/* quantum chunk size query on the owning thread */
	void* q = yam_malloc(12);
	size_t qsz = yam_malloc_size(q);
	if(qsz < 12) { printf("FAIL: quantum malloc_size wrong (%zu < 12)\n", qsz); return -1; }
	yam_free(q);

	void* m = yam_memalign(64, 128);
	if(!m) { printf("FAIL: memalign returned NULL\n"); return -1; }
	if(((size_t) m) % 64 != 0) { printf("FAIL: memalign alignment wrong\n"); return -1; }
	memset(m, 0x3c, 128);
	yam_free(m);
	printf("PASS: realloc + memalign + malloc_size same-thread\n");
	return 0;
}

int main(int argc, char** argv) {
	const char* which = (argc > 1) ? argv[1] : "all";
	if(!strcmp(which, "all") || !strcmp(which, "small")) {
		if(test_small_roundtrip()) return 1;
	}
	if(!strcmp(which, "all") || !strcmp(which, "large")) {
		if(test_large_roundtrip()) return 1;
	}
	if(!strcmp(which, "all") || !strcmp(which, "misc")) {
		if(test_realloc_memalign()) return 1;
	}
	printf("ALL SELECTED TESTS PASSED (%s)\n", which);
	return 0;
}
