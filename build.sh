#!/bin/bash
# Manual build of wtree (yamalloc) + test programs.
# The original build system (jconfigpy/python2) is obsolete; this script
# compiles the library sources plus the pinned cdsl dependency directly.
# Usage: ./build.sh [extra_test_sources...]
#   e.g. ./build.sh test/cross_thread_free.c
set -e
cd "$(dirname "$0")"

CC=${CC:-gcc}
OPT=${OPT:--O0}
CFLAGS="-std=gnu11 $OPT -g -Wall -Wno-unused-variable -Wno-unused-but-set-variable -Wno-format-truncation -Iinclude -Idep/include -Idep/include/arch/x86_64 -I. -Isource"
LDFLAGS="-lpthread"

LIB_SRCS="source/yamalloc.c source/wtree.c source/segment.c source/quantum.c source/bestfit.c source/bin.c source/xfree.c"
DEP_SRCS="dep/source/base_tree.c dep/source/base_list.c dep/source/cdsl_rbtree.c dep/source/cdsl_slist.c"

mkdir -p build
rm -f build/*.o build/*.out

OBJS=""
for src in $LIB_SRCS $DEP_SRCS; do
	obj="build/$(basename $(dirname $src))_$(basename ${src%.c}).o"
	$CC $CFLAGS -c "$src" -o "$obj"
	OBJS="$OBJS $obj"
done

# link a test program for each extra source given
for src in "$@"; do
	base=$(basename ${src%.c})
	$CC $CFLAGS -c "$src" -o "build/${base}.o"
	$CC -o "build/${base}.out" "build/${base}.o" $OBJS $LDFLAGS
	echo "linked build/${base}.out"
done
