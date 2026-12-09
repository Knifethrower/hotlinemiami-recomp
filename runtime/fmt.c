/* printf-family formatting with i386 varargs read from guest memory.
 * Each conversion is re-issued to the host snprintf with a properly typed argument. */
#define _GNU_SOURCE
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct { char *buf; u32 n, len; } Out;

static void put(Out *o, const char *s, u32 k) {
  if (o->len < o->n) {
    u32 room = o->n - o->len;
    memcpy(o->buf + o->len, s, k < room ? k : room);
  }
  o->len += k;
}

int hm_vformat(char *buf, u32 n, const char *fmt, u32 ap) {
  Out o = { buf, n ? n - 1 : 0, 0 };
  char spec[64], tmp[512];
  const char *p = fmt;
  while (*p) {
    if (*p != '%') { const char *q = strchr(p, '%'); u32 k = q ? (u32)(q - p) : (u32)strlen(p); put(&o, p, k); p += k; continue; }
    if (p[1] == '%') { put(&o, "%", 1); p += 2; continue; }
    /* %[flags][width][.prec][length]conv */
    const char *s = p++;
    while (strchr("-+ #0'", *p)) p++;
    int star_w = 0, star_p = 0, w = 0, pr = 0;
    if (*p == '*') { star_w = 1; p++; } else while (*p >= '0' && *p <= '9') p++;
    if (*p == '.') { p++; if (*p == '*') { star_p = 1; p++; } else while (*p >= '0' && *p <= '9') p++; }
    int lng = 0; /* 0 int, 1 long (32-bit on i386), 2 long long, 3 long double, 4 short/char */
    for (;; p++) {
      if (*p == 'l') lng = lng == 1 ? 2 : 1;
      else if (*p == 'L' || *p == 'q') lng = (*p == 'L') ? 3 : 2;
      else if (*p == 'h' || *p == 'z' || *p == 't' || *p == 'j') { if (*p == 'j') lng = 2; }
      else break;
    }
    char conv = *p++;
    /* Host spec without length modifiers; we pass a matching host type. */
    u32 k = 0;
    for (const char *q = s; q < p - 1 && k < sizeof spec - 4; q++)
      if (!strchr("lLqhztj", *q)) spec[k++] = *q;
    if (star_w) { w = (s32)L32(ap); ap += 4; }
    if (star_p) { pr = (s32)L32(ap); ap += 4; }
    int r = 0;
    #define EMIT(...) do { \
      if (star_w && star_p) r = snprintf(tmp, sizeof tmp, spec, w, pr, __VA_ARGS__); \
      else if (star_w) r = snprintf(tmp, sizeof tmp, spec, w, __VA_ARGS__); \
      else if (star_p) r = snprintf(tmp, sizeof tmp, spec, pr, __VA_ARGS__); \
      else r = snprintf(tmp, sizeof tmp, spec, __VA_ARGS__); } while (0)
    switch (conv) {
    case 'd': case 'i':
      if (lng == 2) { spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = conv; spec[k] = 0; EMIT((long long)(s64)L64(ap)); ap += 8; }
      else { spec[k++] = conv; spec[k] = 0; EMIT((int)(s32)L32(ap)); ap += 4; }
      break;
    case 'u': case 'x': case 'X': case 'o':
      if (lng == 2) { spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = conv; spec[k] = 0; EMIT((unsigned long long)L64(ap)); ap += 8; }
      else { spec[k++] = conv; spec[k] = 0; EMIT((unsigned)L32(ap)); ap += 4; }
      break;
    case 'c': spec[k++] = 'c'; spec[k] = 0; EMIT((int)L32(ap)); ap += 4; break;
    case 'p': spec[k++] = '#'; spec[k++] = 'x'; spec[k] = 0; EMIT((unsigned)L32(ap)); ap += 4; break;
    case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
      if (lng == 3) hm_die("printf %%L%c (long double) not supported", conv);
      spec[k++] = conv; spec[k] = 0; EMIT(LF64(ap)); ap += 8;
      break;
    case 's':
      if (lng == 1) { spec[k++] = 'l'; spec[k++] = 's'; spec[k] = 0; EMIT((const wchar_t *)G(L32(ap))); }
      else { spec[k++] = 's'; spec[k] = 0; u32 a = L32(ap); EMIT(a ? (const char *)G(a) : "(null)"); }
      ap += 4;
      break;
    case 'S': spec[k++] = 'l'; spec[k++] = 's'; spec[k] = 0; EMIT((const wchar_t *)G(L32(ap))); ap += 4; break;
    case 'n': L32(L32(ap)) = o.len; ap += 4; continue;
    default: hm_die("printf conversion %%%c not supported (format \"%s\")", conv, fmt);
    }
    #undef EMIT
    if (r < 0) r = 0;
    if ((u32)r < sizeof tmp) put(&o, tmp, (u32)r);
    else { /* long field: format again into a heap buffer */
      char *big = malloc((size_t)r + 1);
      /* Only reachable for %s with huge strings; redo the simple case. */
      if (conv == 's' && !star_w && !star_p) snprintf(big, (size_t)r + 1, spec, (const char *)G(L32(ap - 4)));
      else memset(big, '?', (size_t)r);
      put(&o, big, (u32)r);
      free(big);
    }
  }
  if (n) buf[o.len < o.n ? o.len : o.n] = 0;
  return (int)o.len;
}

char *hm_vformat_alloc(const char *fmt, u32 ap, int *len) {
  char small[1024];
  int n = hm_vformat(small, sizeof small, fmt, ap);
  char *b = malloc((size_t)n + 1);
  if ((u32)n < sizeof small) memcpy(b, small, (size_t)n + 1);
  else hm_vformat(b, (u32)n + 1, fmt, ap);
  *len = n;
  return b;
}

/* ---- thunks -------------------------------------------------------------------------------- */

FILE *hm_file(u32 h); /* libc.c */

HM_FN(I_sprintf) { RET32(hm_vformat(G(ARG(0)), 0x7fffffff, G(ARG(1)), esp + 12)); }
HM_FN(I_snprintf) { RET32(hm_vformat(G(ARG(0)), ARG(1), G(ARG(2)), esp + 16)); }
/* HM_LOG_VSNPRINTF=1 echoes every result: PhyrePrintf formats with vsnprintf and then hands the
 * text to a TTY callback that is silent in this build, so load warnings are otherwise lost. */
static int log_vsn = -1;
HM_FN(I_vsnprintf) {
  int r = hm_vformat(G(ARG(0)), ARG(1), G(ARG(2)), ARG(3));
  if (log_vsn < 0) log_vsn = getenv("HM_LOG_VSNPRINTF") != NULL;
  if (log_vsn && ARG(1)) fprintf(stderr, "vsn: %s\n", (const char *)G(ARG(0)));
  RET32(r);
}
HM_FN(I_printf) {
  int n; char *b = hm_vformat_alloc(G(ARG(0)), esp + 8, &n);
  fwrite(b, 1, (size_t)n, stdout); free(b); RET32(n);
}
HM_FN(I_fprintf) {
  int n; char *b = hm_vformat_alloc(G(ARG(1)), esp + 12, &n);
  fwrite(b, 1, (size_t)n, hm_file(ARG(0))); free(b); RET32(n);
}

/* sscanf: i386 `long` is 32-bit, so drop a single 'l' before integer conversions; all
 * targets are guest pointers, which are host pointers. */
HM_FN(I_sscanf) {
  const char *f = G(ARG(1));
  size_t fl = strlen(f);
  char *g = malloc(fl + 1), *o = g;
  for (const char *p = f; *p;) {
    if (*p != '%') { *o++ = *p++; continue; }
    *o++ = *p++;
    if (*p == '%') { *o++ = *p++; continue; }
    while (*p == '*' || (*p >= '0' && *p <= '9')) *o++ = *p++;
    if (p[0] == 'l' && p[1] != 'l' && strchr("diuxXon", p[1])) { p++; }
    else if (p[0] == 'l' && p[1] == 'l') { *o++ = *p++; *o++ = *p++; }
    while (*p && strchr("hlLqjzt", *p)) *o++ = *p++;
    if (*p == '[') { do { *o++ = *p; } while (*p && *p++ != ']'); continue; }
    if (*p) *o++ = *p++;
  }
  *o = 0;
  void *a[16];
  for (int i = 0; i < 16; i++) a[i] = G(ARG(2 + i));
  int r = sscanf(G(ARG(0)), g, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
  free(g);
  RET32(r);
}
