// physmem.c - page frames from all of RAM (see drivers/physmem.h)
//
// RAM comes in chunks: the 2 MiB-aligned parts of the usable regions that
// the heap, the kernel and the boot modules do not use. Each chunk has a
// bitmap of its pages (from the heap); paging_init put all of RAM in the
// direct map.
#include "drivers/physmem.h"
#include "drivers/memory.h"
#include "drivers/paging.h"
#include "drivers/heap.h"
#include "core/multiboot2.h"
#include "lib/string.h"

#define CHUNK_ALIGN  LARGE_PAGE
#define MAX_CHUNKS   64
#define LOW_RESERVED (16ULL * 1024 * 1024)           /* kernel, page tables, SMP trampoline, ... */

typedef struct {
    uint64_t base, pages, free;
    uint64_t *bitmap;                                 /* 1 = in use */
    uint16_t *refs;                                   /* mappings of each page (copy-on-write, shared memory) */
    uint64_t hint;                                    /* where to look next (a word index) */
} chunk_t;

static chunk_t chunks[MAX_CHUNKS];
static int chunk_count;
static uint64_t total_pages, used_pages;

static void add_chunk(uint64_t start, uint64_t end) {
    start = (start + CHUNK_ALIGN - 1) & ~(CHUNK_ALIGN - 1);
    end &= ~(CHUNK_ALIGN - 1);
    if (end <= start || chunk_count == MAX_CHUNKS) return;
    chunk_t *c = &chunks[chunk_count];
    c->pages = (end - start) / PAGE_SIZE;
    c->bitmap = kmalloc((c->pages + 63) / 64 * 8);
    c->refs = kmalloc(c->pages * sizeof(uint16_t));
    if (!c->bitmap || !c->refs) {
        kfree(c->bitmap);
        kfree(c->refs);
        return;
    }
    memset(c->bitmap, 0, (c->pages + 63) / 64 * 8);
    c->base = start;
    c->free = c->pages;
    c->hint = 0;
    total_pages += c->pages;
    chunk_count++;
}

void physmem_init(uint64_t heap_start, uint64_t heap_end) {
    static mb2_region_t regions[32];
    int n = memory_get_regions(regions, 32);
    for (int i = 0; i < n; i++) {
        uint64_t s = regions[i].base, e = s + regions[i].length;
        if (s < LOW_RESERVED) s = LOW_RESERVED;
        if (e <= s) continue;
        /* Leave out the heap. */
        if (heap_start < e && heap_end > s) {
            if (heap_start > s) add_chunk(s, heap_start);
            if (heap_end < e) add_chunk(heap_end, e);
        } else {
            add_chunk(s, e);
        }
    }
}

static chunk_t *chunk_of(uint64_t phys) {
    for (int i = 0; i < chunk_count; i++)
        if (phys >= chunks[i].base && phys < chunks[i].base + chunks[i].pages * PAGE_SIZE) return &chunks[i];
    return 0;
}

int page_owned(uint64_t phys) {
    return chunk_of(phys) != 0;
}

/* The pages freed last, handed out first (as Linux's per-CPU page lists): a
 * program that unmaps and maps again (malloc, a pipe's reader, a fault test)
 * gets pages still in the cache, and under a hypervisor pages the host has
 * already backed; the bitmap's next-fit walk gives cold, never-touched ones.
 * The bitmap stays the truth: an entry is only a guess, checked when used. */
#define HOT_PAGES 4096                     /* 16 MiB of them (32 KiB of list) */
static uint64_t hot[HOT_PAGES];
static int hot_count;

static uint64_t take_hot(void) {
    while (hot_count > 0) {
        uint64_t phys = hot[--hot_count];
        chunk_t *c = chunk_of(phys);
        if (!c) continue;
        uint64_t page = (phys - c->base) / PAGE_SIZE, bit = 1ULL << (page % 64);
        if (c->bitmap[page / 64] & bit) continue;       /* taken by the walk meanwhile */
        c->bitmap[page / 64] |= bit;
        c->refs[page] = 1;
        c->free--;
        used_pages++;
        return phys;
    }
    return 0;
}

uint64_t page_alloc(void) {
    uint64_t phys = take_hot();
    if (phys) return phys;
    for (int i = 0; i < chunk_count; i++) {
        chunk_t *c = &chunks[i];
        if (!c->free) continue;
        uint64_t words = (c->pages + 63) / 64;
        for (uint64_t k = 0; k < words; k++) {
            uint64_t w = (c->hint + k) % words;
            if (c->bitmap[w] == ~0ULL) continue;
            int bit = __builtin_ctzll(~c->bitmap[w]);
            uint64_t page = w * 64 + (uint64_t)bit;
            if (page >= c->pages) continue;
            c->bitmap[w] |= 1ULL << bit;
            c->refs[page] = 1;
            c->free--;
            c->hint = w;
            used_pages++;
            return c->base + page * PAGE_SIZE;
        }
    }
    return 0;
}

void page_free(uint64_t phys) {
    chunk_t *c = chunk_of(phys);
    if (!c) return;
    uint64_t page = (phys - c->base) / PAGE_SIZE;
    uint64_t bit = 1ULL << (page % 64);
    if (!(c->bitmap[page / 64] & bit)) return;          /* not in use: a double free */
    if (c->refs[page] > 1) {                            /* still mapped elsewhere */
        c->refs[page]--;
        return;
    }
    c->refs[page] = 0;
    c->bitmap[page / 64] &= ~bit;
    c->free++;
    used_pages--;
    if (hot_count < HOT_PAGES) hot[hot_count++] = phys;
}

void page_ref(uint64_t phys) {
    chunk_t *c = chunk_of(phys);
    if (c) c->refs[(phys - c->base) / PAGE_SIZE]++;
}

int page_refcount(uint64_t phys) {
    chunk_t *c = chunk_of(phys);
    return c ? c->refs[(phys - c->base) / PAGE_SIZE] : 1;
}

uint64_t physmem_total(void) { return total_pages * PAGE_SIZE; }
uint64_t physmem_used(void) { return used_pages * PAGE_SIZE; }
