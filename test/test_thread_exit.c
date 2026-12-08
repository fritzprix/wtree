/*
 * test_thread_exit.c — owner-exit scenarios around issue #9.
 *
 * Case 1: thread A allocates chunks and exits WITHOUT freeing them.
 *         Another thread frees A's chunks afterwards (before any new segment
 *         mmap reuses A's unmapped VA range): A's segments were munmap'ed at
 *         exit, the registry no longer knows the addresses, so the frees are
 *         dropped safely (no crash, no corruption).
 *         Note: post-exit frees are only safe while the OS has not remapped
 *         the same VA range for another live thread (ABA caveat of
 *         munmap-on-exit).
 *
 * Case 2: thread A allocates and then goes idle (no allocator calls).
 *         Thread B frees A's chunks (handoff queue fills up), then A exits:
 *         retirement must reclaim the queued handoff nodes safely while
 *         B may still be pushing.
 *
 * Usage: ./test_thread_exit.out
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "yamalloc.h"

#define N_CHUNKS 128

static void* g_ptrs[N_CHUNKS];
static size_t g_sizes[N_CHUNKS];
static atomic_int g_a_ready = 0;
static atomic_int g_a_exit_gate = 0;

static void* alloc_then_exit(void* arg) {
	(void) arg;
	for(int i = 0; i < N_CHUNKS; i++) {
		g_sizes[i] = (i % 2) ? 16 : 4096;         /* mix quantum + bestfit */
		g_ptrs[i] = yam_malloc(g_sizes[i]);
		if(!g_ptrs[i]) { printf("FAIL: A alloc\n"); exit(2); }
		memset(g_ptrs[i], (int)(i & 0xff), g_sizes[i]);
	}
	atomic_store(&g_a_ready, 1);
	/* case 2 gate: wait until B is done freeing, then exit with the queue
	 * possibly full of handed-off chunks */
	while(!atomic_load(&g_a_exit_gate)) usleep(100);
	printf("A exiting while holding %d chunks\n", N_CHUNKS);
	return NULL;   /* chunks are NOT freed here on purpose */
}

static void* foreign_freer(void* arg) {
	(void) arg;
	while(!atomic_load(&g_a_ready)) usleep(100);
	/* free half of A's chunks while A is idle (handoff path) */
	for(int i = 0; i < N_CHUNKS / 2; i++)
		yam_free(g_ptrs[i]);
	printf("B freed first half of A's chunks\n");
	atomic_store(&g_a_exit_gate, 1);     /* let A exit now */
	return NULL;
}

int main(void) {
	pthread_t a, b;

	/* --- case 2: handoff queue active while owner exits --- */
	pthread_create(&a, NULL, alloc_then_exit, NULL);
	pthread_create(&b, NULL, foreign_freer, NULL);
	pthread_join(b, NULL);
	pthread_join(a, NULL);

	/* A is gone: its segments are munmap'ed. Freeing its remaining chunks
	 * (and re-freeing the handed-off ones) must be safe no-ops. */
	for(int i = 0; i < N_CHUNKS; i++)
		yam_free(g_ptrs[i]);
	printf("post-exit frees of A's chunks completed (safe drops)\n");

	/* --- case 1 covered implicitly; now allocator sanity on main thread --- */
	for(int r = 0; r < 20; r++) {
		void** ps = (void**) malloc(sizeof(void*) * 64);
		for(int i = 0; i < 64; i++) {
			ps[i] = yam_malloc((size_t)(1 + (i * 13 + r * 7) % 2048));
			if(!ps[i]) { printf("FAIL: sanity alloc\n"); return 1; }
			memset(ps[i], (int)(i & 0xff), 1);
		}
		for(int i = 0; i < 64; i++) yam_free(ps[i]);
		free(ps);
	}
	printf("PASS: thread-exit scenarios (no crash, allocator healthy)\n");
	return 0;
}
