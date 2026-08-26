#include "buddy.h"
#include <stdlib.h>
#include <string.h>

#define MAX_RANK 16
#define PAGE_SZ  4096L

/* Global buddy state */
static unsigned char *g_base = (unsigned char *)0;
static long g_npages = 0;

static int *g_next = (int *)0;       /* free-list next pointer per page index */
static int *g_free_rank = (int *)0;  /* rank if page is head of a free block, else 0 */
static int *g_alloc_rank = (int *)0; /* rank if page is head of an allocated block, else 0 */

static int  g_head[MAX_RANK + 1];    /* free list head (page index) per rank, -1 = empty */
static long g_cnt[MAX_RANK + 1];     /* number of free blocks per rank */

/* insert block idx at front of rank r free list */
static void list_insert(int r, int idx)
{
    g_next[idx] = g_head[r];
    g_head[r] = idx;
    g_free_rank[idx] = r;
    g_cnt[r]++;
}

/* remove block idx from rank r free list; prev is index of preceding
 * block in the list, or -1 if idx is the head */
static void list_remove(int r, int idx, int prev)
{
    if (prev < 0)
        g_head[r] = g_next[idx];
    else
        g_next[prev] = g_next[idx];
    g_free_rank[idx] = 0;
    g_cnt[r]--;
}

/* remove block idx from rank r free list (searches for predecessor) */
static void list_remove_by_idx(int r, int idx)
{
    int prev = -1;
    int cur = g_head[r];
    while (cur >= 0) {
        if (cur == idx) {
            list_remove(r, idx, prev);
            return;
        }
        prev = cur;
        cur = g_next[cur];
    }
}

int init_page(void *p, int pgcount)
{
    int r;
    long off, rem;

    if (!p || pgcount <= 0)
        return -EINVAL;

    if (g_next)
        free(g_next);
    if (g_free_rank)
        free(g_free_rank);
    if (g_alloc_rank)
        free(g_alloc_rank);

    g_base = (unsigned char *)p;
    g_npages = pgcount;

    g_next = (int *)malloc((size_t)pgcount * sizeof(int));
    g_free_rank = (int *)calloc((size_t)pgcount, sizeof(int));
    g_alloc_rank = (int *)calloc((size_t)pgcount, sizeof(int));

    if (!g_next || !g_free_rank || !g_alloc_rank) {
        g_base = (unsigned char *)0;
        g_npages = 0;
        return -ENOSPC;
    }

    for (r = 0; r <= MAX_RANK; r++) {
        g_head[r] = -1;
        g_cnt[r] = 0;
    }

    /* Decompose the pool into maximal power-of-two, aligned chunks.
     * Each chunk becomes one free block whose rank = log2(size) + 1. */
    off = 0;
    rem = pgcount;
    while (rem > 0) {
        long sz = 1;
        while (sz * 2 <= rem && sz * 2 <= (1L << (MAX_RANK - 1)) &&
               (off % (sz * 2)) == 0)
            sz *= 2;

        r = 1;
        {
            long s = sz;
            while (s > 1) {
                s >>= 1;
                r++;
            }
        }
        list_insert(r, (int)off);
        off += sz;
        rem -= sz;
    }

    return OK;
}

void *alloc_pages(int rank)
{
    int r, idx, prev, cur, minprev, minidx;

    if (rank < 1 || rank > MAX_RANK)
        return ERR_PTR(-EINVAL);

    /* find the smallest rank >= rank that has a free block */
    r = rank;
    while (r <= MAX_RANK && g_cnt[r] == 0)
        r++;
    if (r > MAX_RANK)
        return ERR_PTR(-ENOSPC);

    /* pick the lowest-address free block of rank r */
    minidx = -1;
    minprev = -1;
    prev = -1;
    cur = g_head[r];
    while (cur >= 0) {
        if (minidx < 0 || cur < minidx) {
            minidx = cur;
            minprev = prev;
        }
        prev = cur;
        cur = g_next[cur];
    }

    list_remove(r, minidx, minprev);

    /* split down to the requested rank, keeping the lower half */
    while (r > rank) {
        r--;
        list_insert(r, minidx + (1 << (r - 1)));
    }

    g_alloc_rank[minidx] = rank;
    return (void *)(g_base + (long)minidx * PAGE_SZ);
}

int return_pages(void *p)
{
    long off;
    int idx, r;

    if (!p || !g_base)
        return -EINVAL;

    off = (long)((unsigned char *)p - g_base);
    if (off < 0 || off >= g_npages * PAGE_SZ)
        return -EINVAL;
    if (off % PAGE_SZ != 0)
        return -EINVAL;

    idx = (int)(off / PAGE_SZ);
    r = g_alloc_rank[idx];
    if (r <= 0)
        return -EINVAL; /* not the start of a currently allocated block */

    g_alloc_rank[idx] = 0;

    /* merge with free buddies as long as possible */
    while (r < MAX_RANK) {
        int size = 1 << (r - 1);
        int buddy = idx ^ size;
        if ((long)buddy + size <= g_npages && g_free_rank[buddy] == r) {
            list_remove_by_idx(r, buddy);
            if (buddy < idx)
                idx = buddy;
            r++;
        } else {
            break;
        }
    }

    list_insert(r, idx);
    return OK;
}

int query_ranks(void *p)
{
    long off;
    int idx, r;

    if (!p || !g_base)
        return -EINVAL;

    off = (long)((unsigned char *)p - g_base);
    if (off < 0 || off >= g_npages * PAGE_SZ)
        return -EINVAL;
    if (off % PAGE_SZ != 0)
        return -EINVAL;

    idx = (int)(off / PAGE_SZ);

    /* head of an allocated block */
    if (g_alloc_rank[idx] > 0)
        return g_alloc_rank[idx];

    /* inside an allocated block: find the containing block */
    for (r = MAX_RANK; r >= 1; r--) {
        int size = 1 << (r - 1);
        int s = idx & ~(size - 1);
        if (s < g_npages && g_alloc_rank[s] == r)
            return r;
    }

    /* unallocated: rank of the maximal free block containing it */
    for (r = MAX_RANK; r >= 1; r--) {
        int size = 1 << (r - 1);
        int s = idx & ~(size - 1);
        if (s < g_npages && g_free_rank[s] == r)
            return r;
    }

    return -EINVAL;
}

int query_page_counts(int rank)
{
    if (rank < 1 || rank > MAX_RANK)
        return -EINVAL;
    return (int)g_cnt[rank];
}
