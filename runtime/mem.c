/* Guest heap in the low 4 GB: reserved PROT_NONE, committed as it grows.
 * Small blocks (<= 4 KB): 16-byte size classes with free lists.
 * Large blocks: power-of-two bins, first fit, split when the rest is big. No coalescing yet. */
#define _GNU_SOURCE
#include "rt.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define HEAP_LO 0x10000000u
#define HEAP_HI 0xF0000000u
#define COMMIT_STEP (4u << 20)
#define HDR 16u
#define MAGIC 0x48454150u /* "HEAP" */
#define SMALL_MAX 4096u
#define NSMALL (SMALL_MAX / 16 + 1)
#define NBINS 33
#define SPLIT_MIN (64u << 10)

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static u32 top = HEAP_LO, committed = HEAP_LO;
static u32 small_free[NSMALL];
static u32 big_free[NBINS];
static u64 in_use, peak;

/* Header (16 bytes before the user pointer): [0] usable size, [4] magic, [8] next free. */
#define BSIZE(p) L32((p) - 16)
#define BMAGIC(p) L32((p) - 12)
#define BNEXT(p) L32((p) - 8)

static _Noreturn void oom(u32 n) {
  fprintf(stderr, "hm: guest heap exhausted (request %u, top %#x)\n", n, top);
  abort();
}

void hm_heap_init(void) {
  void *p = mmap((void *)(uptr)HEAP_LO, HEAP_HI - HEAP_LO, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (p != (void *)(uptr)HEAP_LO) { fprintf(stderr, "hm: cannot reserve guest heap\n"); abort(); }
}

static u32 bump(u32 n) {
  if ((u64)top + n > HEAP_HI) oom(n);
  if (top + n > committed) {
    u32 want = (top + n + COMMIT_STEP - 1) & ~(COMMIT_STEP - 1);
    if (want > HEAP_HI) want = HEAP_HI;
    if (mprotect((void *)(uptr)committed, want - committed, PROT_READ | PROT_WRITE)) oom(n);
    committed = want;
  }
  u32 r = top;
  top += n;
  return r;
}

static int bin_of(u32 n) { return 31 - __builtin_clz(n); }

u32 hm_malloc(u32 size) {
  u32 n = (size + 15) & ~15u;
  if (n == 0) n = 16;
  if (n < size) oom(size);
  pthread_mutex_lock(&lk);
  u32 p = 0;
  if (n <= SMALL_MAX) {
    u32 c = n / 16;
    if ((p = small_free[c])) small_free[c] = BNEXT(p);
    else { p = bump(n + HDR) + HDR; BSIZE(p) = n; }
  } else {
    for (int b = bin_of(n); b < NBINS && !p; b++) {
      u32 prev = 0;
      for (u32 q = big_free[b]; q; prev = q, q = BNEXT(q)) {
        if (BSIZE(q) < n) continue;
        if (prev) BNEXT(prev) = BNEXT(q); else big_free[b] = BNEXT(q);
        p = q;
        u32 rest = BSIZE(q) - n;
        if (rest >= SPLIT_MIN) {
          BSIZE(p) = n;
          u32 r = p + n + HDR;
          BSIZE(r) = rest - HDR; BMAGIC(r) = MAGIC;
          int rb = bin_of(rest - HDR);
          BNEXT(r) = big_free[rb]; big_free[rb] = r;
        }
        break;
      }
    }
    if (!p) { p = bump(n + HDR) + HDR; BSIZE(p) = n; }
  }
  BMAGIC(p) = MAGIC;
  in_use += BSIZE(p);
  if (in_use > peak) peak = in_use;
  pthread_mutex_unlock(&lk);
  return p;
}

void hm_free(u32 p) {
  if (!p) return;
  if (p < HEAP_LO || p >= top || BMAGIC(p) != MAGIC) {
    fprintf(stderr, "hm: free of bad pointer %#x\n", p);
    abort();
  }
  pthread_mutex_lock(&lk);
  u32 n = BSIZE(p);
  BMAGIC(p) = 0;
  in_use -= n;
  if (n <= SMALL_MAX) { u32 c = n / 16; BNEXT(p) = small_free[c]; small_free[c] = p; }
  else { int b = bin_of(n); BNEXT(p) = big_free[b]; big_free[b] = p; }
  pthread_mutex_unlock(&lk);
}

u32 hm_realloc(u32 p, u32 size) {
  if (!p) return hm_malloc(size);
  if (!size) { hm_free(p); return 0; }
  if (BSIZE(p) >= size) return p;
  u32 q = hm_malloc(size);
  memcpy((void *)(uptr)q, (void *)(uptr)p, BSIZE(p));
  hm_free(p);
  return q;
}

/* Guest stack: page-aligned block from the heap with a PROT_NONE guard page below it, so an
 * overflow faults instead of corrupting neighbouring heap blocks. Returns the usable bottom. */
u32 hm_stack_alloc(u32 size) {
  u32 raw = hm_malloc(size + 3 * 4096u);
  u32 guard = (raw + 4095u) & ~4095u;
  if (mprotect((void *)(uptr)guard, 4096, PROT_NONE)) { fprintf(stderr, "hm: stack guard failed\n"); abort(); }
  return guard + 4096u;
}

u32 hm_strdup(const char *s) {
  u32 n = (u32)strlen(s) + 1;
  u32 p = hm_malloc(n);
  memcpy((void *)(uptr)p, s, n);
  return p;
}

void hm_heap_stats(u64 *use, u64 *pk, u32 *tp) { *use = in_use; *pk = peak; *tp = top; }
