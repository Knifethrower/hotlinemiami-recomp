/* Runtime-internal declarations (not seen by lifted code). */
#ifndef HM_RT_H
#define HM_RT_H
#include <stdarg.h>
#include "hm.h"

/* Guest stack arguments: esp points at the return-address slot, so arg n is at esp + 4 + 4n. */
#define ARG(n)  L32(esp + 4 + 4 * (n))
#define ARGS(n) ((s32)ARG(n))
#define ARGP(n) ((void *)(uptr)ARG(n))
#define ARGD(n) LF64(esp + 4 + 4 * (n))   /* double occupying args n, n+1 */
#define ARGF(n) LF32(esp + 4 + 4 * (n))
#define ARGQ(n) L64(esp + 4 + 4 * (n))    /* 64-bit integer occupying args n, n+1 */
#define G(p)    ((void *)(uptr)(u32)(p))  /* guest address -> host pointer */
#define GA(p)   ((u32)(uptr)(p))          /* host pointer in the low 4 GB -> guest address */
#define RET32(v)  return (u64)(u32)(v)
#define RET64(v)  return (u64)(v)
#define RETF(v)   do { hm_fret = (double)(v); return 0; } while (0)
/* Struct return through a hidden pointer (i386 SysV): callee pops it with `ret 4`. */
#define RETSRET(p) do { hm_retimm = 4; RET32(p); } while (0)

_Noreturn void hm_die(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* core.c */
extern u32 hm_ctors_addr, hm_ctors_size;
void hm_load_image(const char *path);
void hm_run_ctors(u32 ctors, u32 size, u32 esp);
u64 hm_gcall(u32 fn, u32 esp, int n, const u32 *args);

/* gl.c: fake guest addresses for host thunks */
u32 hm_fake_addr(HmFn fn);
HmFn hm_fake_fn(u32 addr);

/* mem.c */
void hm_heap_init(void);
u32 hm_malloc(u32 size);
void hm_free(u32 p);
u32 hm_realloc(u32 p, u32 size);
u32 hm_strdup(const char *s);
u32 hm_stack_alloc(u32 size);
void hm_heap_stats(u64 *use, u64 *peak, u32 *top);

/* thread.c: per-thread guest state */
extern __thread u32 hm_errno_cell;   /* guest int for __errno_location */
extern __thread u32 hm_cb_esp;       /* guest stack top usable for host->guest callbacks */
void hm_thread_main_init(u32 stack_top);
void hm_set_errno(int e);

/* libc.c */
void hm_libc_init(void);
void hm_run_atexit(u32 esp);

/* fmt.c: printf family with i386 varargs read from guest memory at `ap` */
int hm_vformat(char *out, u32 n, const char *fmt, u32 ap);
char *hm_vformat_alloc(const char *fmt, u32 ap, int *len);

/* Game addresses the runtime needs, looked up by name in the binary's symbol tables at load (hm_load_image),
 * so the GOG and Steam Linux builds both work. */
typedef struct {
  u32 main;
  u32 empty_rep, wempty_rep;            /* std::string / std::wstring ::_Rep::_S_empty_rep_storage */
  u32 stdout_, stdin_, stderr_;         /* copy-relocated glibc FILE pointers */
  u32 vt_oss, vtt_oss, vt_sbuf, vt_ios; /* copy-relocated wostringstream vtables (cxx.c) */
} HmSyms;
extern HmSyms hm_sym;
#define HM_MAIN       hm_sym.main
#define HM_EMPTY_REP  hm_sym.empty_rep
#define HM_WEMPTY_REP hm_sym.wempty_rep
#define HM_STDOUT     hm_sym.stdout_
#define HM_STDIN      hm_sym.stdin_
#define HM_STDERR     hm_sym.stderr_

#endif
