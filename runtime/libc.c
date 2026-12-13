/* libc / libm / libgcc / C++ ABI thunks. Guest pointers are host pointers (low 4 GB);
 * anything the host returns from its own memory (env strings, static tables) is copied
 * into guest memory first. */
#define _GNU_SOURCE
#include "rt.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define P(n) ((char *)ARGP(n))

/* ---- memory and strings ------------------------------------------------------------------ */

HM_FN(I_malloc) { RET32(hm_malloc(ARG(0))); }
HM_FN(I_free) { hm_free(ARG(0)); RET32(0); }
HM_FN(I_realloc) { RET32(hm_realloc(ARG(0), ARG(1))); }
HM_FN(I_memcpy) { memcpy(P(0), P(1), ARG(2)); RET32(ARG(0)); }
HM_FN(I_memmove) { memmove(P(0), P(1), ARG(2)); RET32(ARG(0)); }
HM_FN(I_memset) { memset(P(0), ARGS(1), ARG(2)); RET32(ARG(0)); }
HM_FN(I_memcmp) { RET32(memcmp(P(0), P(1), ARG(2))); }
HM_FN(I_memchr) { RET32(GA(memchr(P(0), ARGS(1), ARG(2)))); }
HM_FN(I_strlen) { RET32(strlen(P(0))); }
HM_FN(I_strcmp) { RET32(strcmp(P(0), P(1))); }
HM_FN(I_strncmp) { RET32(strncmp(P(0), P(1), ARG(2))); }
HM_FN(I_strcasecmp) { RET32(strcasecmp(P(0), P(1))); }
HM_FN(I_strncasecmp) { RET32(strncasecmp(P(0), P(1), ARG(2))); }
HM_FN(I_strcoll) { RET32(strcoll(P(0), P(1))); }
HM_FN(I_strcpy) { strcpy(P(0), P(1)); RET32(ARG(0)); }
HM_FN(I_strncpy) { strncpy(P(0), P(1), ARG(2)); RET32(ARG(0)); }
HM_FN(I_strchr) { RET32(GA(strchr(P(0), ARGS(1)))); }
HM_FN(I_strrchr) { RET32(GA(strrchr(P(0), ARGS(1)))); }
HM_FN(I_strstr) { RET32(GA(strstr(P(0), P(1)))); }
HM_FN(I_strpbrk) { RET32(GA(strpbrk(P(0), P(1)))); }
HM_FN(I_strspn) { RET32(strspn(P(0), P(1))); }
HM_FN(I_wcslen) { RET32(wcslen((wchar_t *)ARGP(0))); }
HM_FN(I_wmemcmp) { RET32(wmemcmp((wchar_t *)ARGP(0), (wchar_t *)ARGP(1), ARG(2))); }
HM_FN(I_wcstombs) { RET32(wcstombs(P(0), (wchar_t *)ARGP(1), ARG(2))); }

static u32 str_end(char *e) { return GA(e); }
HM_FN(I_strtod) {
  char *e; double v = strtod(P(0), &e);
  if (ARG(1)) L32(ARG(1)) = str_end(e);
  RETF(v);
}
HM_FN(I_strtol) {
  char *e; errno = 0; long long v = strtoll(P(0), &e, ARGS(2));
  if (v > INT_MAX) { v = INT_MAX; errno = ERANGE; } else if (v < INT_MIN) { v = INT_MIN; errno = ERANGE; }
  if (ARG(1)) L32(ARG(1)) = str_end(e);
  if (errno) hm_set_errno(errno);
  RET32((s32)v);
}
HM_FN(I_strtoul) {
  char *e; errno = 0; unsigned long long v = strtoull(P(0), &e, ARGS(2));
  if (v > UINT_MAX && v < 0xffffffff00000000ull) { v = UINT_MAX; errno = ERANGE; }
  if (ARG(1)) L32(ARG(1)) = str_end(e);
  if (errno) hm_set_errno(errno);
  RET32((u32)v);
}

static u32 errstr[256];
HM_FN(I_strerror) {
  u32 e = ARG(0) & 255;
  if (!errstr[e]) errstr[e] = hm_strdup(strerror((int)e));
  RET32(errstr[e]);
}

/* ---- ctype -------------------------------------------------------------------------------- */

static u32 ctype_cell; /* guest: u32 pointer to table[128] of a 384-entry u16 table */
HM_FN(I___ctype_b_loc) { RET32(ctype_cell); }
HM_FN(I_isalnum) { RET32(isalnum(ARGS(0))); }
HM_FN(I_isalpha) { RET32(isalpha(ARGS(0))); }
HM_FN(I_isspace) { RET32(isspace(ARGS(0))); }
HM_FN(I_tolower) { RET32(tolower(ARGS(0))); }
HM_FN(I_toupper) { RET32(toupper(ARGS(0))); }

static u32 lconv_g;
HM_FN(I_localeconv) { RET32(lconv_g); }

/* ---- environment, users, time --------------------------------------------------------------- */

static pthread_mutex_t envlk = PTHREAD_MUTEX_INITIALIZER;
HM_FN(I_getenv) {
  const char *v = getenv(P(0));
  if (!v) RET32(0);
  if (GA(v) == (uptr)v && (uptr)v < 0x100000000ull) RET32(GA(v)); /* already guest (putenv) */
  pthread_mutex_lock(&envlk);
  u32 g = hm_strdup(v); /* small leak per call; getenv is rare */
  pthread_mutex_unlock(&envlk);
  RET32(g);
}
HM_FN(I_putenv) { RET32(putenv(P(0))); }
HM_FN(I_getuid) { RET32(getuid()); }

static u32 pw_g;
HM_FN(I_getpwuid) {
  struct passwd *pw = getpwuid(ARG(0));
  if (!pw) RET32(0);
  if (!pw_g) pw_g = hm_malloc(28);
  L32(pw_g + 0) = hm_strdup(pw->pw_name);
  L32(pw_g + 4) = hm_strdup(pw->pw_passwd ? pw->pw_passwd : "");
  L32(pw_g + 8) = pw->pw_uid;
  L32(pw_g + 12) = pw->pw_gid;
  L32(pw_g + 16) = hm_strdup(pw->pw_gecos ? pw->pw_gecos : "");
  /* The game builds its save path from pw_dir; honour $HOME so the launcher decides where saves go. */
  const char *home = getenv("HOME");
  L32(pw_g + 20) = hm_strdup(home && *home ? home : pw->pw_dir);
  L32(pw_g + 24) = hm_strdup(pw->pw_shell ? pw->pw_shell : "");
  RET32(pw_g);
}

HM_FN(I_gettimeofday) {
  struct timeval tv; gettimeofday(&tv, NULL);
  L32(ARG(0)) = (u32)tv.tv_sec; L32(ARG(0) + 4) = (u32)tv.tv_usec;
  RET32(0);
}
HM_FN(I_time) { u32 t = (u32)time(NULL); if (ARG(0)) L32(ARG(0)) = t; RET32(t); }
HM_FN(I_nanosleep) {
  struct timespec rq = { (s32)L32(ARG(0)), (s32)L32(ARG(0) + 4) }, rm;
  int r = nanosleep(&rq, &rm);
  if (r && ARG(1)) { L32(ARG(1)) = (u32)rm.tv_sec; L32(ARG(1) + 4) = (u32)rm.tv_nsec; }
  if (r) hm_set_errno(errno);
  RET32(r);
}

HM_FN(I_rand) { RET32(rand()); }
HM_FN(I_srand) { srand(ARG(0)); RET32(0); }

/* ---- stdio on handles ------------------------------------------------------------------------ */

#define MAXF 256
static FILE *files[MAXF];
static pthread_mutex_t flk = PTHREAD_MUTEX_INITIALIZER;
FILE *hm_file(u32 h) {
  if (h == 0 || h >= MAXF || !files[h]) hm_die("bad FILE handle %#x", h);
  return files[h];
}
static u32 new_file(FILE *f) {
  if (!f) return 0;
  pthread_mutex_lock(&flk);
  for (u32 i = 4; i < MAXF; i++) if (!files[i]) { files[i] = f; pthread_mutex_unlock(&flk); return i; }
  pthread_mutex_unlock(&flk);
  hm_die("out of FILE handles");
}
#define F(n) hm_file(ARG(n))

static int trace_io = -1;
#define TIO(...) do { if (trace_io < 0) trace_io = getenv("HM_TRACE_IO") != NULL; if (trace_io) fprintf(stderr, __VA_ARGS__); } while (0)
/* HM_WAD_OVERLAY=<wad>: the game's HotlineMiami_GL.wad with every entry the overlay wad also holds read from the
 * overlay (Korean: the fan patch's fonts + text tables, tools/ko_overlay.py). The game gets a virtual file: the base
 * wad with a rewritten table (same names, so the same length) and the overlay's data appended past the base end.
 * Wad: u32 table end (= where entry data starts), u32 count, {u32 len, name, u32 size, u32 offset from table end}. */
static int vw_b = -1, vw_o = -1;
static char vw_path[4096];   /* the base wad as the game first named it */
static u8 *vw_tab;          /* base bytes [0, vw_hs) with the rewritten table */
static u32 vw_hs, vw_ohs;
static s64 vw_bsize, vw_end;
static pthread_once_t vw_once = PTHREAD_ONCE_INIT;
static int vw_rd(int fd, void *b, u32 n, s64 at) { return pread(fd, b, n, at) == (ssize_t)n; }
static void vw_init(void) {
  const char *ov = getenv("HM_WAD_OVERLAY");
  struct stat sb, so;
  u32 oh[2], bh[2];
  vw_b = open(vw_path, O_RDONLY); vw_o = open(ov, O_RDONLY);
  if (vw_b < 0 || vw_o < 0 || fstat(vw_b, &sb) || fstat(vw_o, &so) || !vw_rd(vw_b, bh, 8, 0) || !vw_rd(vw_o, oh, 8, 0))
    hm_die("HM_WAD_OVERLAY: cannot read HotlineMiami_GL.wad or the overlay");
  vw_hs = bh[0]; vw_ohs = oh[0]; vw_bsize = sb.st_size; vw_end = sb.st_size + (so.st_size - oh[0]);
  vw_tab = malloc(vw_hs); u8 *ot = malloc(vw_ohs);
  if (!vw_rd(vw_b, vw_tab, vw_hs, 0) || !vw_rd(vw_o, ot, vw_ohs, 0)) hm_die("HM_WAD_OVERLAY: short table read");
  u32 hit = 0;
  for (u32 i = 0, p = 8; i < bh[1]; i++) {
    u32 nl; memcpy(&nl, vw_tab + p, 4);
    const u8 *nm = vw_tab + p + 4; u8 *ent = vw_tab + p + 4 + nl; /* size, offset */
    for (u32 j = 0, q = 8; j < oh[1]; j++) {
      u32 ol; memcpy(&ol, ot + q, 4);
      if (ol == nl && !memcmp(ot + q + 4, nm, nl)) {
        u32 osz, ooff; memcpy(&osz, ot + q + 4 + ol, 4); memcpy(&ooff, ot + q + 8 + ol, 4);
        u32 voff = (u32)(vw_bsize + ooff - vw_hs);  /* data at vw_bsize + ooff in the virtual file */
        memcpy(ent, &osz, 4); memcpy(ent + 4, &voff, 4); hit++;
        break;
      }
      q += 12 + ol;
    }
    p += 12 + nl;
  }
  free(ot);
  fprintf(stderr, "wad: %s replaces %u of %u entries\n", ov, hit, bh[1]);
}
static ssize_t vw_read(void *c, char *buf, size_t n) {
  s64 *pos = c; size_t done = 0;
  while (done < n && *pos < vw_end) {
    s64 p = *pos; size_t k = n - done; ssize_t r;
    if (p < vw_hs) { if (k > vw_hs - p) k = vw_hs - p; memcpy(buf + done, vw_tab + p, k); r = k; }
    else if (p < vw_bsize) { if ((s64)k > vw_bsize - p) k = vw_bsize - p; r = pread(vw_b, buf + done, k, p); }
    else { if ((s64)k > vw_end - p) k = vw_end - p; r = pread(vw_o, buf + done, k, vw_ohs + (p - vw_bsize)); }
    if (r <= 0) break;
    done += r; *pos += r;
  }
  return done;
}
static int vw_seek(void *c, off64_t *off, int whence) {
  s64 *pos = c, np = whence == SEEK_SET ? *off : whence == SEEK_CUR ? *pos + *off : vw_end + *off;
  if (np < 0) return -1;
  *pos = *off = np; return 0;
}
static int vw_close(void *c) { free(c); return 0; }
static FILE *vw_open(const char *path, const char *mode) {
  size_t l = strlen(path);
  if (mode[0] != 'r' || strchr(mode, '+') || l < 19 || strcmp(path + l - 19, "HotlineMiami_GL.wad") || !getenv("HM_WAD_OVERLAY"))
    return NULL;
  if (!vw_path[0]) snprintf(vw_path, sizeof vw_path, "%s", path);
  pthread_once(&vw_once, vw_init);
  s64 *pos = calloc(1, sizeof *pos);
  return fopencookie(pos, "rb", (cookie_io_functions_t){ vw_read, NULL, vw_seek, vw_close });
}

HM_FN(I_fopen) {
  FILE *f = vw_open(P(0), P(1));
  if (!f) f = fopen(P(0), P(1));
  if (!f) hm_set_errno(errno);
  u32 h = new_file(f);
  TIO("io: fopen(%s, %s) = %u\n", P(0), P(1), h);
  RET32(h);
}
HM_FN(I_freopen) {
  u32 h = ARG(2);
  FILE *f = freopen(P(0), P(1), hm_file(h));
  if (!f) { files[h] = NULL; RET32(0); }
  files[h] = f; RET32(h);
}
HM_FN(I_fclose) { u32 h = ARG(0); TIO("io: fclose(%u)\n", h); int r = fclose(hm_file(h)); if (h > 3) files[h] = NULL; RET32(r); }
HM_FN(I_fread) {
  size_t r = fread(P(0), ARG(1), ARG(2), F(3));
  TIO("io: fread(%#x, %u, %u, %u) = %zu at %ld\n", ARG(0), ARG(1), ARG(2), ARG(3), r, ftell(F(3)));
  RET32(r);
}
HM_FN(I_fwrite) { RET32(fwrite(P(0), ARG(1), ARG(2), F(3))); }
HM_FN(I_fseek) {
  int r = fseek(F(0), ARGS(1), ARGS(2));
  TIO("io: fseek(%u, %d, %d) = %d -> %ld\n", ARG(0), ARGS(1), ARGS(2), r, ftell(F(0)));
  RET32(r);
}
HM_FN(I_ftell) { long p = ftell(F(0)); RET32(p > INT_MAX ? -1 : p); }
HM_FN(I_feof) { RET32(feof(F(0))); }
HM_FN(I_ferror) { RET32(ferror(F(0))); }
HM_FN(I_fflush) { RET32(ARG(0) ? fflush(F(0)) : fflush(NULL)); }
HM_FN(I_fputs) { RET32(fputs(P(0), F(1))); }
HM_FN(I_fputc) { RET32(fputc(ARGS(0), F(1))); }
HM_FN(I__IO_getc) { RET32(getc(F(0))); }
HM_FN(I_puts) { RET32(puts(P(0))); }
HM_FN(I_putchar) { RET32(putchar(ARGS(0))); }

/* ---- file descriptors ------------------------------------------------------------------------- */

static int oflags(u32 f) {
  int r = (int)(f & 3) | (int)(f & (0100 | 0200 | 01000 | 02000 | 04000)); /* CREAT EXCL TRUNC APPEND NONBLOCK */
  if (f & 0200000) r |= O_DIRECTORY;
  if (f & 0400000) r |= O_NOFOLLOW;
  if (f & 02000000) r |= O_CLOEXEC;
  return r;
}
/* HM_TRACE_INPUT=1: log opens of /dev/input/... and /proc/bus/input/devices, joystick ioctls (with the
 * button/axis maps) and the first js events read, to see what the game's joystick code gets. */
static int trace_in = -1;
static u8 in_fd[1024]; /* 1 = js device, 2 = other input file */
static int in_events;
#define TIN (trace_in < 0 ? (trace_in = getenv("HM_TRACE_INPUT") != NULL) : trace_in)
int hm_vpad_open(const char *path, int *ret);
void hm_vpad_close(int fd);
int hm_vpad_read(int fd, void *buf, u32 n, s64 *ret);
int hm_vpad_write(int fd, const void *buf, u32 n, s64 *ret);
int hm_vpad_ioctl(int fd, u32 req, void *arg, int *ret);
HM_FN(I_open) {
  int r;
  if (!hm_vpad_open(P(0), &r)) r = open(P(0), oflags(ARG(1)), ARG(2)); /* virtual pad first (vpad.c) */
  if (r < 0) hm_set_errno(errno);
  if (TIN && (!strncmp(P(0), "/dev/input", 10) || !strncmp(P(0), "/proc/bus/input", 15))) {
    fprintf(stderr, "input: open(%s, %#x) = %d%s%s\n", P(0), ARG(1), r, r < 0 ? " " : "", r < 0 ? strerror(errno) : "");
    if (r >= 0 && r < 1024) in_fd[r] = strncmp(P(0), "/dev/input/js", 13) ? 2 : 1;
  }
  RET32(r);
}
HM_FN(I_close) { if (ARGS(0) >= 0 && ARGS(0) < 1024) in_fd[ARGS(0)] = 0; hm_vpad_close(ARGS(0)); RET32(close(ARGS(0))); }
HM_FN(I_read) {
  s64 r;
  if (!hm_vpad_read(ARGS(0), P(1), ARG(2), &r)) r = read(ARGS(0), P(1), ARG(2));
  if (r < 0) hm_set_errno(errno);
  if (TIN && ARGS(0) >= 0 && ARGS(0) < 1024 && in_fd[ARGS(0)] == 1 && r >= 8 && in_events < 200) {
    const u8 *e = ARGP(1);
    for (s64 k = 0; k + 8 <= r && in_events < 200; k += 8, in_events++)
      fprintf(stderr, "input: js event type %#x number %u value %d\n", e[k + 6], e[k + 7], (int)(s16)(e[k + 4] | e[k + 5] << 8));
  }
  RET32(r);
}
HM_FN(I_write) {
  s64 r;
  if (!hm_vpad_write(ARGS(0), P(1), ARG(2), &r)) r = write(ARGS(0), P(1), ARG(2));
  if (r < 0) hm_set_errno(errno);
  RET32(r);
}
HM_FN(I_pread) { s64 r = pread(ARGS(0), P(1), ARG(2), ARGS(3)); if (r < 0) hm_set_errno(errno); RET32(r); }
HM_FN(I_lseek) { off_t r = lseek(ARGS(0), ARGS(1), ARGS(2)); RET32(r > INT_MAX ? -1 : r); }
HM_FN(I_fcntl) {
  int cmd = ARGS(1);
  if (cmd == F_SETFL) RET32(fcntl(ARGS(0), cmd, oflags(ARG(2))));
  RET32(fcntl(ARGS(0), cmd, ARG(2)));
}
/* Linux joystick ioctls: the request encodes the size; argument types match on i386. */
HM_FN(I_ioctl) {
  int r;
  if (!hm_vpad_ioctl(ARGS(0), ARG(1), ARGP(2), &r)) r = ioctl(ARGS(0), (unsigned long)ARG(1), ARGP(2));
  if (r < 0) hm_set_errno(errno);
  if (TIN && ARGS(0) >= 0 && ARGS(0) < 1024 && in_fd[ARGS(0)]) {
    u32 req = ARG(1);
    fprintf(stderr, "input: ioctl(%d, %#x) = %d\n", ARGS(0), req, r);
    if (r >= 0 && req == 0x80406a32) { /* JSIOCGAXMAP: u8 abs codes */
      const u8 *m = ARGP(2); fprintf(stderr, "input:   axis map:");
      for (int i = 0; i < 16; i++) fprintf(stderr, " %u:%#x", i, m[i]);
      fputc('\n', stderr);
    }
    if (r >= 0 && req == 0x84006a34) { /* JSIOCGBTNMAP: u16 key codes */
      const u16 *m = ARGP(2); fprintf(stderr, "input:   button map:");
      for (int i = 0; i < 20; i++) fprintf(stderr, " %u:%#x", i, m[i]);
      fputc('\n', stderr);
    }
  }
  RET32(r);
}
HM_FN(I_mkdir) { int r = mkdir(P(0), ARG(1)); if (r) hm_set_errno(errno); RET32(r); }
HM_FN(I_chdir) { RET32(chdir(P(0))); }
HM_FN(I_remove) { RET32(remove(P(0))); }
HM_FN(I_getcwd) { RET32(getcwd(P(0), ARG(1)) ? ARG(0) : 0); }

/* __xstat(ver, path, struct stat *) with the i386 (non-LFS) layout, 88 bytes. */
HM_FN(I___xstat) {
  struct stat st;
  int r = stat(P(1), &st);
  if (r) { hm_set_errno(errno); RET32(-1); }
  u32 b = ARG(2);
  memset(G(b), 0, 88);
  L64(b + 0) = st.st_dev;
  L32(b + 12) = (u32)st.st_ino;
  L32(b + 16) = st.st_mode;
  L32(b + 20) = (u32)st.st_nlink;
  L32(b + 24) = st.st_uid;
  L32(b + 28) = st.st_gid;
  L64(b + 32) = st.st_rdev;
  L32(b + 44) = st.st_size > INT_MAX ? INT_MAX : (u32)st.st_size;
  L32(b + 48) = (u32)st.st_blksize;
  L32(b + 52) = (u32)st.st_blocks;
  L32(b + 56) = (u32)st.st_atim.tv_sec; L32(b + 60) = (u32)st.st_atim.tv_nsec;
  L32(b + 64) = (u32)st.st_mtim.tv_sec; L32(b + 68) = (u32)st.st_mtim.tv_nsec;
  L32(b + 72) = (u32)st.st_ctim.tv_sec; L32(b + 76) = (u32)st.st_ctim.tv_nsec;
  RET32(0);
}

/* ---- process ------------------------------------------------------------------------------- */

HM_FN(I_abort) { hm_die("guest called abort()"); }
HM_FN(I_exit) { (void)eax; (void)ecx; (void)edx; hm_run_atexit(esp); fflush(NULL); exit((int)ARG(0)); }
HM_FN(I_raise) { hm_die("guest raised signal %d", ARGS(0)); }
HM_FN(I___assert_fail) { hm_die("assertion failed: %s (%s:%u, %s)", P(0), P(1), ARG(2), P(3)); }
HM_FN(I___libc_start_main) { hm_die("__libc_start_main called"); }
HM_FN(I___errno_location) { RET32(hm_errno_cell); }

/* qsort with a guest comparator */
static __thread u32 qs_fn, qs_esp;
static int qs_cmp(const void *a, const void *b) {
  u32 args[2] = { GA(a), GA(b) };
  return (int)(s32)hm_gcall(qs_fn, qs_esp, 2, args);
}
HM_FN(I_qsort) {
  u32 of = qs_fn, oe = qs_esp;
  qs_fn = ARG(3); qs_esp = esp;
  qsort(P(0), ARG(1), ARG(2), qs_cmp);
  qs_fn = of; qs_esp = oe;
  RET32(0);
}

/* atexit list (C++ static destructors) */
typedef struct { u32 fn, arg; } Exit;
static Exit *exits; static u32 nexits, capexits;
static pthread_mutex_t exlk = PTHREAD_MUTEX_INITIALIZER;
HM_FN(I___cxa_atexit) {
  pthread_mutex_lock(&exlk);
  if (nexits == capexits) { capexits = capexits ? capexits * 2 : 1024; exits = realloc(exits, capexits * sizeof *exits); }
  exits[nexits++] = (Exit){ ARG(0), ARG(1) };
  pthread_mutex_unlock(&exlk);
  RET32(0);
}
void hm_run_atexit(u32 esp) {
  while (nexits) { Exit e = exits[--nexits]; hm_gcall(e.fn, esp, 1, &e.arg); }
}

/* function-local static guards (i386: 64-bit guard, byte 0 = done) */
static pthread_mutex_t guardlk = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
HM_FN(I___cxa_guard_acquire) {
  if (__atomic_load_n((u8 *)ARGP(0), __ATOMIC_ACQUIRE)) RET32(0);
  pthread_mutex_lock(&guardlk);
  if (L8(ARG(0))) { pthread_mutex_unlock(&guardlk); RET32(0); }
  RET32(1);
}
HM_FN(I___cxa_guard_release) { __atomic_store_n((u8 *)ARGP(0), 1, __ATOMIC_RELEASE); pthread_mutex_unlock(&guardlk); RET32(0); }
HM_FN(I___cxa_guard_abort) { pthread_mutex_unlock(&guardlk); RET32(0); }
HM_FN(I___cxa_pure_virtual) { hm_die("pure virtual call"); }
/* The game never throws (no __cxa_throw import), so these are unreachable. */
HM_FN(I___cxa_begin_catch) { hm_die("__cxa_begin_catch reached"); }
HM_FN(I___cxa_end_catch) { hm_die("__cxa_end_catch reached"); }
HM_FN(I___cxa_rethrow) { hm_die("__cxa_rethrow reached"); }
HM_FN(I__Unwind_Resume) { hm_die("_Unwind_Resume reached"); }
HM_FN(I___gxx_personality_v0) { hm_die("personality reached"); }
HM_FN(I__Jv_RegisterClasses) { RET32(0); }
HM_FN(I___gmon_start__) { RET32(0); }

/* Lua protected calls: setjmp returns 0; a raised Lua error (longjmp) is fatal for now. */
HM_FN(I__setjmp) { RET32(0); }
HM_FN(I_longjmp) { hm_die("Lua error (longjmp) - not supported yet"); }

/* libgcc */
HM_FN(I___udivdi3) { u64 a = ARGQ(0), b = ARGQ(2); RET64(a / b); }

/* ---- libm ------------------------------------------------------------------------------------ */

HM_FN(I_sin) { RETF(sin(ARGD(0))); }
HM_FN(I_sqrt) { RETF(sqrt(ARGD(0))); }
HM_FN(I_floor) { RETF(floor(ARGD(0))); }
HM_FN(I_ceil) { RETF(ceil(ARGD(0))); }
HM_FN(I_atan2) { RETF(atan2(ARGD(0), ARGD(2))); }
HM_FN(I_fmod) { RETF(fmod(ARGD(0), ARGD(2))); }
HM_FN(I_ldexp) { RETF(ldexp(ARGD(0), ARGS(2))); }
HM_FN(I_frexp) { int e; double v = frexp(ARGD(0), &e); L32(ARG(2)) = (u32)e; RETF(v); }
HM_FN(I_sinf) { RETF(sinf(ARGF(0))); }
HM_FN(I_cosf) { RETF(cosf(ARGF(0))); }
HM_FN(I_tanf) { RETF(tanf(ARGF(0))); }
HM_FN(I_asinf) { RETF(asinf(ARGF(0))); }
HM_FN(I_acosf) { RETF(acosf(ARGF(0))); }
HM_FN(I_atanf) { RETF(atanf(ARGF(0))); }
HM_FN(I_atan2f) { RETF(atan2f(ARGF(0), ARGF(1))); }
HM_FN(I_sinhf) { RETF(sinhf(ARGF(0))); }
HM_FN(I_coshf) { RETF(coshf(ARGF(0))); }
HM_FN(I_tanhf) { RETF(tanhf(ARGF(0))); }
HM_FN(I_expf) { RETF(expf(ARGF(0))); }
HM_FN(I_logf) { RETF(logf(ARGF(0))); }
HM_FN(I_log10f) { RETF(log10f(ARGF(0))); }
HM_FN(I_powf) { RETF(powf(ARGF(0), ARGF(1))); }
HM_FN(I_sqrtf) { RETF(sqrtf(ARGF(0))); }
HM_FN(I_floorf) { RETF(floorf(ARGF(0))); }
HM_FN(I_ceilf) { RETF(ceilf(ARGF(0))); }
HM_FN(I_fmodf) { RETF(fmodf(ARGF(0), ARGF(1))); }
HM_FN(I_ldexpf) { RETF(ldexpf(ARGF(0), ARGS(1))); }
HM_FN(I_frexpf) { int e; float v = frexpf(ARGF(0), &e); L32(ARG(1)) = (u32)e; RETF(v); }
HM_FN(I_modff) { float ip; float v = modff(ARGF(0), &ip); LF32(ARG(1)) = ip; RETF(v); }
HM_FN(I_sincosf) { float s, c; sincosf(ARGF(0), &s, &c); LF32(ARG(1)) = s; LF32(ARG(2)) = c; RET32(0); }

/* ---- init -------------------------------------------------------------------------------------- */

void hm_libc_init(void) {
  files[1] = stdin; files[2] = stdout; files[3] = stderr;
  L32(HM_STDIN) = 1; L32(HM_STDOUT) = 2; L32(HM_STDERR) = 3;

  const unsigned short *t = *__ctype_b_loc() - 128;
  u32 tab = hm_malloc(384 * 2);
  memcpy(G(tab), t, 384 * 2);
  ctype_cell = hm_malloc(4);
  L32(ctype_cell) = tab + 128 * 2;

  /* struct lconv, i386: 10 char* then chars; "C" locale values */
  lconv_g = hm_malloc(64);
  memset(G(lconv_g), CHAR_MAX, 64);
  u32 dot = hm_strdup("."), empty = hm_strdup("");
  L32(lconv_g) = dot;
  for (int i = 1; i < 10; i++) L32(lconv_g + 4 * i) = empty;
}
