/* Runtime core: load the i386 image into the low 4 GB, dispatch, x87 helpers, start-up. */
#define _GNU_SOURCE
#include "hm.h"
#include "rt.h"
#include <elf.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

__thread double hm_fret;
__thread u32 hm_retimm;
__thread u32 hm_fpcw = 0x037f;
__thread u32 hm_fsw;

extern const HmEnt hm_dispatch[];
extern const unsigned hm_dispatch_n;


/* HMLIFT_TRACE debug builds: entry of a chosen guest function with its first four stack arguments
 * (raw, and as floats for float parameters). */
void hm_trace_fn(u32 addr, u32 esp) {
  u32 a[4];
  for (int i = 0; i < 4; i++) a[i] = L32(esp + 4 + 4 * i);
  float f[4];
  memcpy(f, a, sizeof f);
  fprintf(stderr, "trace: F_%08x(%#x, %#x, %#x, %#x) floats %g %g %g %g\n", addr, a[0], a[1], a[2], a[3], f[0], f[1], f[2], f[3]);
}

_Noreturn void hm_die(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  fputs("hm: ", stderr); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
  va_end(ap);
  abort();
}

/* Indirect calls (virtual methods, function pointers, script callbacks) are hot: the binary search over the
 * whole dispatch table was 28 % of the main thread on the R36S. A direct-mapped cache of (guest address, table
 * index) packed into one 64-bit word sits in front of it; a single aligned 64-bit load/store keeps the pair
 * consistent across threads without a lock. */
#define ICACHE_BITS 13
static u64 icache[1u << ICACHE_BITS];

HmFn hm_icall(u32 t) {
  u32 slot = (t * 2654435761u) >> (32 - ICACHE_BITS);
  u64 e = __atomic_load_n(&icache[slot], __ATOMIC_RELAXED);
  if ((u32)(e >> 32) == t && e) return hm_dispatch[(u32)e].fn;
  unsigned lo = 0, hi = hm_dispatch_n;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (hm_dispatch[mid].addr < t) lo = mid + 1; else hi = mid;
  }
  if (lo < hm_dispatch_n && hm_dispatch[lo].addr == t) {
    __atomic_store_n(&icache[slot], (u64)t << 32 | lo, __ATOMIC_RELAXED);
    return hm_dispatch[lo].fn;
  }
  HmFn f = hm_fake_fn(t); /* host thunk handed out by glXGetProcAddress etc. */
  if (f) return f;
  hm_die("indirect call to unknown address %#x", t);
}

void hm_cpuid(u32 *a, u32 *b, u32 *c, u32 *d) {
  /* Plain i686 with SSE2: leaf 0 = max leaf 1, "GenuineIntel"; leaf 1 = family 6, CMOV/FPU/SSE/SSE2. */
  if (*a == 0) { *a = 1; *b = 0x756e6547; *d = 0x49656e69; *c = 0x6c65746e; }
  else { *a = 0x000006f0; *b = 0; *c = 0; *d = (1u << 0) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26); }
}

_Noreturn void hm_unimpl(void) { hm_die("unimplemented instruction"); }
_Noreturn void hm_unimpl_at(u32 a) { hm_die("unimplemented instruction at %#x", a); }
_Noreturn void hm_bad_jump(u32 at, u32 t) { hm_die("bad indirect jump at %#x to %#x", at, t); }
_Noreturn void hm_fell_off(u32 f) { hm_die("fell off the end of function %#x", f); }
_Noreturn void hm_bad_write(void) { hm_die("bad operand write"); }
_Noreturn void hm_unknown_call(u32 t) { hm_die("call to non-function address %#x", t); }

/* x87 rounding per control word RC bits (10-11). */
static double fround(double v) {
  switch ((hm_fpcw >> 10) & 3) {
  case 0: return nearbyint(v);   /* host default mode is round-to-nearest-even */
  case 1: return floor(v);
  case 2: return ceil(v);
  default: return trunc(v);
  }
}
double hm_frndint(double v) { return fround(v); }
/* Lazy-flag condition for IR-lifted code (hm.h's hm_cond is static inline). */
int hm_cond_rt(u32 fk, u32 cc, u32 fa, u32 fb, u32 fr, u32 fc, double fda, double fdb) { return hm_cond(fk, cc, fa, fb, fr, fc, fda, fdb); }
s32 hm_fist16(double v) {
  double r = fround(v);
  return (r >= -32768.0 && r <= 32767.0) ? (s32)r : (s32)(s16)0x8000;
}
s32 hm_fist32(double v) {
  double r = fround(v);
  return (r >= -2147483648.0 && r <= 2147483647.0) ? (s32)r : (s32)0x80000000u;
}
s64 hm_fist64(double v) {
  double r = fround(v);
  return (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (s64)r : (s64)0x8000000000000000ull;
}
s32 hm_cvtt32(double v) {
  return (v > -2147483649.0 && v < 2147483648.0) ? (s32)v : (s32)0x80000000u;
}

/* ---- image loading ---------------------------------------------------------------------- */

static void map_fixed(u32 addr, u32 size, int prot) {
  u32 a = addr & ~0xfffu, e = (addr + size + 0xfff) & ~0xfffu;
  void *p = mmap((void *)(uptr)a, e - a, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (p != (void *)(uptr)a) hm_die("cannot map %#x..%#x (got %p)", a, e, p);
}

void hm_load_image(const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) hm_die("cannot open %s", path);
  struct stat st; fstat(fd, &st);
  u8 *f = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  Elf32_Ehdr *eh = (Elf32_Ehdr *)f;
  if (memcmp(eh->e_ident, ELFMAG, 4) || eh->e_machine != EM_386) hm_die("%s is not the i386 game binary", path);
  Elf32_Phdr *ph = (Elf32_Phdr *)(f + eh->e_phoff);
  for (int i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) continue;
    /* Code pages are only read (constants, jump tables); keep everything RW for simplicity. */
    map_fixed(ph[i].p_vaddr, ph[i].p_memsz, PROT_READ | PROT_WRITE);
    memcpy((void *)(uptr)ph[i].p_vaddr, f + ph[i].p_offset, ph[i].p_filesz);
  }
  /* .ctors for start-up */
  Elf32_Shdr *sh = (Elf32_Shdr *)(f + eh->e_shoff);
  const char *names = (const char *)(f + sh[eh->e_shstrndx].sh_offset);
  for (int i = 0; i < eh->e_shnum; i++)
    if (!strcmp(names + sh[i].sh_name, ".ctors")) { hm_ctors_addr = sh[i].sh_addr; hm_ctors_size = sh[i].sh_size; }
  /* Named addresses (main from .symtab, the copy-relocated objects from .dynsym) */
  static const struct { const char *name; u32 *at; } want[] = {
    { "main", &hm_sym.main },
    { "_ZNSs4_Rep20_S_empty_rep_storageE", &hm_sym.empty_rep },
    { "_ZNSbIwSt11char_traitsIwESaIwEE4_Rep20_S_empty_rep_storageE", &hm_sym.wempty_rep },
    { "stdout", &hm_sym.stdout_ }, { "stdin", &hm_sym.stdin_ }, { "stderr", &hm_sym.stderr_ },
    { "_ZTVSt19basic_ostringstreamIwSt11char_traitsIwESaIwEE", &hm_sym.vt_oss },
    { "_ZTTSt19basic_ostringstreamIwSt11char_traitsIwESaIwEE", &hm_sym.vtt_oss },
    { "_ZTVSt15basic_streambufIwSt11char_traitsIwEE", &hm_sym.vt_sbuf },
    { "_ZTVSt9basic_iosIwSt11char_traitsIwEE", &hm_sym.vt_ios },
  };
  for (int i = 0; i < eh->e_shnum; i++) {
    if (sh[i].sh_type != SHT_SYMTAB && sh[i].sh_type != SHT_DYNSYM) continue;
    const Elf32_Sym *sym = (const Elf32_Sym *)(f + sh[i].sh_offset);
    const char *str = (const char *)(f + sh[sh[i].sh_link].sh_offset);
    for (u32 j = 0; j < sh[i].sh_size / sizeof *sym; j++) {
      if (!sym[j].st_value) continue;
      for (u32 w = 0; w < sizeof want / sizeof *want; w++)
        if (!*want[w].at && !strcmp(str + sym[j].st_name, want[w].name)) *want[w].at = sym[j].st_value;
    }
  }
  for (u32 w = 0; w < sizeof want / sizeof *want; w++)
    if (!*want[w].at) hm_die("%s: symbol %s not found (not a supported Hotline build)", path, want[w].name);
  munmap(f, st.st_size);
}

u32 hm_ctors_addr, hm_ctors_size;
HmSyms hm_sym;

/* Call guest code from the host: build a frame below `esp` with `n` u32 args. */
u64 hm_gcall(u32 fn, u32 esp, int n, const u32 *args) {
  u32 base = (esp - 4 * (u32)n - 128) & ~15u;
  for (int i = 0; i < n; i++) L32(base + 4 * i) = args[i];
  hm_retimm = 0;
  return hm_icall(fn)(base - 4, 0, 0, 0);
}

/* .ctors runs back to front (like __do_global_ctors_aux); entries -1 and 0 are the markers. */
void hm_run_ctors(u32 ctors, u32 size, u32 esp) {
  for (u32 p = ctors + size - 4; p > ctors; p -= 4) {
    u32 fn = L32(p);
    if (fn == 0 || fn == 0xffffffffu) continue;
    hm_icall(fn)(esp, 0, 0, 0);
  }
}
