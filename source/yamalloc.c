/*
 * yamalloc.c
 *
 *  Created on: Jul 5, 2016
 *      Author: innocentevil
 */


#include "yamalloc.h"
#include "segment.h"
#include "bestfit.h"
#include "quantum.h"
#include "bin.h"
#include "xfree.h"

#include <pthread.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/mman.h>

#ifndef YAM_BIN_MAX_SIZE
#define YAM_BIN_MAX_SIZE          (1 << 26)
#endif

#ifndef YAM_MIN_ALLOC_SIZE
#define YAM_MIN_ALLOC_SIZE        4
#endif

#define SEGMENT_SMALL_KEY         ((trkey_t) 1)
#define SEGMENT_LARGE_KEY         ((trkey_t) 2)

#define SEGMENT_UNIT_SIZE         (1 << 24)
#define BFIT_UNIT_SIZE            (1 << 21)
#define Q_UNIT_SIZE               (1 << 20)

typedef struct {
	quantumRoot_t   quantum_alloc;
	segmentRoot_t   segment_cache;
	bfitRoot_t     *bestfit_alloc;
	binCache_t     *bin_cache;
	xfree_ctx_t    *xfree_ctx;     // cross-thread free handoff context
} pt_cache_t;

static DECLARE_ONFREE(bin_unmapper);
static DECLARE_ONALLOCATE(segment_mapper);
static DECLARE_ONFREE(segment_unmapper);
static DECLARE_ONALLOCATE(quantum_mapper);
static DECLARE_ONFREE(quantum_unmapper);
static DECLARE_ONALLOCATE(bfit_mapper);
static DECLARE_ONFREE(bfit_unmapper);

static binRoot_t      bin_root;
static pthread_key_t  yam_key;

static __thread pt_cache_t pt_cache = {0,};

static void yam_bootstrap(void);
static void yam_destroy(void*);
static BOOL yam_free_mine(void* chunk);
static void yam_free_drained_chunk(void* chunk);
static void yam_drain_foreign(void);


void* yam_malloc(size_t sz) {
	if(!pt_cache.bestfit_alloc) {
		yam_bootstrap();
	}
	yam_drain_foreign();
	if(QUANTUM_MAX < sz) {
		return bfit_reclaim_chunk(pt_cache.bestfit_alloc, sz);
	}
	void* chnk = quantum_reclaim_chunk(&pt_cache.quantum_alloc, sz);
	quantum_debug_verify(&pt_cache.quantum_alloc, "malloc");
	return chnk;
}

void* yam_realloc(void* chunk, size_t sz) {
	if(!chunk) return yam_malloc(sz);
	if(!sz) {
		yam_free(chunk);
		return NULL;
	}
	if(!pt_cache.bestfit_alloc) {
		/* thread never allocated: chunk is foreign/invalid, avoid 32 MB bootstrap */
		return NULL;
	}
	yam_drain_foreign();

	void* nchunk;
	if(segment_is_from_cache(&pt_cache.segment_cache, SEGMENT_SMALL_KEY, chunk)) {
		size_t osz = quantum_get_chunk_size(&pt_cache.quantum_alloc, chunk);
		if(osz >= sz)
			return chunk;
		if(sz > QUANTUM_MAX) {
			nchunk = bfit_reclaim_chunk(pt_cache.bestfit_alloc, sz);
		} else {
			nchunk = quantum_reclaim_chunk(&pt_cache.quantum_alloc, sz);
		}
		if(!nchunk) return NULL;
		memcpy(nchunk, chunk, osz);
		quantum_free_chunk(&pt_cache.quantum_alloc, chunk);
		quantum_debug_verify(&pt_cache.quantum_alloc, "realloc");
		return nchunk;
	}
	if(segment_is_from_cache(&pt_cache.segment_cache, SEGMENT_LARGE_KEY, chunk)) {
		return bfit_grows_chunk(pt_cache.bestfit_alloc, chunk, sz);
	}

	/*
	 * The chunk does not belong to the calling thread. Its original size
	 * cannot be queried safely without touching the owning thread's
	 * lock-free allocator metadata, so we cannot preserve its contents.
	 * Fail cleanly per realloc(3) semantics: return NULL and leave the
	 * caller's original block intact (do not free chunk or drop data).
	 */
	return NULL;
}

void* yam_calloc(size_t sz, size_t cnt) {

	if(!sz || !cnt) return NULL;

	if(!pt_cache.bestfit_alloc) {
		yam_bootstrap();
	}
	yam_drain_foreign();
	size_t tsz = sz * cnt;
	void* chnk;
	if(QUANTUM_MAX < tsz) {
		chnk = bfit_reclaim_chunk(pt_cache.bestfit_alloc, tsz);
	} else {
		chnk = quantum_reclaim_chunk(&pt_cache.quantum_alloc, tsz);
		quantum_debug_verify(&pt_cache.quantum_alloc, "calloc");
	}
	if(!chnk) return NULL;
	return memset(chnk, 0, tsz);
}

void* yam_memalign(size_t alignment, size_t sz) {
	if(!sz || !alignment) return NULL;
	if(!pt_cache.bestfit_alloc) {
		yam_bootstrap();
	}
	yam_drain_foreign();
	return bfit_reclaim_aligned_chunk(pt_cache.bestfit_alloc, sz, alignment);
}

size_t yam_malloc_size(void* ptr) {
	if(!ptr) return 0;
	if(!pt_cache.bestfit_alloc) return 0;
	if(segment_is_from_cache(&pt_cache.segment_cache, SEGMENT_SMALL_KEY, ptr)) {
		return quantum_get_chunk_size(&pt_cache.quantum_alloc, ptr);
	}
	if(segment_is_from_cache(&pt_cache.segment_cache, SEGMENT_LARGE_KEY, ptr)) {
		return bfit_chunk_size(pt_cache.bestfit_alloc, ptr);
	}
	/* foreign or unknown chunk: size is not queryable from this thread */
	return 0;
}



void yam_free(void* chunk) {
	if(!chunk) return;

	if(pt_cache.bestfit_alloc) {
		/* return chunks handed off by other threads before doing anything else */
		yam_drain_foreign();
		if(yam_free_mine(chunk))
			return;
	}

	/*
	 * the chunk does not belong to this thread (or this thread never
	 * allocated): hand it to the owning thread through the global segment
	 * registry, or drop it when the owner is already gone. Touching another
	 * thread's allocator structures directly used to corrupt the heap or
	 * leak the chunk (issue #9).
	 */
	xfree_free_foreign(chunk);
}

__attribute__((constructor)) void yam_init() {
	bin_root_init(&bin_root, YAM_BIN_MAX_SIZE, bin_unmapper, NULL);
	xfree_init();
	pthread_key_create(&yam_key, yam_destroy);
}

__attribute__((destructor)) void yam_exit() {
	pthread_key_delete(yam_key);
}


static void yam_bootstrap(void) {
	pthread_t self = pthread_self();
	// init ptcache in stack variable and assign it to thread local storage variable for bootstrapping
	pt_cache.bin_cache = bin_cache_bind(&bin_root, self);

	// cross-thread free handoff context (must exist before any segment is mapped)
	pt_cache.xfree_ctx = xfree_ctx_create();
	if(!pt_cache.xfree_ctx) {
		fprintf(stderr, "yamalloc: cross-thread handoff context allocation failed\n");
		exit(-1);
	}

	segment_root_init(&pt_cache.segment_cache, &pt_cache, segment_mapper, segment_unmapper);
	segment_create_cache(&pt_cache.segment_cache, SEGMENT_SMALL_KEY);
	segment_create_cache(&pt_cache.segment_cache, SEGMENT_LARGE_KEY);

	pt_cache.bestfit_alloc = bfit_root_create(&pt_cache.segment_cache, bfit_mapper, bfit_unmapper);
	// init quantum allocator
	quantum_root_init(&pt_cache.quantum_alloc, quantum_mapper, quantum_unmapper);
	// bind share bin cache
	pthread_setspecific(yam_key, &pt_cache);
}

/*
 * thread exit sequence (pthread key destructor):
 *   1. retire the handoff context: mark it DYING and unregister every
 *      segment it owns from the global registry, so that no foreign free
 *      can find or hand off to this thread anymore;
 *   2. segment_cleanup() munmaps all segments of this thread;
 *   3. release the handoff context.
 * Chunks other threads handed off but that were never drained die with the
 * munmap'ed segments - the memory is returned to the OS, so nothing leaks.
 */
static void yam_destroy(void* chunk) {
	(void) chunk;
	binCache_t* bin_cache = pt_cache.bin_cache;
	xfree_ctx_t* xctx = pt_cache.xfree_ctx;

	xfree_ctx_retire(xctx);
	/* mark retired so segment_unmapper skips redundant unregister calls */
	pt_cache.xfree_ctx = NULL;
	segment_cleanup(&pt_cache.segment_cache);
	bin_cache_unbind(&bin_root, bin_cache);
	xfree_ctx_destroy(xctx);

	pt_cache.bestfit_alloc = NULL;
}

/*
 * free a chunk that belongs to the calling thread's own caches.
 * returns TRUE when the chunk was handled, FALSE when it is not backed by
 * any segment of this thread.
 */
static BOOL yam_free_mine(void* chunk) {
	if(segment_is_from_cache(&pt_cache.segment_cache, SEGMENT_SMALL_KEY, chunk)) {
		quantum_free_chunk(&pt_cache.quantum_alloc, chunk);
		quantum_debug_verify(&pt_cache.quantum_alloc, "free_mine");
		return TRUE;
	}
	if(segment_is_from_cache(&pt_cache.segment_cache, SEGMENT_LARGE_KEY, chunk)) {
		bfit_free_chunk(pt_cache.bestfit_alloc, chunk);
		return TRUE;
	}
	return FALSE;
}

/* drain callback: return a handed-off chunk to the owner's own allocator */
static void yam_free_drained_chunk(void* chunk) {
	if(!yam_free_mine(chunk)) {
		/*
		 * cannot happen while the owner is alive (the chunk's segment keeps
		 * the slab allocated, hence non-purgeable). If it ever does, the
		 * segment was already unmapped and the memory is gone - drop it.
		 */
	}
}

static void yam_drain_foreign(void) {
	if(pt_cache.xfree_ctx)
		xfree_drain(pt_cache.xfree_ctx, yam_free_drained_chunk);
}


static DECLARE_ONFREE(bin_unmapper) {
	return munmap(addr, sz);
}

static DECLARE_ONALLOCATE(segment_mapper) {
	if(!total_sz) return NULL;

	size_t seg_sz = SEGMENT_UNIT_SIZE;
	while(seg_sz < total_sz) seg_sz <<= 1;
	*rsz = seg_sz;

//	void* chunk = bin_root_recycle(&bin_root, pt_cache.bin_cache, total_sz);
//	if(chunk){
//		return chunk;
//	}

	void* chunk = mmap(NULL, seg_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NONBLOCK, -1, 0);
	if(chunk == MAP_FAILED)
		return NULL;

	// publish the segment in the global registry for cross-thread free lookup
	xfree_segment_register(chunk, seg_sz, pt_cache.xfree_ctx);
	return chunk;
}

static DECLARE_ONFREE(segment_unmapper) {
	if(!addr) return -1;
//	bin_root_dispose(&bin_root, pt_cache.bin_cache, addr, sz);
//	return 0;
	// withdraw the segment from the global registry BEFORE unmap'ing it,
	// so that concurrent foreign frees can never hand off to a dead range
	// (skipped during yam_destroy where xfree_ctx_retire already removed all segments)
	if(pt_cache.xfree_ctx)
		xfree_segment_unregister(addr, sz);
	return munmap(addr, sz);
}

static DECLARE_ONALLOCATE(quantum_mapper) {
	if(!total_sz) return NULL;
	size_t q_sz = Q_UNIT_SIZE;
	while(q_sz < total_sz) q_sz <<= 1;
	*rsz = q_sz;
	return segment_map(&pt_cache.segment_cache, SEGMENT_SMALL_KEY, q_sz);
}

static DECLARE_ONFREE(quantum_unmapper) {
	if(!addr) return -1;
	segment_unmap(&pt_cache.segment_cache, SEGMENT_SMALL_KEY, addr, sz);
	return 0;
}

static DECLARE_ONALLOCATE(bfit_mapper) {
	if(!total_sz) return NULL;
	size_t bf_sz = BFIT_UNIT_SIZE;
	while(bf_sz < total_sz) bf_sz <<= 1;
	*rsz = bf_sz;
	return segment_map(&pt_cache.segment_cache, SEGMENT_LARGE_KEY, bf_sz);
}

static DECLARE_ONFREE(bfit_unmapper) {
	if(!addr) return -1;
	segment_unmap(&pt_cache.segment_cache, SEGMENT_LARGE_KEY, addr, sz);
	return 0;
}


