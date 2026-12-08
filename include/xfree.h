/*
 * xfree.h
 *
 *  Cross-thread free handoff for yamalloc.
 *
 *  yamalloc keeps strictly per-thread allocation caches (quantum / bestfit /
 *  segment pools), and those structures are not safe for concurrent access.
 *  When a chunk allocated by thread A is freed by thread B, B must NOT touch
 *  A's structures directly (that used to corrupt the heap or leak the chunk,
 *  see issue #9).
 *
 *  This module provides:
 *   1. a process-wide segment registry that maps an address to the owning
 *      thread's handoff context (xfree_ctx_t), and
 *   2. a per-thread handoff queue: a foreign free pushes the chunk onto the
 *      owner's queue; the owner drains the queue on its next yam_* call and
 *      returns the chunks to its own allocator.
 *
 *  Thread-exit semantics:
 *  On thread exit, yam_destroy() unregisters the thread's segments and
 *  immediately munmaps them. Therefore:
 *   - Chunks allocated by a thread must not be accessed after that thread
 *     exits.
 *   - Post-exit frees of an exited thread's chunks are dropped safely only
 *     if the OS has not subsequently remapped the same virtual address range
 *     for another thread (VA-reuse / ABA limitation of munmap-on-exit).
 *
 *  Created on: Dec 7, 2026
 *      Author: fritzprix
 */

#ifndef INCLUDE_XFREE_H_
#define INCLUDE_XFREE_H_

#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/* number of handoff nodes pulled from the global reserve in one batch */
#define XFREE_NODE_BATCH		((int) 64)
/* per-thread free-list cap: excess nodes are returned to the global reserve */
#define XFREE_NODE_CACHE_MAX	((int) (2 * XFREE_NODE_BATCH))
/* initial number of statically pooled handoff nodes (grows via mmap on demand) */
#define XFREE_RESERVE_MAX		((int) (64 * 1024))

typedef enum {
	XFREE_STATE_ALIVE = 0,
	XFREE_STATE_DYING = 1
} xfree_state_t;

typedef struct xfree_node {
	struct xfree_node*	next;
	void*				chunk;
} xfree_node_t;

struct xfree_seg;

/*
 * Per-thread handoff context. Allocated at thread bootstrap
 * (xfree_ctx_create) and released at thread exit (xfree_ctx_destroy).
 */
typedef struct xfree_ctx {
	xfree_node_t*		qhead;			/* handoff queue head (guarded by qlock) */
	xfree_node_t*		node_free;		/* free node list (guarded by qlock) */
	int					node_free_cnt;	/* count of nodes in node_free (guarded by qlock) */
	pthread_mutex_t		qlock;			/* guards qhead / node_free / node_free_cnt */
	atomic_int			pending;		/* fast hint: queue may hold chunks */
	atomic_int			state;			/* ALIVE / DYING (under registry lock) */
	struct xfree_seg*	seg_head;		/* segments owned by this ctx (guarded by reg_lock) */
	struct xfree_ctx*	next_free;		/* freelist link when pooled (guarded by reserve_lock) */
} xfree_ctx_t;

/* initialize the global segment registry + node reserve (thread-safe, idempotent) */
extern void xfree_init(void);

/* thread bootstrap: create a handoff context for the calling thread */
extern xfree_ctx_t* xfree_ctx_create(void);

/*
 * thread exit, step 1 (BEFORE segment_cleanup):
 * mark the context DYING and unregister every segment owned by it from the
 * global registry, so that no foreign free can find or hand off to it anymore.
 */
extern void xfree_ctx_retire(xfree_ctx_t* ctx);

/*
 * thread exit, step 2 (AFTER segment_cleanup):
 * reclaim all handoff nodes and release the context.
 */
extern void xfree_ctx_destroy(xfree_ctx_t* ctx);

/* segment map/unmap hooks (called from yamalloc's segment mapper/unmapper) */
extern void xfree_segment_register(void* base, size_t sz, xfree_ctx_t* owner);
extern void xfree_segment_unregister(void* base, size_t sz);

/*
 * slow path of yam_free for chunks that do not belong to the calling thread:
 * hand the chunk to its owning thread, or drop it when the owner is gone or
 * the address is not backed by any live yamalloc segment.
 */
extern void xfree_free_foreign(void* chunk);

/* owner side: cheap "queue non-empty?" check and queue drain */
extern int	 xfree_pending(xfree_ctx_t* ctx);
extern void	 xfree_drain(xfree_ctx_t* ctx, void (*free_fn)(void* chunk));

#ifdef __cplusplus
}
#endif

#endif /* INCLUDE_XFREE_H_ */
