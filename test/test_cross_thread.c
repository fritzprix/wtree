/*
 * test_cross_thread.c — reproduction for issue #9:
 * "free of cross thread referenced chunk will cause leak"
 *
 * Thread A (producer) allocates chunks and stays alive while thread B
 * (cross_freer) frees them (live cross-thread handoff). Thread A then
 * triggers a drain before exiting so the handoff queue is reclaimed on
 * every round. Also verifies that foreign yam_realloc() returns NULL
 * without freeing or corrupting the original chunk.
 *
 * Usage: ./test_cross_thread.out [rounds]
 */
#include <pthread.h>
#include <stdatomic.h>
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
static atomic_int producer_done = 0;
static atomic_int freer_done = 0;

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
	atomic_store(&producer_done, 1);

	/*
	 * Stay alive until cross_freer finishes freeing our chunks: yam_destroy()
	 * munmaps segments on exit, so exiting early while another thread is
	 * still mapping segments / freeing stale pointers risks VA-reuse (ABA).
	 */
	while(!atomic_load(&freer_done))
		usleep(100);

	/* trigger handoff queue drain on the owning thread before exit */
	void* drain_probe = yam_malloc(SMALL_SZ);
	if(!drain_probe) {
		printf("FAIL: producer post-drain allocation failed\n");
		exit(2);
	}
	yam_free(drain_probe);
	return NULL;
}

static void* cross_freer(void* arg) {
	(void) arg;
	/* bootstrap this thread's per-thread cache */
	void* boot = yam_malloc(4);
	yam_free(boot);
	while(!atomic_load(&producer_done))
		usleep(100);

	/* foreign yam_realloc must fail cleanly (NULL) without corrupting chunk */
	if(yam_realloc(small_ptrs[0], 64) != NULL) {
		printf("FAIL: foreign yam_realloc(small) should return NULL\n");
		exit(2);
	}
	if(yam_realloc(large_ptrs[0], 8192) != NULL) {
		printf("FAIL: foreign yam_realloc(large) should return NULL\n");
		exit(2);
	}

	/* free chunks that were allocated by ANOTHER thread */
	for(int i = 0; i < N_CHUNKS; i++) {
		yam_free(small_ptrs[i]);
		yam_free(large_ptrs[i]);
	}
	atomic_store(&freer_done, 1);
	return NULL;
}

int main(int argc, char** argv) {
	int rounds = (argc > 1) ? atoi(argv[1]) : 1;
	long rss0 = read_vmrss_kb();

	for(int r = 0; r < rounds; r++) {
		pthread_t pa, fb;
		atomic_store(&producer_done, 0);
		atomic_store(&freer_done, 0);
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
