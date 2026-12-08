/*
 * test_cross_thread_stress.c — stress test for the issue #9 fix.
 *
 * Scenario:
 *   - N owner threads allocate mixed-size chunks (quantum + bestfit), fill
 *     them with a verifiable pattern and publish them to a global registry.
 *   - M foreign threads concurrently free random chunks owned by OTHER
 *     threads (cross-thread free). Owners keep allocating/freeing their own
 *     chunks in the meantime, which exercises the handoff-queue drain path.
 *   - One owner exits early WITHOUT freeing its chunks; foreign threads keep
 *     freeing its chunks while it is alive and after it is gone (the chunks
 *     die with the owner's munmap'ed segments - frees must be dropped safely).
 *   - After the foreign threads stop, every live owner verifies (in a quiescent
 *     phase) that its still-alive chunks are byte-intact. A broken cross-thread
 *     free path shows up as pattern mismatches, crashes or heap aborts.
 *
 * Usage: ./test_cross_thread_stress.out
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "yamalloc.h"

#define MAX_CHUNKS        8192
#define N_OWNERS          3
#define N_FOREIGN         3
#define BATCH_SMALL       64
#define BATCH_LARGE       8
#define EARLY_EXIT_OWNER  (N_OWNERS - 1)   /* last owner exits early */

typedef struct {
	void*			 ptr;
	size_t			 sz;
	int				 owner;
	unsigned		 pat_seed;
	atomic_int		 freed;           /* 0=live 1=externally freed 2=orphaned */
} reg_entry_t;

static reg_entry_t	 g_chunks[MAX_CHUNKS];
static int			 g_chunk_cnt = 0;               /* guarded by g_reg_lock */
static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int	 g_stop = 0;
static atomic_int	 g_live_bootstrapped = 0;
static atomic_int	 g_owners_done = 0;
static atomic_int	 g_foreign_done = 0;
static atomic_int	 g_free_count = 0;
static atomic_int	 g_verified_count = 0;
static atomic_int	 g_verify_errors = 0;

static long read_vmrss_kb(void) {
	FILE* f = fopen("/proc/self/status", "r");
	if(!f) return -1;
	char line[256];
	long rss = -1;
	while(fgets(line, sizeof(line), f)) {
		if(strncmp(line, "VmRSS:", 6) == 0) { sscanf(line + 6, "%ld", &rss); break; }
	}
	fclose(f);
	return rss;
}

static void publish(void* ptr, size_t sz, int owner, unsigned pat_seed) {
	pthread_mutex_lock(&g_reg_lock);
	if(g_chunk_cnt < MAX_CHUNKS) {
		g_chunks[g_chunk_cnt].ptr = ptr;
		g_chunks[g_chunk_cnt].sz = sz;
		g_chunks[g_chunk_cnt].owner = owner;
		g_chunks[g_chunk_cnt].pat_seed = pat_seed;
		atomic_store(&g_chunks[g_chunk_cnt].freed, 0);
		g_chunk_cnt++;
	}
	pthread_mutex_unlock(&g_reg_lock);
}

static void fill_pattern(void* p, size_t sz, unsigned seed) {
	unsigned char* b = (unsigned char*) p;
	for(size_t i = 0; i < sz; i++)
		b[i] = (unsigned char)((seed * 131u + i * 17u + 0x5a) & 0xff);
}

static int check_pattern(void* p, size_t sz, unsigned seed) {
	unsigned char* b = (unsigned char*) p;
	for(size_t i = 0; i < sz; i++) {
		unsigned char want = (unsigned char)((seed * 131u + i * 17u + 0x5a) & 0xff);
		if(b[i] != want) return 0;
	}
	return 1;
}

static void* owner_thread(void* arg) {
	int tid = *(int*) arg;
	unsigned pat_base = (unsigned)(tid + 1) * 7919u;
	unsigned rng = 0x1234567u + (unsigned) tid * 97u;
	int is_early = (tid == EARLY_EXIT_OWNER);

	for(int round = 0; round < 3 && !(is_early && atomic_load(&g_stop)); round++) {
		void** smalls = (void**) malloc(sizeof(void*) * BATCH_SMALL);
		void** larges = (void**) malloc(sizeof(void*) * BATCH_LARGE);
		size_t* ssz = (size_t*) malloc(sizeof(size_t) * BATCH_SMALL);
		size_t* ls = (size_t*) malloc(sizeof(size_t) * BATCH_LARGE);

		for(int i = 0; i < BATCH_SMALL; i++) {
			size_t sz = (size_t)(2 + rand_r(&rng) % 31);         /* 2..32: quantum path */
			unsigned ps = pat_base + (unsigned) i;
			smalls[i] = yam_malloc(sz);
			ssz[i] = sz;
			if(!smalls[i]) { printf("FAIL: owner %d small alloc\n", tid); exit(2); }
			fill_pattern(smalls[i], sz, ps);
			publish(smalls[i], sz, tid, ps);
		}
		for(int i = 0; i < BATCH_LARGE; i++) {
			size_t sz = (size_t)(33 + rand_r(&rng) % 8192);       /* >32: bestfit path */
			unsigned ps = pat_base + 100000u + (unsigned) i;
			larges[i] = yam_malloc(sz);
			ls[i] = sz;
			if(!larges[i]) { printf("FAIL: owner %d large alloc\n", tid); exit(2); }
			fill_pattern(larges[i], sz, ps);
			publish(larges[i], sz, tid, ps);
		}

		if(!is_early && round == 0)
			atomic_fetch_add(&g_live_bootstrapped, 1);

		/* churn own allocations: this drains the foreign handoff queue */
		for(int it = 0; it < 3000 && !atomic_load(&g_stop); it++) {
			void* c1 = yam_malloc((size_t)(1 + rand_r(&rng) % 64));
			void* c2 = yam_malloc((size_t)(64 + rand_r(&rng) % 4096));
			if(c1) { memset(c1, (int)(it & 0xff), 1); yam_free(c1); }
			if(c2) { memset(c2, (int)(it & 0xff), 1); yam_free(c2); }
		}

		free(smalls); free(larges); free(ssz); free(ls);
	}

	if(is_early) {
		/*
		 * Wait until all live owners have bootstrapped their initial segments
		 * so their bootstrap mmaps cannot reuse this thread's VA range after
		 * munmap-on-exit. Leave un-freed chunks at freed == 0 so foreign
		 * threads continue claiming and freeing them AFTER this thread exits
		 * (exercising the post-exit safe-drop path under concurrency).
		 */
		while(atomic_load(&g_live_bootstrapped) < (N_OWNERS - 1))
			usleep(100);
		printf("early-exit owner %d finished (chunks left allocated, thread gone)\n", tid);
		return NULL;
	}

	/* live owners: wait until ALL foreign threads are gone, then verify */
	while(atomic_load(&g_foreign_done) < N_FOREIGN)
		usleep(100);

	int verified = 0;
	pthread_mutex_lock(&g_reg_lock);
	for(int i = 0; i < g_chunk_cnt; i++) {
		if(g_chunks[i].owner != tid) continue;
		if(atomic_load(&g_chunks[i].freed) != 0) continue;
		if(!check_pattern(g_chunks[i].ptr, g_chunks[i].sz, g_chunks[i].pat_seed)) {
			atomic_fetch_add(&g_verify_errors, 1);
			printf("FAIL: owner %d chunk %p corrupted (sz %zu)\n",
					tid, g_chunks[i].ptr, g_chunks[i].sz);
		} else {
			verified++;
		}
		/* free the surviving chunk through the normal path */
		yam_free(g_chunks[i].ptr);
		atomic_store(&g_chunks[i].freed, 1);
	}
	pthread_mutex_unlock(&g_reg_lock);
	printf("owner %d verified %d surviving chunks\n", tid, verified);
	atomic_fetch_add(&g_verified_count, verified);
	atomic_fetch_add(&g_owners_done, 1);
	return NULL;
}

static void* foreign_thread(void* arg) {
	int fid = *(int*) arg;
	unsigned rng = 987654321u + (unsigned) fid * 2654435761u;
	while(!atomic_load(&g_stop)) {
		int n;
		pthread_mutex_lock(&g_reg_lock);
		n = g_chunk_cnt;
		pthread_mutex_unlock(&g_reg_lock);
		if(n <= 0) { usleep(200); continue; }

		int idx = (int)(rand_r(&rng) % (unsigned) n);
		int expect = 0;
		int claimed = 0;
		void* ptr = NULL;
		pthread_mutex_lock(&g_reg_lock);
		/* Leave a subset of live-owner chunks un-freed so the quiescent
		 * verification phase actually runs check_pattern() on survivors. */
		if((idx % 4 != 0) || g_chunks[idx].owner == EARLY_EXIT_OWNER) {
			claimed = atomic_compare_exchange_strong(&g_chunks[idx].freed, &expect, 1);
			if(claimed) ptr = g_chunks[idx].ptr;
		}
		pthread_mutex_unlock(&g_reg_lock);
		if(!claimed) continue;

		yam_free(ptr);          /* <-- cross-thread free (the issue #9 path) */
		atomic_fetch_add(&g_free_count, 1);
	}
	atomic_fetch_add(&g_foreign_done, 1);
	return NULL;
}

int main(void) {
	int owners[N_OWNERS];
	int foreign_ids[N_FOREIGN];
	pthread_t otid[N_OWNERS], ftid[N_FOREIGN], early_tid;

	long rss0 = read_vmrss_kb();

	for(int i = 0; i < N_FOREIGN; i++) {
		foreign_ids[i] = i;
		pthread_create(&ftid[i], NULL, foreign_thread, &foreign_ids[i]);
	}

	owners[EARLY_EXIT_OWNER] = EARLY_EXIT_OWNER;
	pthread_create(&early_tid, NULL, owner_thread, &owners[EARLY_EXIT_OWNER]);

	for(int i = 0; i < N_OWNERS; i++) {
		if(i == EARLY_EXIT_OWNER) continue;
		owners[i] = i;
		pthread_create(&otid[i], NULL, owner_thread, &owners[i]);
	}

	/* let the early owner finish and exit while foreign frees are in flight */
	pthread_join(early_tid, NULL);

	/* churn + cross-free window */
	usleep(400 * 1000);

	/* stop foreign threads, then let owners verify + finish */
	atomic_store(&g_stop, 1);
	for(int i = 0; i < N_FOREIGN; i++)
		pthread_join(ftid[i], NULL);
	while(atomic_load(&g_foreign_done) < N_FOREIGN)
		usleep(100);

	for(int i = 0; i < N_OWNERS; i++) {
		if(i == EARLY_EXIT_OWNER) continue;
		pthread_join(otid[i], NULL);
	}

	/* all stress threads are gone: their segments were munmap'ed at exit,
	 * so RSS should be back near the baseline if nothing leaked */
	long rss_mid = read_vmrss_kb();

	/* post-stress allocator sanity on the main thread */
	for(int r = 0; r < 50; r++) {
		void** ps = (void**) malloc(sizeof(void*) * 256);
		for(int i = 0; i < 256; i++) {
			ps[i] = yam_malloc((size_t)(1 + (i * 37 + r * 11) % 5000));
			if(!ps[i]) { printf("FAIL: post-stress alloc\n"); return 1; }
			memset(ps[i], (int)(i & 0xff), 1);
		}
		for(int i = 0; i < 256; i++) yam_free(ps[i]);
		free(ps);
	}

	long rss1 = read_vmrss_kb();
	int errors = atomic_load(&g_verify_errors);
	int xfreed = atomic_load(&g_free_count);
	int verified_total = atomic_load(&g_verified_count);
	printf("stress done: chunks=%d cross_freed=%d verified=%d verify_errors=%d rss %ld -> %ld -> %ld kB\n",
			g_chunk_cnt, xfreed, verified_total, errors, rss0, rss_mid, rss1);

	if(xfreed == 0) {
		printf("FAIL: no cross-thread frees happened\n");
		return 1;
	}
	if(verified_total == 0) {
		printf("FAIL: no surviving chunks were verified\n");
		return 1;
	}
	if(errors != 0) {
		printf("FAIL: %d corrupted chunks detected\n", errors);
		return 1;
	}
	/* the sanity phase bootstraps the main thread's cache once (bounded);
	 * a per-round leak would grow ~65MB over 50 rounds */
	if(rss1 > rss_mid + 16 * 1024) {
		printf("FAIL: sanity phase grew memory by %ld kB — possible leak\n", rss1 - rss_mid);
		return 1;
	}
	printf("PASS: cross-thread stress (no crash, no corruption, bounded memory)\n");
	return 0;
}
