/*
 * segmapper.h
 *
 *  Created on: Jun 23, 2016
 *      Author: innocentevil
 */

#ifndef INCLUDE_SEGMENT_H_
#define INCLUDE_SEGMENT_H_

#include <pthread.h>

#include "wtree.h"
#include "cdsl_rbtree.h"

#ifdef __cplusplus
extern "C" {
#endif


typedef struct {
	rbtreeRoot_t     cache_root;     // segment cache red black tree root
	wt_map_func_t     mapper;         // underlying mapper
	wt_unmap_func_t   unmapper;       // underlying unmapper
	slistEntry_t      clr_lentry;     // list entry for segment cache to be cleared
	void*             ext_ctx;        // external context header
} segmentRoot_t;

/*
 * maximum number of segment ranges tracked per segment cache.
 * each segment is at least SEGMENT_MIN_SIZE (16MB), so this allows
 * up to 8GB of segments per cache before bailing out.
 */
#ifndef XSEG_RANGE_CAP
#define XSEG_RANGE_CAP			512
#endif

typedef struct {
	void*			base;		/* segment base address */
	size_t			sz;			/* segment size in bytes */
} segmentRange_t;

typedef struct {
	rbtreeNode_t     rbnode;         // segment cache red black tree node
	rbtreeRoot_t     addr_rbroot;    // address lookup tree
	wtreeRoot_t       seg_pool;       // memory segment pool
	size_t            total_sz;       // total size in bytes
	size_t            free_sz;        // free size in bytes
	segmentRoot_t*    root;           // reference to parent segroot
	void*             bootstrap_seg;  // reference to segment which contains this cache header
	void*             ext_ctx;
	segmentRange_t    ranges[XSEG_RANGE_CAP];	// sorted segment ranges for fast containment check
	int               range_cnt;		// number of valid entries in ranges
} segmentCache_t;

extern void segment_root_init(segmentRoot_t* root, void* ext_ctx, wt_map_func_t mapper, wt_unmap_func_t unmapper);
extern void segment_create_cache(segmentRoot_t* root, trkey_t cache_id);
extern BOOL segment_is_from_cache(segmentRoot_t* root, trkey_t cache_id, void* addr);
extern void* segment_map(segmentRoot_t* root, trkey_t cache_id, size_t sz);
extern void segment_unmap(segmentRoot_t* root, trkey_t cache_id, void* addr, size_t sz);
extern void segment_print_cache(segmentRoot_t* root, trkey_t cache_id);
extern void segment_purge_target_cache(segmentRoot_t* root, trkey_t cache_id);
extern void segment_purge_caches(segmentRoot_t* root);
extern void segment_cleanup(segmentRoot_t* root);


#ifdef __cplusplus
}
#endif

#endif /* INCLUDE_SEGMENT_H_ */
