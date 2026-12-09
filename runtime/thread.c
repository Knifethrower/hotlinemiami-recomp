/* pthread / semaphore thunks. Guest i386 objects keep a handle in their first word;
 * statically zeroed objects get their host object on first use. */
#define _GNU_SOURCE
#include "rt.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>

__thread u32 hm_errno_cell;
__thread u32 hm_cb_esp;
static __thread u32 self_id;

void hm_set_errno(int e) { if (hm_errno_cell) L32(hm_errno_cell) = (u32)e; }

/* ---- handle table -------------------------------------------------------------------- */

#define MAXH 65536
static void *handles[MAXH];
static u32 nhandles = 1;
static pthread_mutex_t hlk = PTHREAD_MUTEX_INITIALIZER;

static u32 new_handle(void *p) {
  pthread_mutex_lock(&hlk);
  if (nhandles >= MAXH) hm_die("out of pthread handles");
  u32 h = nhandles++;
  handles[h] = p;
  pthread_mutex_unlock(&hlk);
  return h | 0x48000000u; /* tag so a guest-zeroed word is never a valid handle */
}
static void *get_handle(u32 h) {
  if ((h & 0xff000000u) != 0x48000000u || (h & 0xffffff) >= nhandles) hm_die("bad pthread handle %#x", h);
  return handles[h & 0xffffff];
}

/* Install a host object into guest word `w` if it is still 0 (racing first users). */
static void *lazy(u32 w, void *(*make)(u32 guest)) {
  u32 h = __atomic_load_n((u32 *)(uptr)w, __ATOMIC_ACQUIRE);
  if (h) return get_handle(h);
  void *p = make(w);
  u32 nh = new_handle(p), zero = 0;
  if (!__atomic_compare_exchange_n((u32 *)(uptr)w, &zero, nh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return get_handle(zero); /* lost the race: the loser's object leaks (rare) */
  return p;
}

/* ---- mutex (i386: 24 bytes, kind at offset 12) ----------------------------------------- */

static void *make_mutex_kind(int recursive) {
  pthread_mutex_t *m = malloc(sizeof *m);
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  if (recursive) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(m, &a);
  pthread_mutexattr_destroy(&a);
  return m;
}
static void *make_mutex(u32 g) { return make_mutex_kind((L32(g + 12) & 3) == PTHREAD_MUTEX_RECURSIVE); }
#define MUTEX(g) ((pthread_mutex_t *)lazy((g), make_mutex))

HM_FN(I_pthread_mutex_init) {
  u32 m = ARG(0), attr = ARG(1);
  int rec = attr && (L32(attr) & 3) == PTHREAD_MUTEX_RECURSIVE;
  memset(G(m), 0, 24);
  L32(m + 12) = rec;
  L32(m) = new_handle(make_mutex_kind(rec));
  RET32(0);
}
HM_FN(I_pthread_mutex_destroy) { RET32(0); }
HM_FN(I_pthread_mutex_lock) { RET32(pthread_mutex_lock(MUTEX(ARG(0)))); }
HM_FN(I_pthread_mutex_trylock) { RET32(pthread_mutex_trylock(MUTEX(ARG(0)))); }
HM_FN(I_pthread_mutex_unlock) { RET32(pthread_mutex_unlock(MUTEX(ARG(0)))); }

/* ---- condition (i386: 48 bytes) ---------------------------------------------------------- */

static void *make_cond(u32 g) { (void)g; pthread_cond_t *c = malloc(sizeof *c); pthread_cond_init(c, NULL); return c; }
#define COND(g) ((pthread_cond_t *)lazy((g), make_cond))
HM_FN(I_pthread_cond_init) { memset(G(ARG(0)), 0, 48); L32(ARG(0)) = new_handle(make_cond(0)); RET32(0); }
HM_FN(I_pthread_cond_destroy) { RET32(0); }
HM_FN(I_pthread_cond_broadcast) { RET32(pthread_cond_broadcast(COND(ARG(0)))); }
HM_FN(I_pthread_cond_wait) { RET32(pthread_cond_wait(COND(ARG(0)), MUTEX(ARG(1)))); }

/* ---- semaphores (i386: 16 bytes) --------------------------------------------------------- */

HM_FN(I_sem_init) {
  sem_t *s = malloc(sizeof *s);
  sem_init(s, 0, ARG(2));
  memset(G(ARG(0)), 0, 16);
  L32(ARG(0)) = new_handle(s);
  RET32(0);
}
HM_FN(I_sem_destroy) { RET32(0); }
HM_FN(I_sem_post) { RET32(sem_post(get_handle(L32(ARG(0))))); }
HM_FN(I_sem_wait) {
  int r;
  while ((r = sem_wait(get_handle(L32(ARG(0))))) && errno == EINTR) {}
  RET32(r);
}
HM_FN(I_sem_getvalue) { int v = 0; int r = sem_getvalue(get_handle(L32(ARG(0))), &v); L32(ARG(1)) = (u32)v; RET32(r); }

/* ---- threads ------------------------------------------------------------------------------ */

#define GUEST_STACK (8u << 20)
typedef struct { pthread_t t; u32 fn, arg, stack, ret, id; } GThread;
static GThread *threads[1024];
static u32 nthreads = 2; /* 1 = main */
static pthread_mutex_t tlk = PTHREAD_MUTEX_INITIALIZER;

static void thread_state(u32 stack_top) {
  hm_errno_cell = hm_malloc(16);
  L32(hm_errno_cell) = 0;
  hm_cb_esp = stack_top;
  hm_fpcw = 0x037f;
}

void hm_thread_main_init(u32 stack_top) { self_id = 1; thread_state(stack_top); }

static void *thread_main(void *p) {
  GThread *g = p;
  u32 top = g->stack + GUEST_STACK - 64;
  self_id = g->id; /* pthread_self() must differ per thread: Phyre compares owners with it */
  thread_state(top);
  g->ret = (u32)hm_gcall(g->fn, top, 1, &g->arg);
  return NULL;
}

HM_FN(I_pthread_create) {
  GThread *g = calloc(1, sizeof *g);
  g->fn = ARG(2); g->arg = ARG(3);
  g->stack = hm_stack_alloc(GUEST_STACK);
  pthread_mutex_lock(&tlk);
  u32 id = nthreads++;
  if (id >= 1024) hm_die("too many guest threads");
  threads[id] = g;
  g->id = id;
  pthread_mutex_unlock(&tlk);
  L32(ARG(0)) = id; /* like glibc: the handle is stored before the new thread can run */
  int r = pthread_create(&g->t, NULL, thread_main, g);
  RET32(r);
}
HM_FN(I_pthread_join) {
  u32 id = ARG(0);
  if (id < 2 || id >= nthreads || !threads[id]) RET32(ESRCH);
  int r = pthread_join(threads[id]->t, NULL);
  if (!r && ARG(1)) L32(ARG(1)) = threads[id]->ret;
  RET32(r);
}
HM_FN(I_pthread_self) {
  if (!self_id) self_id = 0x7fffffff; /* a host thread that never registered */
  RET32(self_id);
}
/* Lifted code is not cancellation-safe; Phyre cancels only at shutdown. */
HM_FN(I_pthread_cancel) { RET32(0); }
HM_FN(I_pthread_attr_init) { memset(G(ARG(0)), 0, 36); RET32(0); }
HM_FN(I_pthread_attr_destroy) { RET32(0); }
HM_FN(I_pthread_attr_getschedparam) { L32(ARG(1)) = 0; RET32(0); }
HM_FN(I_pthread_attr_getschedpolicy) { L32(ARG(1)) = SCHED_OTHER; RET32(0); }
HM_FN(I_pthread_attr_setschedparam) { RET32(0); }
HM_FN(I_sched_get_priority_max) { RET32(sched_get_priority_max(ARGS(0))); }
HM_FN(I_sched_get_priority_min) { RET32(sched_get_priority_min(ARGS(0))); }
