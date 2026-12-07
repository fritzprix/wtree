/*
 * test_cross_thread.c — reproduction for issue #9:
 * "free of cross thread referenced chunk will cause leak"
 *
 * Thread A allocates chunks; thread B frees them. The current (buggy)
 * implementation has no ownership tracking, so a foreign chunk is routed
 * into the freeing thread's own allocator, which either corrupts the heap,
 * aborts ("Heap corrupted"/"invalid chunk"), or silently leaks.
 *
 * Usage: ./test_cross_thread.out [rounds]
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include "yamalloc.h"

#define N_CHUNKS   256
#define SMALL_SZ   16
#define LARGE_SZ   4096

static void* small_ptrs[N_CHUNKS];
static void* large_ptrs[N_CHUNKS];
static volatile int producer_done = 0;

static long read_vmrss_kb(void) {
	FILE* f = fopen("/proc/self/status", "r");
	if(!f) return -1;
	char line[256];
	long rss = -1;
	while(fgets(line, sizeof(line), f)) {
		if(strncmp(line, "VmRSS:", 6) == 0) {
			sscanf(line + 6, "%ld", &rss);
			break;
		}
	}
	fclose(f);
	return rss;
}

static void* producer(void* arg) {
	(void) arg;
	for(int i = 0; i < N_CHUNKS; i++) {
		small_ptrs[i] = yam_malloc(SMALL_SZ);
		large_ptrs[i] = yam_malloc(LARGE_SZ);
		if(!small_ptrs[i] || !large_ptrs[i]) {
			printf("FAIL: producer allocation failed at %d\n", i);
			exit(2);
		}
		memset(small_ptrs[i], (int)(i & 0xff), SMALL_SZ);
		memset(large_ptrs[i], (int)(i & 0xff), LARGE_SZ);
	}
	producer_done = 1;
	return NULL;
}

static void* cross_freer(void* arg) {
	(void) arg;
	/* bootstrap this thread's per-thread cache (yam_free aborts otherwise) */
	void* boot = yam_malloc(4);
	yam_free(boot);
	while(!producer_done) usleep(100);
	/* free chunks that were allocated by ANOTHER thread */
	for(int i = 0; i < N_CHUNKS; i++) {
		yam_free(small_ptrs[i]);
		yam_free(large_ptrs[i]);
	}
	return NULL;
}

int main(int argc, char** argv) {
	int rounds = (argc > 1) ? atoi(argv[1]) : 1;
	long rss0 = read_vmrss_kb();

	for(int r = 0; r < rounds; r++) {
		pthread_t pa, fb;
		producer_done = 0;
		if(pthread_create(&pa, NULL, producer, NULL)) { printf("FAIL: pthread_create\n"); return 2; }
		if(pthread_create(&fb, NULL, cross_freer, NULL)) { printf("FAIL: pthread_create\n"); return 2; }
		pthread_join(pa, NULL);
		pthread_join(fb, NULL);
	}

	long rss1 = read_vmrss_kb();
	printf("cross-thread free completed: rounds=%d rss %ld kB -> %ld kB\n", rounds, rss0, rss1);
	if(rounds > 1 && rss1 > rss0 + 64 * 1024) {
		printf("FAIL: suspicious memory growth (%ld kB) — possible leak\n", rss1 - rss0);
		return 1;
	}
	printf("PASS: cross-thread free did not crash or abort\n");
	return 0;
}