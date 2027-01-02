/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2026 OpenMV, LLC.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * Unified memory allocator.
 *
 * Usage:
 *
 * - Use UMA for C working buffers (frame buffers, scratch, DMA buffers). Python
 *   objects, and memory that should live as long as one, belong on the GC heap.
 * - uma_malloc(), uma_malign(), uma_calloc() and uma_realloc() raise MemoryError
 *   on failure. They return NULL only with UMA_MAYBE, or for a size of 0.
 * - Blocks without UMA_PERSIST are freed by uma_collect(), which runs whenever
 *   Python code catches an exception (MICROPY_VM_HOOK_EXC). In a scheduled
 *   callback or while locked, it runs on the VM's next branch outside of them
 *   (MICROPY_VM_HOOK_LOOP). Do not keep them past the call that allocated them.
 *   Polling events while holding them is safe, but C code that calls into Python
 *   while holding such blocks must wrap the call in uma_collect_lock()/
 *   uma_collect_unlock(), and unlock on the exception path too (nlr_push(), see
 *   modules/py_protocol.c).
 *   A lock left held disables uma_collect() until a hard reset; uma_init() does
 *   not clear it.
 * - uma_init() recreates all pools on soft reset, so UMA_PERSIST blocks do not
 *   survive one either. Pointers to them in static state must be reset.
 * - UMA_PERSIST blocks cannot be reallocated: uma_realloc() raises RuntimeError.
 * - Pools are picked by memory attribute: an exact match first, then a pool that
 *   shares any attribute, then the UMA_DEFAULT pool. UMA_STRICT allows only an
 *   exact match.
 */
#ifndef __UMALLOC_H__
#define __UMALLOC_H__

#if !defined(LINKER_SCRIPT)
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#endif

// Memory attributes (bits 0-7)
#define UMA_FAST            (1 << 0)
#define UMA_ITCM            (1 << 1)
#define UMA_DTCM            (1 << 2)
#define UMA_DMA_D1          (1 << 3)
#define UMA_DMA_D2          (1 << 4)
#define UMA_DMA_D3          (1 << 5)
#define UMA_TRANSIENT       (1 << 6)    // Lent out whole by uma_transient_acquire().
#define UMA_EXTERNAL        (1 << 7)
#define UMA_MEM_ATTR_MASK   (0xFF)

// Allocation flags (bits 8+)
#define UMA_MAYBE           (1 << 8)    // Return NULL on failure instead of raising.
#define UMA_STRICT          (1 << 9)    // Only use a pool with exactly these attributes.
#define UMA_CACHE           (1 << 10)   // Align start and size to a cache line. Ignored by
                                        // uma_malign(). An in-place uma_realloc() keeps the
                                        // old start, so realloc only cache-aligned blocks.
#define UMA_PERSIST         (1 << 11)   // Survive uma_collect(). Never in a transient pool.

// Pool properties (bits 16+)
#define UMA_DEFAULT         (1 << 16)

#if !defined(LINKER_SCRIPT)
#ifndef UMA_MAX_POOLS
#define UMA_MAX_POOLS       4
#endif

typedef struct {
    void *tlsf;
    size_t size;
    size_t free;
    size_t persist;
    size_t peak;
    uintptr_t base;
    uintptr_t end;
    uint32_t flags;
    bool acquired;  // Transient pool lent out by uma_transient_acquire().
} uma_pool_t;

typedef struct {
    size_t free_count;
    size_t free_bytes;
    size_t used_count;
    size_t used_bytes;
    size_t persist_count;
    size_t persist_bytes;
    size_t peak_bytes;
} uma_stats_t;

void uma_init0(void);
void uma_init(void);
void uma_fail(void);
int uma_pool_count(void);
uma_pool_t *uma_pool_get(int index);
void uma_pool_add(void *mem, size_t size, uint32_t flags);
uma_pool_t *uma_pool_find(const void *ptr, size_t size, uint32_t flags);
void *uma_malloc(size_t size, uint32_t flags);
void *uma_malign(size_t size, size_t align, uint32_t flags);
void *uma_calloc(size_t size, uint32_t flags);
void *uma_realloc(void *ptr, size_t size, uint32_t flags);
void  uma_free(void *ptr);
void  uma_collect(void);
void  uma_collect_vm(void);
void  uma_collect_lock(void);
void  uma_collect_unlock(void);
size_t uma_avail(uint32_t flags);
void uma_transient_acquire(void);
void uma_transient_release(void);
void uma_get_stats(int index, bool full, uma_stats_t *stats);
void uma_print_stats(int index);

#endif // !LINKER_SCRIPT
#endif /* __UMALLOC_H__ */
