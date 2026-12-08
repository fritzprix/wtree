/*
 * xfree.c
 *
 *  Cross-thread free handoff for yamalloc (see xfree.h for the design).
 *
 *  Lock order (strict, no cycles):
 *      registry lock  >  context queue lock  >  node reserve lock
 *
 *  The whole foreign-free critical section (registry lookup, node allocation
 *  and queue push) runs under the registry lock. Thread retirement marks its
 *  context DYING and unregisters all of its segments within the same lock,
 *  therefore a foreign free either
 *    - completes its handoff before retirement (the retiring owner reclaims
 *      the queued nodes; the chunk memory dies with the owner's munmap'ed
 *      segments), or
 *    - observes DYING / a missing segment and drops the chunk.
 *
 *  No libc malloc/realloc/free is called anywhere in this file: all internal
 *  metadata (contexts, segment records, handoff nodes) comes from static
 *  pools with anonymous-mmap growth fallback so yamalloc never re-enters
 *  system malloc (even under LD_PRELOAD).
 *
 *  Created on: Dec 7, 2026
 *      Author: fritzprix
 */

#include "xfree.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "cdsl_rbtree.h"
#include "../wt.h"

#define XFREE_SEG_POOL_INIT		4096
#define XFREE_CTX_POOL_INIT		256
#define XFREE_GROW_SLAB_SZ		((size_t) 65536)

typedef struct xfree_seg {
	rbtreeNode_t		node;		/* key = (trkey_t) base address */
	void*				base;
	size_t				sz;
	xfree_ctx_t*		owner;
	struct xfree_seg*	owner_prev;	/* per-owner doubly linked list (guarded by reg_lock) */
	struct xfree_seg*	owner_next;
} xfree_seg_t;

static pthread_mutex_t	reg_lock = PTHREAD_MUTEX_INITIALIZER;
static rbtreeRoot_t		reg_root;
static xfree_seg_t		seg_pool[XFREE_SEG_POOL_INIT];
static xfree_seg_t*		seg_free_head = NULL;	/* guarded by reg_lock */

static xfree_node_t		reserve_pool[XFREE_RESERVE_MAX];
static xfree_node_t*	reserve_head = NULL;	/* guarded by reserve_lock */
static xfree_ctx_t		ctx_pool[XFREE_CTX_POOL_INIT];
static xfree_ctx_t*		ctx_free_head = NULL;	/* guarded by reserve_lock */
static pthread_mutex_t	reserve_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_once_t	xfree_init_once = PTHREAD_ONCE_INIT;

static void xfree_init_impl(void) {
	pthread_mutex_lock(&reg_lock);
	cdsl_rbtreeRootInit(&reg_root);
	seg_free_head = NULL;
	for(int i = XFREE_SEG_POOL_INIT - 1; i >= 0; i--) {
		seg_pool[i].owner_next = seg_free_head;
		seg_free_head = &seg_pool[i];
	}
	pthread_mutex_unlock(&reg_lock);

	pthread_mutex_lock(&reserve_lock);
	reserve_head = NULL;
	for(int i = XFREE_RESERVE_MAX - 1; i >= 0; i--) {
		reserve_pool[i].chunk = NULL;
		reserve_pool[i].next = reserve_head;
		reserve_head = &reserve_pool[i];
	}
	ctx_free_head = NULL;
	for(int i = XFREE_CTX_POOL_INIT - 1; i >= 0; i--) {
		ctx_pool[i].next_free = ctx_free_head;
		ctx_free_head = &ctx_pool[i];
	}
	pthread_mutex_unlock(&reserve_lock);
}

void xfree_init(void) {
	pthread_once(&xfree_init_once, xfree_init_impl);
}

/* caller must hold reg_lock */
static xfree_seg_t* xfree_seg_alloc_locked(void) {
	if(!seg_free_head) {
		void* slab = mmap(NULL, XFREE_GROW_SLAB_SZ, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if(slab == MAP_FAILED)
			return NULL;
		size_t cnt = XFREE_GROW_SLAB_SZ / sizeof(xfree_seg_t);
		xfree_seg_t* arr = (xfree_seg_t*) slab;
		for(size_t i = cnt; i > 0; i--) {
			arr[i - 1].owner_next = seg_free_head;
			seg_free_head = &arr[i - 1];
		}
	}
	xfree_seg_t* seg = seg_free_head;
	seg_free_head = seg->owner_next;
	seg->owner_prev = NULL;
	seg->owner_next = NULL;
	return seg;
}

/* caller must hold reg_lock */
static void xfree_seg_free_locked(xfree_seg_t* seg) {
	seg->owner = NULL;
	seg->owner_prev = NULL;
	seg->owner_next = seg_free_head;
	seg_free_head = seg;
}

xfree_ctx_t* xfree_ctx_create(void) {
	xfree_init();

	pthread_mutex_lock(&reserve_lock);
	if(!ctx_free_head) {
		void* slab = mmap(NULL, XFREE_GROW_SLAB_SZ, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if(slab != MAP_FAILED) {
			size_t cnt = XFREE_GROW_SLAB_SZ / sizeof(xfree_ctx_t);
			xfree_ctx_t* arr = (xfree_ctx_t*) slab;
			for(size_t i = cnt; i > 0; i--) {
				arr[i - 1].next_free = ctx_free_head;
				ctx_free_head = &arr[i - 1];
			}
		}
	}
	xfree_ctx_t* ctx = ctx_free_head;
	if(ctx)
		ctx_free_head = ctx->next_free;
	pthread_mutex_unlock(&reserve_lock);

	if(!ctx)
		return NULL;

	ctx->qhead = NULL;
	ctx->node_free = NULL;
	ctx->node_free_cnt = 0;
	ctx->seg_head = NULL;
	ctx->next_free = NULL;
	pthread_mutex_init(&ctx->qlock, NULL);
	atomic_store(&ctx->pending, 0);
	atomic_store(&ctx->state, XFREE_STATE_ALIVE);
	return ctx;
}

void xfree_segment_register(void* base, size_t sz, xfree_ctx_t* owner) {
	if(!base || !sz || !owner)
		return;

	pthread_mutex_lock(&reg_lock);
	if(atomic_load(&owner->state) != XFREE_STATE_ALIVE) {
		pthread_mutex_unlock(&reg_lock);
		return;
	}

	xfree_seg_t* seg = xfree_seg_alloc_locked();
	if(!seg) {
		pthread_mutex_unlock(&reg_lock);
		fprintf(stderr, "xfree: segment registry allocation failed\n");
		exit(-1);
	}
	seg->base = base;
	seg->sz = sz;
	seg->owner = owner;
	cdsl_rbtreeNodeInit(&seg->node, (trkey_t) base);
	cdsl_rbtreeInsert(&reg_root, &seg->node, FALSE);

	/* link onto owner's segment list for O(K) retirement */
	seg->owner_prev = NULL;
	seg->owner_next = owner->seg_head;
	if(owner->seg_head)
		owner->seg_head->owner_prev = seg;
	owner->seg_head = seg;

	pthread_mutex_unlock(&reg_lock);
}

void xfree_segment_unregister(void* base, size_t sz) {
	if(!base || !sz)
		return;

	size_t lo = (size_t) base;
	size_t hi = lo + sz;

	pthread_mutex_lock(&reg_lock);
	for(;;) {
		/* find the leftmost segment in reg_root with key >= lo */
		rbtreeNode_t* cur = cdsl_rbtreeTop(&reg_root);
		xfree_seg_t* match = NULL;
		while(cur) {
			if((size_t) cur->key >= lo) {
				match = container_of(cur, xfree_seg_t, node);
				cur = cdsl_rbtreeGoLeft(cur);
			} else {
				cur = cdsl_rbtreeGoRight(cur);
			}
		}
		if(!match || (size_t) match->base >= hi)
			break;

		rbtreeNode_t* deleted = cdsl_rbtreeDelete(&reg_root, match->node.key);
		if(!deleted)
			break;
		xfree_seg_t* seg = container_of(deleted, xfree_seg_t, node);
		if(seg->owner_prev)
			seg->owner_prev->owner_next = seg->owner_next;
		else if(seg->owner && seg->owner->seg_head == seg)
			seg->owner->seg_head = seg->owner_next;
		if(seg->owner_next)
			seg->owner_next->owner_prev = seg->owner_prev;
		xfree_seg_free_locked(seg);
	}
	pthread_mutex_unlock(&reg_lock);
}

/* caller must hold reg_lock */
static xfree_seg_t* xfree_registry_lookup(void* addr) {
	rbtreeNode_t* cur = cdsl_rbtreeTop(&reg_root);
	xfree_seg_t* best = NULL;

	while(cur) {
		if(cur->key <= (trkey_t) addr) {
			best = container_of(cur, xfree_seg_t, node);
			cur = cdsl_rbtreeGoRight(cur);
		} else {
			cur = cdsl_rbtreeGoLeft(cur);
		}
	}
	if(best && ((size_t) addr < (size_t) best->base + best->sz))
		return best;
	return NULL;
}

/* caller must hold reg_lock and ctx->qlock; grows reserve via mmap when empty */
static xfree_node_t* xfree_node_alloc_locked(xfree_ctx_t* ctx) {
	xfree_node_t* node = NULL;

	if(!ctx->node_free) {
		/* replenish from the global reserve (rare, batched) */
		int cnt = 0;
		pthread_mutex_lock(&reserve_lock);
		if(!reserve_head) {
			void* slab = mmap(NULL, XFREE_GROW_SLAB_SZ, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if(slab != MAP_FAILED) {
				size_t slab_cnt = XFREE_GROW_SLAB_SZ / sizeof(xfree_node_t);
				xfree_node_t* arr = (xfree_node_t*) slab;
				for(size_t i = slab_cnt; i > 0; i--) {
					arr[i - 1].chunk = NULL;
					arr[i - 1].next = reserve_head;
					reserve_head = &arr[i - 1];
				}
			}
		}
		while(reserve_head && cnt < XFREE_NODE_BATCH) {
			node = reserve_head;
			reserve_head = node->next;
			node->next = ctx->node_free;
			ctx->node_free = node;
			ctx->node_free_cnt++;
			cnt++;
		}
		pthread_mutex_unlock(&reserve_lock);
	}
	if(ctx->node_free) {
		node = ctx->node_free;
		ctx->node_free = node->next;
		ctx->node_free_cnt--;
		return node;
	}
	return NULL;
}

void xfree_free_foreign(void* chunk) {
	if(!chunk)
		return;

	pthread_mutex_lock(&reg_lock);

	xfree_seg_t* seg = xfree_registry_lookup(chunk);
	if(seg && atomic_load(&seg->owner->state) == XFREE_STATE_ALIVE) {
		xfree_ctx_t* owner = seg->owner;
		/*
		 * Allocate a handoff node and push onto owner->qhead under a single
		 * qlock acquisition (lock order: reg_lock > qlock > reserve_lock).
		 */
		pthread_mutex_lock(&owner->qlock);
		xfree_node_t* node = xfree_node_alloc_locked(owner);
		if(node) {
			node->chunk = chunk;
			node->next = owner->qhead;
			owner->qhead = node;
			atomic_store(&owner->pending, 1);
		}
		pthread_mutex_unlock(&owner->qlock);

		if(!node) {
			/*
			 * Reserve exhausted: cannot queue the chunk. Dropping it does not
			 * corrupt anything - the memory stays owned by the (alive) owner
			 * segment and is reclaimed when that thread exits.
			 */
			static atomic_int warned = 0;
			if(!atomic_exchange(&warned, 1)) {
				fprintf(stderr, "xfree: handoff node reserve exhausted, foreign chunk dropped\n");
			}
		}
	}
	/* else: owner exited (memory already munmap'ed) or unknown address - drop */

	pthread_mutex_unlock(&reg_lock);
}

int xfree_pending(xfree_ctx_t* ctx) {
	if(!ctx)
		return 0;
	return atomic_load(&ctx->pending) ? 1 : 0;
}

void xfree_drain(xfree_ctx_t* ctx, void (*free_fn)(void* chunk)) {
	if(!ctx || !free_fn)
		return;
	if(!atomic_load(&ctx->pending))
		return;

	xfree_node_t* local = NULL;
	pthread_mutex_lock(&ctx->qlock);
	local = ctx->qhead;
	ctx->qhead = NULL;
	atomic_store(&ctx->pending, 0);
	pthread_mutex_unlock(&ctx->qlock);

	if(!local)
		return;

	/* invoke free_fn for every drained chunk with no locks held */
	for(xfree_node_t* cur = local; cur; cur = cur->next) {
		void* chunk = cur->chunk;
		cur->chunk = NULL;
		free_fn(chunk);
	}

	/*
	 * Recycle drained nodes in one lock acquisition: keep up to
	 * XFREE_NODE_CACHE_MAX in ctx->node_free, and return any excess back
	 * to the global reserve so no single thread can hoard reserve_pool[].
	 */
	xfree_node_t* excess = NULL;
	pthread_mutex_lock(&ctx->qlock);
	while(local && ctx->node_free_cnt < XFREE_NODE_CACHE_MAX) {
		xfree_node_t* next = local->next;
		local->next = ctx->node_free;
		ctx->node_free = local;
		ctx->node_free_cnt++;
		local = next;
	}
	excess = local;
	pthread_mutex_unlock(&ctx->qlock);

	if(excess) {
		xfree_node_t* tail = excess;
		while(tail->next)
			tail = tail->next;
		pthread_mutex_lock(&reserve_lock);
		tail->next = reserve_head;
		reserve_head = excess;
		pthread_mutex_unlock(&reserve_lock);
	}
}

void xfree_ctx_retire(xfree_ctx_t* ctx) {
	if(!ctx)
		return;

	/*
	 * Registry critical section: mark DYING and drop every segment owned by
	 * this context in O(K) via ctx->seg_head. After this point no foreign
	 * free can find the owner, and any foreign free that completed earlier
	 * has already pushed its node.
	 */
	pthread_mutex_lock(&reg_lock);
	atomic_store(&ctx->state, XFREE_STATE_DYING);

	xfree_seg_t* seg = ctx->seg_head;
	ctx->seg_head = NULL;
	while(seg) {
		xfree_seg_t* next = seg->owner_next;
		cdsl_rbtreeDelete(&reg_root, seg->node.key);
		xfree_seg_free_locked(seg);
		seg = next;
	}
	pthread_mutex_unlock(&reg_lock);

	/* reclaim nodes pushed by foreign frees before DYING became visible */
	pthread_mutex_lock(&ctx->qlock);
	xfree_node_t* cur = ctx->qhead;
	ctx->qhead = NULL;
	while(cur) {
		xfree_node_t* next = cur->next;
		cur->chunk = NULL;
		cur->next = ctx->node_free;
		ctx->node_free = cur;
		ctx->node_free_cnt++;
		cur = next;
	}
	atomic_store(&ctx->pending, 0);
	pthread_mutex_unlock(&ctx->qlock);
}

void xfree_ctx_destroy(xfree_ctx_t* ctx) {
	if(!ctx)
		return;

	/* return all nodes and the context record to the global pools */
	pthread_mutex_lock(&ctx->qlock);
	xfree_node_t* cur = ctx->node_free;
	ctx->node_free = NULL;
	ctx->node_free_cnt = 0;
	pthread_mutex_unlock(&ctx->qlock);

	xfree_node_t* tail = cur;
	if(tail) {
		while(tail->next)
			tail = tail->next;
	}

	pthread_mutex_destroy(&ctx->qlock);

	pthread_mutex_lock(&reserve_lock);
	if(cur) {
		tail->next = reserve_head;
		reserve_head = cur;
	}
	ctx->next_free = ctx_free_head;
	ctx_free_head = ctx;
	pthread_mutex_unlock(&reserve_lock);
}
