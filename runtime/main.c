/* Host entry point: set up the guest and run the game's main(). */
#define _GNU_SOURCE
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <ucontext.h>

void hm_cxx_init(void);

#define MAIN_STACK (8u << 20)

int main(int argc, char **argv);
/* Load base of this binary: pc - base is what addr2line expects for a PIE. */
static unsigned long long load_base(void) {
  Dl_info i;
  return dladdr((void *)main, &i) ? (unsigned long long)(uptr)i.dli_fbase : 0;
}

/* Crash report: fault address, host pc + registers, and a host backtrace (lifted frames show as F_<guest addr>).
 * si_code <= 0 means the signal was sent (raise/kill), e.g. re-raised by another library's handler: then
 * si_addr holds the sender's pid/uid, not an address. */
static void on_crash(int sig, siginfo_t *si, void *uc) {
  char b[1024];
  int n = si->si_code <= 0
    ? snprintf(b, sizeof b, "\nhm: signal %d sent by pid %d (si_code %d): not the original fault\n", sig, (int)si->si_pid, si->si_code)
    : snprintf(b, sizeof b, "\nhm: signal %d at address %p (si_code %d)\n", sig, si->si_addr, si->si_code);
  write(2, b, (size_t)n);
#if defined(__x86_64__)
  greg_t *r = ((ucontext_t *)uc)->uc_mcontext.gregs;
  n = snprintf(b, sizeof b, "hm: pc %#llx (offset %#llx)  rax %#llx rbx %#llx rcx %#llx rdx %#llx rsi %#llx rdi %#llx\n",
               (unsigned long long)r[REG_RIP], (unsigned long long)r[REG_RIP] - load_base(),
               (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RBX], (unsigned long long)r[REG_RCX],
               (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RDI]);
#elif defined(__aarch64__)
  mcontext_t *m = &((ucontext_t *)uc)->uc_mcontext;
  n = snprintf(b, sizeof b, "hm: pc %#llx (offset %#llx) sp %#llx\n", (unsigned long long)m->pc,
               (unsigned long long)m->pc - load_base(), (unsigned long long)m->sp);
  write(2, b, (size_t)n);
  for (int i = 0; i < 31; i += 4) {   /* lifted code keeps guest registers in host x registers */
    n = 0;
    for (int j = i; j < i + 4 && j < 31; j++) n += snprintf(b + n, sizeof b - (size_t)n, " x%-2d %#18llx", j, (unsigned long long)m->regs[j]);
    b[n++] = '\n';
    write(2, b, (size_t)n);
  }
  n = 0;
#endif
  if (n) write(2, b, (size_t)n);
  void *fr[48];
  int k = backtrace(fr, 48);
  backtrace_symbols_fd(fr, k, 2);
  _exit(128 + sig);
}

/* Also called after SDL subsystems start: some SDL builds install their own SIGSEGV handler, which re-raises and
 * hides the original fault from on_crash. */
void hm_crash_handlers_install(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_crash;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGBUS, &sa, NULL);
  sigaction(SIGFPE, &sa, NULL);
  sigaction(SIGILL, &sa, NULL);
}

int main(int argc, char **argv) {
  hm_crash_handlers_install();
  setvbuf(stdout, NULL, _IOLBF, 0); /* keep the game's log when a crash ends the process */
  const char *game = getenv("HM_GAME");
  if (!game) game = "Hotline";
  hm_heap_init();
  hm_load_image(game);
  hm_libc_init();
  hm_cxx_init();
  extern void hm_prof_start(void);
  hm_prof_start();   /* HM_PROF=<seconds>: main-thread sampling profiler */

  u32 stack = hm_stack_alloc(MAIN_STACK);
  u32 top = (stack + MAIN_STACK - 256) & ~15u;
  hm_thread_main_init(top);

  hm_run_ctors(hm_ctors_addr, hm_ctors_size, top);

  /* argv in guest memory; the game sees argv[0] = "Hotline" plus our extra arguments */
  u32 gargv = hm_malloc(4 * (u32)(argc + 1));
  L32(gargv) = hm_strdup("Hotline");
  for (int i = 1; i < argc; i++) L32(gargv + 4 * i) = hm_strdup(argv[i]);
  L32(gargv + 4 * argc) = 0;
  u32 args[3] = { (u32)argc, gargv, 0 };
  u64 r = hm_gcall(HM_MAIN, top, 3, args);

  hm_run_atexit(top);
  fflush(NULL);
  return (int)(s32)(u32)r;
}
