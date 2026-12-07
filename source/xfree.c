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
 *  A dropped chunk never leaks: its memory lives in a segment of the exiting
 *  owner, which segment_cleanup() has already returned to the OS.
 *
 *  Created on: Dec 7, 2026
 *      Author: fritzprix
 */

#include "xfree.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cdsl_rbtree.h"
#include "../wt.h"

/* upper bound for the retire scratch buffer growth loop */
#define XFREE_RETIRE_KEY_INIT	256

typedef struct xfree_seg {
	rbtreeNode_t	node;		/* key = (trkey_t) base address */
	void*			base;
	size_t			sz;
	xfree_ctx_t*	owner;
} xfree_seg_t;

typedef struct {
	xfree_ctx_t*	owner;		/* segments of this owner are collected */
	trkey_t*		keys;		/* output buffer for collected keys */
	int				count;
	int				max;
} xfree_key_buf_t;

static pthread_mutex_t	reg_lock = PTHREAD_MUTEX_INITIALIZER;
static rbtreeRoot_t	reg_root;

static xfree_node_t	reserve_pool[XFREE_RESERVE_MAX];
static xfree_node_t*	reserve_head = NULL;
static pthread_mutex_t reserve_lock = PTHREAD_MUTEX_INITIALIZER;

static int reserve_inited = 0;

static DECLARE_TRAVERSE_CALLBACK(xfree_collect_owner_keys);

void xfree_init(void) {
	if(reserve_inited)
		return;
	reserve_inited = 1;

	cdsl_rbtreeRootInit(&reg_root);

	/* link up the global node reserve */
	pthread_mutex_lock(&reserve_lock);
	reserve_head = NULL;
	for(int i = XFREE_RESERVE_MAX - 1; i >= 0; i--) {
		reserve_pool[i].chunk = NULL;
		reserve_pool[i].next = reserve_head;
		reserve_head = &reserve_pool[i];
	}
	pthread_mutex_unlock(&reserve_lock);
}

xfree_ctx_t* xfree_ctx_create(void) {
	xfree_ctx_t* ctx = (xfree_ctx_t*) malloc(sizeof(xfree_ctx_t));
	if(!ctx)
		return NULL;

	ctx->qhead = NULL;
	ctx->node_free = NULL;
	pthread_mutex_init(&ctx->qlock, NULL);
	atomic_store(&ctx->pending, 0);
	atomic_store(&ctx->state, XFREE_STATE_ALIVE);
	return ctx;
}

void xfree_segment_register(void* base, size_t sz, xfree_ctx_t* owner) {
	if(!base || !sz || !owner)
		return;

	xfree_seg_t* seg = (xfree_seg_t*) malloc(sizeof(xfree_seg_t));
	if(!seg) {
		fprintf(stderr, "xfree: segment registry allocation failed\n");
		exit(-1);
	}
	seg->base = base;
	seg->sz = sz;
	seg->owner = owner;
	cdsl_rbtreeNodeInit(&seg->node, (trkey_t) base);

	pthread_mutex_lock(&reg_lock);
	cdsl_rbtreeInsert(&reg_root, &seg->node, FALSE);
	pthread_mutex_unlock(&reg_lock);
}

void xfree_segment_unregister(void* base) {
	if(!base)
		return;

	pthread_mutex_lock(&reg_lock);
	rbtreeNode_t* deleted = cdsl_rbtreeDelete(&reg_root, (trkey_t) base);
	if(deleted)
		free(container_of(deleted, xfree_seg_t, node));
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

/* caller must hold reg_lock; returns NULL when the reserve is exhausted */
static xfree_node_t* xfree_node_alloc(xfree_ctx_t* ctx) {
	xfree_node_t* node = NULL;

	pthread_mutex_lock(&ctx->qlock);
	if(!ctx->node_free) {
		/* replenish from the global reserve (rare, batched) */
		int cnt = 0;
		pthread_mutex_lock(&reserve_lock);
		while(reserve_head && cnt < XFREE_NODE_BATCH) {
			node = reserve_head;
			reserve_head = node->next;
			node->next = ctx->node_free;
			ctx->node_free = node;
			cnt++;
		}
		pthread_mutex_unlock(&reserve_lock);
	}
	if(ctx->node_free) {
		node = ctx->node_free;
		ctx->node_free = node->next;
	}
	pthread_mutex_unlock(&ctx->qlock);
	return node;
}

void xfree_free_foreign(void* chunk) {
	if(!chunk)
		return;

	pthread_mutex_lock(&reg_lock);

	xfree_seg_t* seg = xfree_registry_lookup(chunk);
	if(seg && atomic_load(&seg->owner->state) == XFREE_STATE_ALIVE) {
		xfree_ctx_t* owner = seg->owner;
		xfree_node_t* node = xfree_node_alloc(owner);
		if(node) {
			node->chunk = chunk;
			/*
			 * the push must be serialized with the owner's drain (which
			 * swaps qhead under qlock) - lock order registry > qlock
			 */
			pthread_mutex_lock(&owner->qlock);
			node->next = owner->qhead;
			owner->qhead = node;
			atomic_store(&owner->pending, 1);
			pthread_mutex_unlock(&owner->qlock);
		} else {
			/*
			 * Reserve exhausted: cannot queue the chunk. Dropping it does not
			 * corrupt anything - the memory stays owned by the (alive) owner
			 * segment and is reclaimed when that thread exits.
			 */
			static int warned = 0;
			if(!warned) {
				warned = 1;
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
	atomic_store(&ctx->pending, local ? 1 : 0);
	pthread_mutex_unlock(&ctx->qlock);

	while(local) {
		xfree_node_t* next = local->next;
		void* chunk = local->chunk;
		/* return the node to the owner's free list */
		pthread_mutex_lock(&ctx->qlock);
		local->next = ctx->node_free;
		ctx->node_free = local;
		pthread_mutex_unlock(&ctx->qlock);

		free_fn(chunk);
		local = next;
	}
}

static DECLARE_TRAVERSE_CALLBACK(xfree_collect_owner_keys) {
	xfree_key_buf_t* buf = (xfree_key_buf_t*) arg;
	xfree_seg_t* seg = container_of(node, xfree_seg_t, node);
	if(seg->owner == buf->owner && buf->count < buf->max) {
		buf->keys[buf->count] = seg->node.key;
		buf->count++;
	}
	return TRAVERSE_OK;
}

void xfree_ctx_retire(xfree_ctx_t* ctx) {
	if(!ctx)
		return;

	/*
	 * Registry critical section: mark DYING and drop every segment owned by
	 * the context. After this point no foreign free can find the owner, and
	 * any foreign free that completed earlier has already pushed its node.
	 */
	pthread_mutex_lock(&reg_lock);

	atomic_store(&ctx->state, XFREE_STATE_DYING);

	/* collect the keys of all segments owned by ctx (grow buffer if needed) */
	xfree_key_buf_t buf;
	memset(&buf, 0, sizeof(buf));
	buf.owner = ctx;
	buf.max = XFREE_RETIRE_KEY_INIT;
	buf.keys = (trkey_t*) malloc(sizeof(trkey_t) * (size_t) buf.max);
	if(!buf.keys) {
		fprintf(stderr, "xfree: retire key buffer allocation failed\n");
		exit(-1);
	}

	int redo = 1;
	while(redo) {
		buf.count = 0;
		cdsl_rbtreeTraverse(&reg_root, xfree_collect_owner_keys, ORDER_INC, &buf);
		if(buf.count < buf.max) {
			redo = 0;
		} else {
			int nmax = buf.max * 2;
			trkey_t* nkeys = (trkey_t*) realloc(buf.keys, sizeof(trkey_t) * (size_t) nmax);
			if(!nkeys) {
				fprintf(stderr, "xfree: retire key buffer growth failed\n");
				exit(-1);
			}
			buf.keys = nkeys;
			buf.max = nmax;
		}
	}

	/* delete the collected segments and release their registry records */
	for(int i = 0; i < buf.count; i++) {
		rbtreeNode_t* deleted = cdsl_rbtreeDelete(&reg_root, buf.keys[i]);
		if(deleted)
			free(container_of(deleted, xfree_seg_t, node));
	}
	free(buf.keys);

	pthread_mutex_unlock(&reg_lock);

	/* reclaim nodes pushed by foreign frees before DYING became visible */
	pthread_mutex_lock(&ctx->qlock);
	xfree_node_t* cur = ctx->qhead;
	ctx->qhead = NULL;
	while(cur) {
		xfree_node_t* next = cur->next;
		cur->next = ctx->node_free;
		ctx->node_free = cur;
		cur = next;
	}
	atomic_store(&ctx->pending, 0);
	pthread_mutex_unlock(&ctx->qlock);
}

void xfree_ctx_destroy(xfree_ctx_t* ctx) {
	if(!ctx)
		return;

	/* return all nodes to the global reserve */
	pthread_mutex_lock(&ctx->qlock);
	xfree_node_t* cur = ctx->node_free;
	ctx->node_free = NULL;
	pthread_mutex_unlock(&ctx->qlock);

	pthread_mutex_lock(&reserve_lock);
	while(cur) {
		xfree_node_t* next = cur->next;
		cur->next = reserve_head;
		reserve_head = cur;
		cur = next;
	}
	pthread_mutex_unlock(&reserve_lock);

	pthread_mutex_destroy(&ctx->qlock);
	free(ctx);
}