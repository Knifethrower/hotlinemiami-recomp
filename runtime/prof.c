/* HM_PROF=<seconds>: sampling profiler for the game's main thread (diagnosis).
 * A per-thread CPU-time timer interrupts the main thread every millisecond of its CPU time; the SIGPROF handler
 * records the pc (self time) and walks the frame-pointer chain (inclusive time per caller). Lifted functions are
 * host C functions (F_<guest addr>), so the host chain is the guest call chain. Every <seconds> a helper thread
 * prints the top functions to stderr (dladdr names: F_xxxxxxxx, hm_*, I_*, or the library) and resets. */
#define _GNU_SOURCE
#include "rt.h"
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define TBITS 16
#define TSIZE (1u << TBITS)
#define DEPTH 32
typedef struct { uptr pc; u32 n; } Slot;
static Slot self_t[TSIZE], incl_t[TSIZE];
static u32 samples, lost;
static uptr stk_lo, stk_hi;

static void add(Slot *t, uptr pc) {
  u32 h = (u32)((pc >> 2) * 2654435761u) >> (32 - TBITS);
  for (u32 k = 0; k < 64; k++, h = (h + 1) & (TSIZE - 1)) {
    uptr cur = __atomic_load_n(&t[h].pc, __ATOMIC_RELAXED);
    if (cur == pc || (!cur && __atomic_compare_exchange_n(&t[h].pc, &cur, pc, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) || cur == pc) {
      __atomic_fetch_add(&t[h].n, 1, __ATOMIC_RELAXED);
      return;
    }
  }
  __atomic_fetch_add(&lost, 1, __ATOMIC_RELAXED);
}

static void on_prof(int sig, siginfo_t *si, void *ucv) {
  (void)sig; (void)si;
  ucontext_t *uc = ucv;
  uptr pc, fp;
#if defined(__aarch64__)
  pc = (uptr)uc->uc_mcontext.pc; fp = (uptr)uc->uc_mcontext.regs[29];
#elif defined(__x86_64__)
  pc = (uptr)uc->uc_mcontext.gregs[REG_RIP]; fp = (uptr)uc->uc_mcontext.gregs[REG_RBP];
#else
  return;
#endif
  __atomic_fetch_add(&samples, 1, __ATOMIC_RELAXED);
  add(self_t, pc);
  add(incl_t, pc);
  uptr seen[DEPTH]; int ns = 0;
  for (int d = 0; d < DEPTH; d++) {   /* frame record: [fp] = caller fp, [fp+8] = return address */
    if (fp < stk_lo || fp + 16 > stk_hi || (fp & 7)) break;
    uptr ret = ((uptr *)fp)[1], next = ((uptr *)fp)[0];
    if (!ret) break;
    int dup = 0;   /* count a function once per sample even when it recurses */
    for (int i = 0; i < ns; i++) if (seen[i] == ret) dup = 1;
    if (!dup) { seen[ns++] = ret; add(incl_t, ret - 1); }
    if (next <= fp) break;
    fp = next;
  }
}

typedef struct { const char *name; uptr base; u32 n; } Agg;
static int by_n(const void *a, const void *b) { return (int)((const Agg *)b)->n - (int)((const Agg *)a)->n; }

/* Merge pcs into functions by dladdr symbol start, then print the top entries. */
static void report(Slot *t, u32 total, const char *what) {
  static Agg agg[TSIZE];
  int na = 0;
  for (u32 i = 0; i < TSIZE; i++) {
    uptr pc = t[i].pc; u32 n = t[i].n;
    if (!pc || !n) continue;
    Dl_info di;
    const char *name = "?"; uptr base = pc;
    if (dladdr((void *)pc, &di)) {
      if (di.dli_sname) { name = di.dli_sname; base = (uptr)di.dli_saddr; }
      else if (di.dli_fname) { name = strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname; base = (uptr)di.dli_fbase; }
    }
    int j = 0;
    while (j < na && agg[j].base != base) j++;
    if (j == na) { if (na == TSIZE) continue; agg[na++] = (Agg){ name, base, 0 }; }
    agg[j].n += n;
  }
  qsort(agg, (size_t)na, sizeof agg[0], by_n);
  fprintf(stderr, "prof: %s (of %u samples):\n", what, total);
  for (int j = 0; j < na && j < 40; j++)
    fprintf(stderr, "prof:   %5.1f%%  %6u  %s\n", total ? 100.0 * agg[j].n / total : 0.0, agg[j].n, agg[j].name);
}

static pthread_mutex_t dump_lk = PTHREAD_MUTEX_INITIALIZER;
static int round_no;
static struct timespec window_start;
static void dump_window(void) {
  pthread_mutex_lock(&dump_lk);
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  double secs = (double)(now.tv_sec - window_start.tv_sec) + (now.tv_nsec - window_start.tv_nsec) / 1e9;
  window_start = now;
  u32 total = __atomic_exchange_n(&samples, 0, __ATOMIC_RELAXED);
  fprintf(stderr, "prof: ---- window %d (%.0f s, main thread CPU %u ms, %u lost) ----\n", ++round_no, secs, total,
          __atomic_exchange_n(&lost, 0, __ATOMIC_RELAXED));
  report(self_t, total, "self time");
  report(incl_t, total, "inclusive time");
  memset(self_t, 0, sizeof self_t);
  memset(incl_t, 0, sizeof incl_t);
  pthread_mutex_unlock(&dump_lk);
}
static void *dumper(void *p) {
  unsigned secs = (unsigned)(uptr)p;
  for (;;) { sleep(secs); dump_window(); }
  return NULL;
}

/* Called on the main thread before the game starts. */
void hm_prof_start(void) {
  const char *e = getenv("HM_PROF");
  if (!e || !*e) return;
  unsigned secs = (unsigned)atoi(e);
  if (!secs) secs = 30;
  pthread_attr_t a;
  void *lo; size_t sz;
  if (!pthread_getattr_np(pthread_self(), &a) && !pthread_attr_getstack(&a, &lo, &sz)) { stk_lo = (uptr)lo; stk_hi = (uptr)lo + sz; }
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_prof;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigaction(SIGPROF, &sa, NULL);
  clockid_t clk;
  if (pthread_getcpuclockid(pthread_self(), &clk)) { fprintf(stderr, "prof: no thread CPU clock\n"); return; }
  struct sigevent sev;
  memset(&sev, 0, sizeof sev);
  sev.sigev_notify = SIGEV_THREAD_ID;
  sev.sigev_signo = SIGPROF;
  sev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
  timer_t tm;
  if (timer_create(clk, &sev, &tm)) { perror("prof: timer_create"); return; }
  struct itimerspec its = { { 0, 1000000 }, { 0, 1000000 } };   /* every 1 ms of main-thread CPU */
  timer_settime(tm, 0, &its, NULL);
  clock_gettime(CLOCK_MONOTONIC, &window_start);
  atexit(dump_window);   /* the last, partial window: what happened right before quitting */
  pthread_t t;
  pthread_create(&t, NULL, dumper, (void *)(uptr)secs);
  fprintf(stderr, "prof: sampling the main thread every 1 ms of its CPU time, report every %u s\n", secs);
}
