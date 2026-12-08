/*
 * quantum.c
 *
 *  Created on: Jun 1, 2016
 *      Author: innocentevil
 */

#include "quantum.h"
#include "cdsl_rbtree.h"
#include <unistd.h>
#include <sys/mman.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "../wt.h"

/**
 *  QUANTUM Size (bytes)
 *  2 / 4 / 6 .... 36 / 38 / 40 / 42 / 44 / 46 / 48
 *
 *  QUANTUM Base Size
 *  2 : 4096
 *  4 : 8192
 *  6 : 12288
 *  .
 *  .
 *  .
 *  48 :  98304
 *
 *  QUANTUM Node Size in 64bit machine
 *  304 byte
 *
 *  INTERNAL FRAGMENTATION RATE for QUANTUM Node
 *  2 : 7.4%
 *  4 : 3.7%
 *  6 : 2.4%
 *  .
 *  .
 *  .
 *  48 : 0.3%
 *
 */

#define QMAP_COUNT		32
#ifndef QUANTUM_POOL_PURGE_DEPTH_THRESHOLD
#define QUANTUM_POOL_PURGE_DEPTH_THRESHOLD 16
#endif


typedef struct quantum_node quantumNode_t;
typedef struct quantum quantum_t;

typedef uint64_t qmap_t;


struct quantum {
	rbtreeNode_t    qtree_node;
	quantumNode_t    *entry;
};

typedef struct {
	slistNode_t	clr_lhead;
	wtreeNode_t node;
} cleanupNode_t;

struct quantum_node {
	quantumNode_t   *left,*right;      // child tree nodes
	quantumNode_t   *parent;           // parent
	uint16_t         free_cnt;         // number of free quantum
	uint16_t         qcnt;             // number of total available quantum
	uint16_t         quantum;          // quantum class
	void*            top;              // top
	rbtreeNode_t    addr_rbnode;      // rbtree node for address lookup
	union {
		qmap_t           map[QMAP_COUNT];  // bitmap
		slistNode_t		 clr_lhead;
	};
};

const size_t QMAP_UNIT_OFFSET = (sizeof(qmap_t) << 3);

static DECLARE_TRAVERSE_CALLBACK(try_purge_for_each_qnode);
static DECLARE_TRAVERSE_CALLBACK(for_each_quantum_print);
static DECLARE_WTREE_TRAVERSE_CALLBACK(force_purge_for_each_pool);


static void quantum_init(quantum_t* quantum, uint16_t qsz);
static void quantum_add(quantumRoot_t* root, quantum_t* quantum);
static quantum_t* quantum_new(quantumRoot_t* root, size_t quantum_sz);

static void quantum_node_init(quantumNode_t* node, uint16_t qsz,ssize_t hsz, BOOL base);
static void quantum_node_add(quantumRoot_t* root, quantum_t* quantum, quantumNode_t* qnode);
static void* quantum_node_alloc_unit(quantumNode_t* node);
static void quantum_node_free_unit(quantumNode_t* qnode, void* chunk);
static quantumNode_t* quantum_node_insert_rc(quantumNode_t* parent, quantumNode_t* item);
static quantumNode_t* quantum_node_rotate_right(quantumNode_t* qnode);
static quantumNode_t* quantum_node_rotate_left(quantumNode_t* qnode);
static void quantum_node_print_rc(quantumNode_t* qnode, int level);
static void quantum_node_print(quantumNode_t* qnode,int level);


/* ------------------------------------------------------------------------
 * debug verification helpers (diagnostics for issue #9 work).
 * Enabled at runtime via the QUANTUM_VERIFY environment variable.
 * ---------------------------------------------------------------------- */
#define DBG_MAX_NODES 4096

static __thread quantumNode_t** dbg_arr = NULL;
static __thread int dbg_n;
static __thread void* dbg_cover_chunk;
static __thread int dbg_covered_rb;
static __thread int dbg_covered_cl;

static DECLARE_TRAVERSE_CALLBACK(dbg_collect_addr_cb) {
	(void) order;
	(void) arg;
	if(!node)
		return TRAVERSE_BREAK;
	quantumNode_t* qnode = container_of(node, quantumNode_t, addr_rbnode);
	if(!dbg_arr || dbg_n >= DBG_MAX_NODES)
		return TRAVERSE_BREAK;   /* also stops runaway traversals (cycles) */
	dbg_arr[dbg_n++] = qnode;
	return TRAVERSE_OK;
}

static void dbg_collect_class_rc(quantumNode_t* q, int depth) {
	if(!q || !dbg_arr || depth >= DBG_MAX_NODES || dbg_n >= DBG_MAX_NODES)
		return;
	dbg_collect_class_rc(q->left, depth + 1);
	if(dbg_n < DBG_MAX_NODES)
		dbg_arr[dbg_n++] = q;
	dbg_collect_class_rc(q->right, depth + 1);
}

static DECLARE_TRAVERSE_CALLBACK(dbg_collect_class_cb) {
	(void) order;
	(void) arg;
	if(!node)
		return TRAVERSE_BREAK;
	quantum_t* qt = container_of(node, quantum_t, qtree_node);
	dbg_collect_class_rc(qt->entry, 0);
	return TRAVERSE_OK;
}

static DECLARE_TRAVERSE_CALLBACK(dbg_cover_addr_cb) {
	(void) order;
	(void) arg;
	if(!node)
		return TRAVERSE_BREAK;
	quantumNode_t* qnode = container_of(node, quantumNode_t, addr_rbnode);
	if(dbg_cover_chunk >= (void*) qnode && dbg_cover_chunk < qnode->top)
		dbg_covered_rb++;
	return TRAVERSE_OK;
}

static void dbg_cover_class_rc(quantumNode_t* q, int depth) {
	if(!q || depth >= DBG_MAX_NODES)
		return;
	if(dbg_cover_chunk >= (void*) q && dbg_cover_chunk < q->top)
		dbg_covered_cl++;
	dbg_cover_class_rc(q->left, depth + 1);
	dbg_cover_class_rc(q->right, depth + 1);
}

static DECLARE_TRAVERSE_CALLBACK(dbg_cover_class_cb) {
	(void) order;
	(void) arg;
	if(!node)
		return TRAVERSE_BREAK;
	quantum_t* qt = container_of(node, quantum_t, qtree_node);
	dbg_cover_class_rc(qt->entry, 0);
	return TRAVERSE_OK;
}

static __thread const char* dbg_verify_where = "?";
static __thread int dbg_verify_tree_errs = 0;

/*
 * check that every node of a class tree has a parent pointer consistent
 * with the tree structure reachable from its root (root -> parent NULL,
 * every non-root node linked back by its parent).
 */
static void dbg_check_tree_rc(quantumNode_t* q, quantumNode_t* expected_parent, int depth) {
	if(!q)
		return;
	if(depth >= DBG_MAX_NODES) {
		printf("VERIFY[%s]: class tree depth limit exceeded at %lx (cycle?)\n",
			dbg_verify_where, (size_t) q);
		dbg_verify_tree_errs++;
		return;
	}
	if(q->parent != expected_parent) {
		printf("VERIFY[%s]: node %lx (class %u) parent=%lx expected=%lx\n",
			dbg_verify_where, (size_t) q, (unsigned) q->quantum,
			(size_t) q->parent, (size_t) expected_parent);
		dbg_verify_tree_errs++;
	} else if(q->parent && q->parent->left != q && q->parent->right != q) {
		printf("VERIFY[%s]: node %lx (class %u) parent %lx does not link back\n",
			dbg_verify_where, (size_t) q, (unsigned) q->quantum, (size_t) q->parent);
		dbg_verify_tree_errs++;
	}
	dbg_check_tree_rc(q->left, q, depth + 1);
	dbg_check_tree_rc(q->right, q, depth + 1);
}

static DECLARE_TRAVERSE_CALLBACK(dbg_check_class_cb) {
	(void) order;
	(void) arg;
	if(!node)
		return TRAVERSE_BREAK;
	quantum_t* qt = container_of(node, quantum_t, qtree_node);
	dbg_check_tree_rc(qt->entry, NULL, 0);
	return TRAVERSE_OK;
}

/*
 * In-place heapsort of quantumNode_t* array (zero heap allocations, avoiding
 * glibc qsort's internal malloc fallback and recursion under LD_PRELOAD).
 */
static void dbg_sort_ptrs(quantumNode_t** arr, int n) {
	for(int start = n / 2 - 1; start >= 0; start--) {
		int root = start;
		while(2 * root + 1 < n) {
			int child = 2 * root + 1;
			if(child + 1 < n && (size_t) arr[child] < (size_t) arr[child + 1])
				child++;
			if((size_t) arr[root] < (size_t) arr[child]) {
				quantumNode_t* tmp = arr[root];
				arr[root] = arr[child];
				arr[child] = tmp;
				root = child;
			} else {
				break;
			}
		}
	}
	for(int end = n - 1; end > 0; end--) {
		quantumNode_t* tmp = arr[end];
		arr[end] = arr[0];
		arr[0] = tmp;
		int root = 0;
		while(2 * root + 1 < end) {
			int child = 2 * root + 1;
			if(child + 1 < end && (size_t) arr[child] < (size_t) arr[child + 1])
				child++;
			if((size_t) arr[root] < (size_t) arr[child]) {
				tmp = arr[root];
				arr[root] = arr[child];
				arr[child] = tmp;
				root = child;
			} else {
				break;
			}
		}
	}
}

static int dbg_env_enabled(const char* name) {
	const char* v = getenv(name);
	return (v && v[0] && v[0] != '0') ? 1 : 0;
}

/* trace toggle for structural mutations of the per-class trees */
static __thread int dbg_trace_enabled = -1;
static int dbg_trace_on(void) {
	if(dbg_trace_enabled < 0)
		dbg_trace_enabled = dbg_env_enabled("QUANTUM_TRACE");
	return dbg_trace_enabled;
}
#define DBG_TRACE(...) do { if(dbg_trace_on()) { fprintf(stderr, __VA_ARGS__); } } while(0)

/*
 * walk the parent chain of qnode; verify every back-link actually points
 * back. prints violations. returns the depth reached (capped at 64).
 */
static int dbg_check_parent_chain(quantumNode_t* qnode, const char* where) {
	int depth = 0;
	quantumNode_t* p = qnode->parent;
	while(p && depth < 64) {
		if(p->left != qnode && p->right != qnode) {
			printf("VERIFY[%s]: parent chain broken: %lx's parent %lx does not link back\n",
				where, (size_t) qnode, (size_t) p);
			return depth;
		}
		qnode = p;
		p = p->parent;
		depth++;
	}
	if(p) {
		printf("VERIFY[%s]: parent chain of %lx exceeds 64 hops (cycle?)\n", where, (size_t) qnode);
	}
	return depth;
}

/*
 * verify that addr_rbroot (global address lookup) and the per-class slab
 * trees contain exactly the same set of slabs, and that addr_rbroot is
 * structurally a valid BST (in-order traversal strictly ascending).
 * prints diagnostics and returns non-zero on any inconsistency.
 */
int quantum_debug_verify(quantumRoot_t* root, const char* where) {
	static __thread int enabled = -1;
	if(enabled < 0)
		enabled = dbg_env_enabled("QUANTUM_VERIFY");
	if(!enabled || !root)
		return 0;

	/*
	 * Allocate the collection and sort scratch arrays via mmap instead of
	 * placing 96 KB on the thread stack or in static TLS (zero TLS cost when
	 * QUANTUM_VERIFY is off, safe on small custom pthread stacks, and avoids
	 * re-entering libc malloc).
	 */
	size_t scratch_sz = sizeof(quantumNode_t*) * (size_t) DBG_MAX_NODES * 3;
	quantumNode_t** scratch = (quantumNode_t**) mmap(NULL, scratch_sz,
			PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if(scratch == MAP_FAILED)
		return 0;
	dbg_arr = scratch;
	quantumNode_t** rb_sorted = scratch + DBG_MAX_NODES;
	quantumNode_t** cl_sorted = scratch + DBG_MAX_NODES * 2;

	/* collect from addr_rbroot in in-order (traversal order matters) */
	dbg_n = 0;
	cdsl_rbtreeTraverse(&root->addr_rbroot, dbg_collect_addr_cb, ORDER_INC, root);
	int rb_n = dbg_n;

	int order_ok = 1;
	for(int i = 1; i < rb_n; i++) {
		if((size_t) dbg_arr[i-1] >= (size_t) dbg_arr[i]) {
			order_ok = 0;
			break;
		}
	}

	memcpy(rb_sorted, dbg_arr, sizeof(quantumNode_t*) * (size_t) rb_n);
	dbg_sort_ptrs(rb_sorted, rb_n);

	/* collect from the per-class trees */
	dbg_n = 0;
	cdsl_rbtreeTraverse(&root->quantum_tree, dbg_collect_class_cb, ORDER_INC, root);
	int cl_n = dbg_n;
	memcpy(cl_sorted, dbg_arr, sizeof(quantumNode_t*) * (size_t) cl_n);
	dbg_sort_ptrs(cl_sorted, cl_n);

	int errs = 0;
	dbg_verify_where = where;
	dbg_verify_tree_errs = 0;
	if(!order_ok) {
		printf("VERIFY[%s]: addr_rbroot in-order NOT strictly ascending - rbtree corrupted or duplicate keys\n", where);
		errs++;
	}
	if(rb_n != cl_n) {
		printf("VERIFY[%s]: slab count mismatch: addr_rbroot=%d class-trees=%d\n", where, rb_n, cl_n);
		errs++;
	}
	int i = 0, j = 0;
	while(i < rb_n && j < cl_n) {
		if(rb_sorted[i] == cl_sorted[j]) {
			i++; j++;
		} else if((size_t) rb_sorted[i] < (size_t) cl_sorted[j]) {
			printf("VERIFY[%s]: slab %lx (class %u) in addr_rbroot but MISSING from class tree (free %u/%u)\n",
				where, (size_t) rb_sorted[i], (unsigned) rb_sorted[i]->quantum,
				rb_sorted[i]->free_cnt, rb_sorted[i]->qcnt);
			errs++; i++;
		} else {
			printf("VERIFY[%s]: slab %lx (class %u) in class tree but MISSING from addr_rbroot (free %u/%u)\n",
				where, (size_t) cl_sorted[j], (unsigned) cl_sorted[j]->quantum,
				cl_sorted[j]->free_cnt, cl_sorted[j]->qcnt);
			dbg_check_parent_chain(cl_sorted[j], where);
			errs++; j++;
		}
	}
	for(; i < rb_n; i++) {
		printf("VERIFY[%s]: addr_rbroot-only tail slab %lx\n", where, (size_t) rb_sorted[i]);
		errs++;
	}
	for(; j < cl_n; j++) {
		printf("VERIFY[%s]: class-tree-only tail slab %lx\n", where, (size_t) cl_sorted[j]);
		errs++;
	}
	/* parent-pointer consistency of every class tree */
	cdsl_rbtreeTraverse(&root->quantum_tree, dbg_check_class_cb, ORDER_INC, root);
	errs += dbg_verify_tree_errs;
	if(errs) {
		printf("VERIFY[%s]: thread %lx\n", where, (size_t) pthread_self());
		quantum_print(root);
	}
	dbg_arr = NULL;
	munmap(scratch, scratch_sz);
	return errs;
}


void quantum_root_init(quantumRoot_t* root, wt_map_func_t mapper, wt_unmap_func_t unmapper) {
	if(!root)
		return;
	root->adapter.onfree = unmapper;
	root->adapter.onallocate = mapper;
	root->adapter.onremoved = NULL;
	root->adapter.onadded = NULL;
	cdsl_rbtreeRootInit(&root->addr_rbroot);
	cdsl_rbtreeRootInit(&root->quantum_tree);
	wtree_rootInit(&root->quantum_pool,NULL,&root->adapter,0);
	cdsl_slistEntryInit(&root->clr_lentry);

	size_t seg_sz;
	uint8_t* init_seg = mapper(1, &seg_sz, NULL);
	wtreeNode_t* qpool = wtree_baseNodeInit(&root->quantum_pool, init_seg, seg_sz);
	wtree_addNode(&root->quantum_pool,qpool,FALSE,NULL);
}

void* quantum_reclaim_chunk(quantumRoot_t* root, ssize_t sz) {
	// calculate quantum size
	if(!root || !sz) return NULL;
	if(QUANTUM_MAX < sz) return NULL;

	quantumNode_t* qnode;
	sz = (sz + QUANTUM_SPACE) & ~(QUANTUM_SPACE - 1);
	/*
	 *  direct casting is possible, because rbnode is first element in quantum struct
	 */
	quantum_t* quantum = (quantum_t*) cdsl_rbtreeLookup(&root->quantum_tree, sz);
	if(!quantum) {
		quantum = quantum_new(root, sz);
	}

	qnode = quantum->entry;
	uint8_t *chnk = NULL;
	while(!(chnk = quantum_node_alloc_unit(qnode))) {
		qnode = wtree_reclaim_chunk(&root->quantum_pool, sz * QMAP_UNIT_OFFSET * QMAP_COUNT, TRUE);
		quantum_node_init(qnode, sz, sizeof(quantumNode_t), FALSE);
		quantum_node_add(root, quantum, qnode);
	}
	return chnk;
}


size_t quantum_get_chunk_size(quantumRoot_t* root, void* chunk) {
	if(!root || !chunk) return 0;

	/*
	 * find the quantum node whose slab [qnode, qnode->top) contains the
	 * chunk, using the same manual red-black tree descent as
	 * quantum_free_chunk. The previous implementation relied on
	 * cdsl_rbtreeTraverseTarget, which only invokes its callback on an
	 * exact key match - interior chunks were never found and the size
	 * query silently returned 0.
	 */
	rbtreeNode_t* cnode = cdsl_rbtreeTop(&root->addr_rbroot);
	while(cnode) {
		quantumNode_t* qnode = container_of(cnode, quantumNode_t, addr_rbnode);
		if((size_t) chunk < (size_t) qnode) {
			cnode = cdsl_rbtreeGoLeft(cnode);
		} else if((size_t) chunk >= (size_t) qnode->top) {
			cnode = cdsl_rbtreeGoRight(cnode);
		} else {
			return qnode->quantum;
		}
	}
	return 0;
}


int quantum_free_chunk(quantumRoot_t* root, void* chunk) {
	if(!chunk)
		return FALSE;
	rbtreeNode_t* cnode = cdsl_rbtreeTop(&root->addr_rbroot);
	quantumNode_t* qnode;
	int depth = 0;


	// find original quantum node by looking up address tree (red black tree)
	while(cnode) {
		qnode = container_of(cnode,quantumNode_t, addr_rbnode);
		if((size_t) chunk < (size_t) qnode) {
			cnode = cdsl_rbtreeGoLeft(cnode);
		} else if((size_t) chunk >= (size_t) qnode->top) {
			cnode = cdsl_rbtreeGoRight(cnode);
		} else {
			/*
			 *  original quantum node found
			 *  free chunk
			 */
			quantum_node_free_unit(qnode, chunk);
			if(qnode->free_cnt == qnode->qcnt) {
				/*
				 * if quantum node is completely full
				 * and leaf node, we can free it to cache
				 */
				if(!qnode->parent) {
					quantum_t* quantum = (quantum_t*) cdsl_rbtreeLookup(&root->quantum_tree, (trkey_t) qnode->quantum);
					if (!quantum) {
						fprintf(stderr, "Ivalid Quantum %d\n", qnode->quantum);
						exit(-1);
					}
					quantum = container_of(quantum, quantum_t, qtree_node);
					if(qnode->left || qnode->right) {
						/*
						 * the root slab is fully free but this quantum class
						 * still owns other slabs. Clearing the entry pointer
						 * here would orphan the whole subtree (leak), so keep
						 * the tree - the freed units stay reusable.
						 */
						DBG_TRACE("QKEEP-ROOT slab %lx class %u free %u/%u thread %lx\n",
							(size_t) qnode, (unsigned) qnode->quantum, qnode->free_cnt, qnode->qcnt, (size_t) pthread_self());
						return TRUE;
					}
					/*
					 * the only slab of this quantum class became fully free:
					 * reclaim it. (The previous implementation only cleared
					 * the entry pointer and leaked the slab.)
					 */
					DBG_TRACE("QDROP-ROOT-LEAF slab %lx class %u thread %lx\n",
						(size_t) qnode, (unsigned) qnode->quantum, (size_t) pthread_self());
					cdsl_rbtreeDelete(&root->addr_rbroot, (trkey_t) qnode);
					quantum->entry = NULL;
					wtreeNode_t* free_q = wtree_nodeInit(&root->quantum_pool, qnode, (size_t) qnode->top - (size_t) qnode, NULL);
					wtree_addNode(&root->quantum_pool, free_q, TRUE, &depth);
					if(depth > QUANTUM_POOL_PURGE_DEPTH_THRESHOLD) {
						wtree_purge(&root->quantum_pool);
					}
					return TRUE;
				}

				quantumNode_t* nchild = NULL;
				if(qnode->left && qnode->right) {
					return TRUE;
				} else if(qnode->right) {
					nchild = qnode->right;
					nchild->parent = qnode->parent;
				} else if(qnode->left) {
					nchild = qnode->left;
					nchild->parent = qnode->parent;
				}

				DBG_TRACE("QSPLICE slab %lx class %u parent %lx nchild %lx free %u/%u thread %lx\n",
					(size_t) qnode, (unsigned) qnode->quantum, (size_t) qnode->parent,
					(size_t) nchild, qnode->free_cnt, qnode->qcnt, (size_t) pthread_self());
				// free quantum node to quantum pool
				// delete linkage from the parent node
				if(qnode->parent->right == qnode) {
					qnode->parent->right = nchild;
				} else if(qnode->parent->left == qnode){
					qnode->parent->left = nchild;
				} else {
					// unexpected linkage from parent node
					fprintf(stderr, "Quantum Corruption happend : Bad Parent Reference");
					exit(-1);
				}

				// delete quantum node from address lookup tree
				cdsl_rbtreeDelete(&root->addr_rbroot,(trkey_t) qnode);
				wtreeNode_t* free_q = wtree_nodeInit(&root->quantum_pool,qnode, (size_t) qnode->top - (size_t) qnode, NULL);
				wtree_addNode(&root->quantum_pool,free_q,TRUE, &depth);
			}
			if(depth > QUANTUM_POOL_PURGE_DEPTH_THRESHOLD) {
				wtree_purge(&root->quantum_pool);
			}
			return TRUE;
		}
	}
	fprintf(stderr, "invalid chunk is freed %lx (thread %lx)\n", (size_t) chunk, (size_t) pthread_self());
	/* diagnostic: which trees (if any) hold a slab covering this chunk? */
	dbg_cover_chunk = chunk;
	dbg_covered_rb = 0;
	dbg_covered_cl = 0;
	cdsl_rbtreeTraverse(&root->addr_rbroot, dbg_cover_addr_cb, ORDER_INC, root);
	cdsl_rbtreeTraverse(&root->quantum_tree, dbg_cover_class_cb, ORDER_INC, root);
	fprintf(stderr, "DBG coverage of %lx: addr_rbroot=%d class_trees=%d\n",
		(size_t) chunk, dbg_covered_rb, dbg_covered_cl);
	quantum_debug_verify(root, "invalid-chunk");
	quantum_print(root);
	exit(-1);
}

void quantum_try_purge_cache(quantumRoot_t* root) {
	if(!root)
		return;
	cdsl_rbtreeTraverse(&root->addr_rbroot, try_purge_for_each_qnode, ORDER_INC, root);
	quantumNode_t* qnode;
	wtreeNode_t* pnode;
	while((qnode = (quantumNode_t*) cdsl_slistRemoveHead(&root->clr_lentry))) {
		qnode = container_of(qnode, quantumNode_t, clr_lhead);
		if(!cdsl_rbtreeDelete(&root->addr_rbroot, (size_t) qnode)) {
			fprintf(stderr, "Null node is detected in purge op.");
			exit(-1);
		}
		pnode = wtree_nodeInit(&root->quantum_pool,qnode, (size_t) qnode->top - (size_t) qnode, NULL);
		wtree_addNode(&root->quantum_pool, pnode, TRUE, NULL);
	}
	wtree_purge(&root->quantum_pool);
}

void quantum_cleanup(quantumRoot_t* root) {
	/*
	 * cleanup force memory mapped to unmap,
	 * after cleanup invoked, referencing memory allocated raise segmentation fault
	 */
	if(!root)
		return;
	slistEntry_t clr_entry;
	wt_unmap_func_t unmapper = root->adapter.onfree;
	cdsl_slistEntryInit(&clr_entry);
	wtree_traverseBaseNode(&root->quantum_pool, force_purge_for_each_pool, &clr_entry);
	cleanupNode_t* clr_node;
	while((clr_node = (cleanupNode_t*) cdsl_slistRemoveHead(&clr_entry))) {
		clr_node = container_of(clr_node, cleanupNode_t, clr_lhead);
		unmapper(clr_node->node.top - clr_node->node.base_size,clr_node->node.base_size,&clr_node->node, NULL);
	}
}



void quantum_print(quantumRoot_t* root) {
	if(!root)
		return;
	printf("\n");
	cdsl_rbtreeTraverse(&root->quantum_tree, for_each_quantum_print, ORDER_INC, root);
	printf("\n");
}



static void quantum_init(quantum_t* quantum, uint16_t qsz) {
	if(!quantum)
		return;
	quantum->entry = NULL;
	cdsl_rbtreeNodeInit(&quantum->qtree_node,qsz);
}


static void quantum_node_init(quantumNode_t* node, uint16_t qsz, ssize_t hsz, BOOL base) {
	if(!node)
		return;
	node->quantum = qsz;
	node->parent = NULL;
	node->qcnt = QUANTUM_COUNT_MAX;
	node->left = node->right = NULL;
	node->top = (void*) (((size_t) node) + qsz * QUANTUM_COUNT_MAX);
	cdsl_rbtreeNodeInit(&node->addr_rbnode, (trkey_t) node);
	cdsl_slistNodeInit(&node->clr_lhead);
	memset(node->map, 0xff, sizeof(qmap_t) *  QMAP_COUNT);
	qmap_t msk = 1;
	qmap_t *map = node->map;

	/*
	 * clear bitmap for occupied area used by header.
	 *
	 * The header spans ceil(hsz / qsz) units, so exactly that many bits
	 * must be cleared. The previous loop marked floor((hsz - 1) / qsz)
	 * units - always one short - so the last header unit stayed marked
	 * free and became allocatable. That unit overlaps the tail of
	 * quantumNode_t (the bitmap words themselves), letting user writes
	 * through it corrupt the slab bitmap.
	 */
	while(hsz > 0) {
		*map &= ~msk;
		msk <<= 1;
		if(msk == 0) {
			map++;
			msk = 1;
		}
		node->qcnt--;
		hsz -= (ssize_t) qsz;
	}

	node->free_cnt = node->qcnt;
}


static void quantum_add(quantumRoot_t* root, quantum_t* quantum) {
	if(!root || !quantum)
		return;
	cdsl_rbtreeInsert(&root->quantum_tree, &quantum->qtree_node, FALSE);
}

static quantum_t* quantum_new(quantumRoot_t* root, size_t quantum_sz) {
	if(!root || !quantum_sz) return NULL;
	quantum_t* quantum = wtree_reclaim_chunk(&root->quantum_pool, sizeof(quantum_t), FALSE);
	quantumNode_t* qnode = wtree_reclaim_chunk(&root->quantum_pool, quantum_sz * QMAP_UNIT_OFFSET * QMAP_COUNT, TRUE);
	quantum_node_init(qnode, quantum_sz, sizeof(quantumNode_t), FALSE);
	quantum_init(quantum, quantum_sz);
	quantum_add(root,quantum);
	quantum_node_add(root, quantum, qnode);
	return quantum;
}


static void quantum_node_add(quantumRoot_t* root, quantum_t* quantum, quantumNode_t* qnode) {
	if(!quantum || !qnode || !root)
		return;
	quantum->entry = quantum_node_insert_rc(quantum->entry, qnode);
	quantum->entry->parent = NULL;
	cdsl_rbtreeInsert(&root->addr_rbroot, &qnode->addr_rbnode, FALSE);
	DBG_TRACE("QADD slab %lx class %u entry %lx thread %lx\n",
		(size_t) qnode, (unsigned) qnode->quantum, (size_t) quantum->entry, (size_t) pthread_self());
}

static quantumNode_t* quantum_node_insert_rc(quantumNode_t* parent, quantumNode_t* item) {
	if(!parent)
		return item;
	if((size_t)parent < (size_t) item) {
		parent->right = quantum_node_insert_rc(parent->right, item);
		if(!parent->right)
			return parent;
		parent->right->parent = parent;
		if(parent->right->free_cnt > parent->free_cnt) {
			parent = quantum_node_rotate_left(parent);
		}
	} else if((size_t) parent > (size_t) item) {
		parent->left = quantum_node_insert_rc(parent->left, item);
		if(!parent->left)
			return parent;
		parent->left->parent = parent;
		if(parent->left->free_cnt > parent->free_cnt) {
			parent = quantum_node_rotate_right(parent);
		}
	} else {
		fprintf(stderr, "Quantum Node Collision\n");
		exit(-1);
	}
	return parent;

}

static quantumNode_t* quantum_node_rotate_right(quantumNode_t* qnode) {
	if(!qnode || !qnode->left)
		return qnode;
	quantumNode_t* top = qnode->left;
	top->parent = qnode->parent;

	qnode->left = top->right;
	if(top->right)
		top->right->parent = qnode;

	top->right = qnode;
	qnode->parent = top;
	return top;
}

static quantumNode_t* quantum_node_rotate_left(quantumNode_t* qnode) {
	if(!qnode || !qnode->right)
		return qnode;
	quantumNode_t* top = qnode->right;
	top->parent = qnode->parent;

	qnode->right = top->left;
	if(top->left)
		top->left->parent = qnode;

	top->left = qnode;
	qnode->parent = top;
	return top;
}


static void* quantum_node_alloc_unit(quantumNode_t* qnode) {
	if(!qnode || !qnode->free_cnt) 	return NULL;

	qmap_t* cmap = qnode->map;
	uint16_t offset = 0;
	qmap_t  vmap = 0;
	qmap_t  imap = 1;
	while(!*cmap && (offset < QUANTUM_COUNT_MAX)) {
		cmap++;
		offset += QMAP_UNIT_OFFSET;
	}
	vmap = *cmap;
	if(!vmap) {
		fprintf(stderr, "bitmap is corrupted\n");
		quantum_node_print(qnode, 0);
		exit(-1);
	}
	while(!(vmap & 1) && (offset < QUANTUM_COUNT_MAX)) {
		vmap >>= 1;
		imap <<= 1;
		offset++;
	}
	*cmap &= ~imap;
	qnode->free_cnt--;
	/*
	 * bit `offset` was just cleared, so the unit described by that bit is
	 * unit #offset, i.e. located at qnode + offset * quantum. The previous
	 * code returned qnode + (offset + 1) * quantum, which handed out the
	 * unit *after* the one it marked occupied. Consequences: two callers
	 * could receive the same unit (its bit stayed set as free), the marked
	 * unit was leaked forever, and every free inflated free_cnt by one.
	 * The inflated free_cnt could reach qcnt while units were still live,
	 * triggering a premature slab collapse; the recycled slab then made
	 * later frees of still-live chunks fail with "invalid chunk is freed".
	 */
	uint8_t* chnk = &((uint8_t*) qnode)[offset * qnode->quantum];
	if((size_t) qnode->top < (size_t) chnk) {
		exit(-1);
	}
	return chnk;
}


static void quantum_node_free_unit(quantumNode_t* qnode, void* chunk) {
	if(!qnode)
		return;
	size_t offset = (size_t)chunk - (size_t)qnode;
	uint16_t bmoffset = offset / qnode->quantum;
	qmap_t* cmap = qnode->map;
	while(!(bmoffset < QMAP_UNIT_OFFSET)) {
		cmap++;
		bmoffset -= QMAP_UNIT_OFFSET;
	}
	*cmap |= ((qmap_t) 1 << bmoffset);
	qnode->free_cnt++;
}


static DECLARE_TRAVERSE_CALLBACK(try_purge_for_each_qnode) {
	if(!node)
		return TRAVERSE_BREAK;
	quantumNode_t* qnode = container_of(node, quantumNode_t, addr_rbnode);
	quantumRoot_t* root = (quantumRoot_t*) arg;

	if(qnode->free_cnt == qnode->qcnt) {
		if(qnode->left && qnode->right) {
			/*
			 * can't be purged
			 */
			return TRAVERSE_OK;
		} else if(qnode->left) {
			if(qnode->parent) {
				if(qnode->parent->right == qnode) {
					qnode->parent->right = qnode->left;
					qnode->left->parent = qnode->parent;
				} else if(qnode->parent->left == qnode) {
					qnode->parent->left = qnode->left;
					qnode->left->parent = qnode->parent;
				} else {
					fprintf(stderr, "Invalid Parent Node in quantum tree purge op.\n");
					exit(-1);
				}
			} else {
				qnode->left->parent = qnode->parent;
			}
		} else if(qnode->right) {
			if(qnode->parent) {
				if(qnode->parent->right == qnode) {
					qnode->parent->right = qnode->right;
					qnode->right->parent = qnode->parent;
				} else if(qnode->parent->left == qnode) {
					qnode->parent->left = qnode->right;
					qnode->right->parent = qnode->parent;
				} else {
					fprintf(stderr, "Invalid Parent Node in quantum tree purge op.\n");
					exit(-1);
				}
			} else {
				qnode->right->parent = qnode->parent;
			}
		} else {
			if(qnode->parent) {
				if(qnode->parent->right == qnode) {
					qnode->parent->right = NULL;
				} else if(qnode->parent->left == qnode) {
					qnode->parent->left = NULL;
				} else {
					fprintf(stderr, "Invalid Parent Node in quantum tree purge op.\n");
					exit(-1);
				}
			}
		}
		cdsl_slistPutHead(&root->clr_lentry, &qnode->clr_lhead);
	}
	return TRAVERSE_OK;
}



static DECLARE_TRAVERSE_CALLBACK(for_each_quantum_print) {
	if(!node)
		return TRAVERSE_BREAK;
	quantum_t* qt = container_of(node, quantum_t, qtree_node);
	quantum_node_print_rc(qt->entry, 0);
	return 0;
}


static DECLARE_WTREE_TRAVERSE_CALLBACK(force_purge_for_each_pool) {
	if(!node) return FALSE;
	slistEntry_t* clr_list = (slistEntry_t*) arg;
	cleanupNode_t* clnode =  (cleanupNode_t*) ((size_t) node - offsetof(cleanupNode_t,node));
	cdsl_slistNodeInit(&clnode->clr_lhead);
	cdsl_slistPutHead(clr_list, &clnode->clr_lhead);
	return TRUE;
}


static void quantum_node_print_rc(quantumNode_t* qnode, int level) {
	if(!qnode)
		return;
	quantum_node_print_rc(qnode->right, level + 1);
	quantum_node_print(qnode, level);
	quantum_node_print_rc(qnode->left, level + 1);
}

static void quantum_node_print(quantumNode_t* qnode,int level) {
	int l = level;
	while(l--)
		printf("\t");
	printf("@ %lx ~ %lx {Q : %d | usage : %u /  %u } (%u)\n",(size_t) qnode, (size_t) qnode->top ,qnode->quantum, qnode->free_cnt, qnode->qcnt,level );
}



