# wtree
[![Build Status](https://travis-ci.org/fritzprix/wtree.svg?branch=master)](https://travis-ci.org/fritzprix/wtree)   

> wtree is special case of binary heap for managing heap memory. binary heap (max heap) is a efficient algorithm for sorting element in specific order and so binary search tree does. I was fascinated to this point and wtree is an implementation effort of the idea. wtree can keep nodes in-order for two parameters at the same time. (here address & size) and I see this as good charateristics for heap. At first, heap has to search for valid memory chunk which satisfies requested size and allocate more memory segment from the system if requested chunk is not available. I believe this kind of task has been involved to fair amount of linear search or kind of but wtree keeps largest chunk on its top and makes this kind of task happen within almost constant time.  and second, heap also has to free memory fast and efficiently(minimize fragmentation and keep chunk as large as possible). wtree behaves like binary search tree to keep its nodes in-order by chunk address. so heap can easily find its neighbored chunks within amortized logN time and if the nodes is consecutive in address they can be merged easily. this characteristics provides additional benefit by keeping tree depth within reasonable level while minimizing fragmentation within heap. it also improve cache hit rate(locality) and overall memory usage efficiency.


## Detail

## Threading model
> Allocation state (quantum / bestfit / segment caches) is thread-local:
> each thread allocates and frees its own chunks without any locking.
>
> Freeing a chunk that another thread allocated is supported (issue #9).
> Foreign chunks are not touched in place; they are handed off through a
> small global registry plus per-thread handoff queues (see `xfree`).
> The owning thread drains its queue at its next allocation/free/realloc
> entry point and returns the memory to its own caches.
>
> **Cross-thread `yam_realloc` / `yam_malloc_size`:**
> Calling `yam_realloc()` on a chunk owned by another thread fails cleanly
> (returns `NULL` and leaves the original block intact) because the owning
> thread's lock-free allocator metadata cannot be read safely from another
> thread. Call `yam_realloc()` on the owning thread (or allocate + copy +
> `yam_free()` explicitly).
>
> **Thread exit & lifetime caveat:**
> When a thread exits, `yam_destroy()` unregisters its segments and
> immediately `munmap`s them back to the OS. Consequently:
> - Chunks allocated by a thread must not be accessed after that thread exits.
> - Post-exit `yam_free()` of an exited thread's chunks is a safe no-op
>   only while the OS has not reused that virtual address range for another
>   thread's `mmap` segment (inherent ABA limitation of `munmap`-on-exit
>   without orphan-segment retention). Free foreign chunks before their
>   owning thread exits whenever concurrent threads may map new segments.
>
> Diagnostics (off by default, zero cost when off):
> - `QUANTUM_VERIFY=1` runs a structural self-check of the quantum
>   allocator (per-class trees vs. address index, ordering, parent links)
>   after every malloc/calloc/realloc/free.
> - `QUANTUM_TRACE=1` traces quantum slab add/drop events to stderr.

## Dependencies
```
clang-3.6
python 2.7
pip
gnu make utility
jemalloc(for benchmark)
```

## How to build
> simple use
```
 > make config 
 > make all
```
> benchmark will consume 2GB of RAM and your CPUs at full load 
```
> make test
> ./yamalloc
```
> make install
> this will put static library at your /usr/local/lib 


## License
```
BSD-2
```

