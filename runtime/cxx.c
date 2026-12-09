/* libstdc++ (GCC 4.4, i386 layouts) used by the game: COW std::string / std::wstring,
 * red-black tree and list node helpers, operator new/delete, std::wostringstream.
 * Written from the documented data structures; game-side inlined code reads and writes the
 * same layouts, so they must match exactly.
 *
 * COW string: object = one pointer to the characters; _Rep sits 12 bytes before them:
 *   +0 length, +4 capacity, +8 refcount (-1 leaked, 0 one owner, >0 shared). */
#include "rt.h"
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define NPOS 0xffffffffu

typedef struct { u32 *empty; u32 cs; } Kind;         /* empty rep address (set at image load), char size */
static const Kind KS = { &hm_sym.empty_rep, 1 }, KW = { &hm_sym.wempty_rep, 4 };

#define R_LEN(r) L32((r) + 0)
#define R_CAP(r) L32((r) + 4)
#define R_REF(r) L32((r) + 8)
#define DATA(r) ((r) + 12)
#define REP(p) ((p) - 12)
#define STR(o) L32(o)                                  /* string object -> char data */

static u32 max_size(const Kind *k) { return ((NPOS - 12) / k->cs - 1) / 4; }
static void put_char(const Kind *k, u32 at, u32 c) { if (k->cs == 1) L8(at) = (u8)c; else L32(at) = c; }
static void copy_chars(const Kind *k, u32 dst, u32 src, u32 n) { if (n) memmove(G(dst), G(src), (size_t)n * k->cs); }

static u32 s_create(const Kind *k, u32 cap, u32 old_cap) {
  if (cap > max_size(k)) hm_die("basic_string::_S_create length error");
  if (cap > old_cap && cap < 2 * old_cap) cap = 2 * old_cap;
  const u32 page = 4096, mhdr = 16;
  u32 size = (cap + 1) * k->cs + 12;
  if (size + mhdr > page && cap > old_cap) {
    u32 extra = page - ((size + mhdr) % page);
    cap += extra / k->cs;
    if (cap > max_size(k)) cap = max_size(k);
    size = (cap + 1) * k->cs + 12;
  }
  u32 r = hm_malloc(size);
  R_CAP(r) = cap;
  R_REF(r) = 0;
  return r;
}
static void set_len_sharable(const Kind *k, u32 r, u32 n) {
  if (r == *k->empty) return;
  R_REF(r) = 0;
  R_LEN(r) = n;
  put_char(k, DATA(r) + n * k->cs, 0);
}
static void dispose(const Kind *k, u32 r) {
  if (r == *k->empty) return;
  if ((s32)__atomic_fetch_add((u32 *)G(r + 8), (u32)-1, __ATOMIC_ACQ_REL) <= 0) hm_free(r);
}
static u32 clone(const Kind *k, u32 r, u32 extra) {
  u32 n = s_create(k, R_LEN(r) + extra, R_CAP(r));
  copy_chars(k, DATA(n), DATA(r), R_LEN(r));
  set_len_sharable(k, n, R_LEN(r));
  return DATA(n);
}
static u32 grab(const Kind *k, u32 r) {
  if ((s32)R_REF(r) < 0) return clone(k, r, 0); /* leaked: must copy */
  if (r != *k->empty) __atomic_fetch_add((u32 *)G(r + 8), 1, __ATOMIC_ACQ_REL);
  return DATA(r);
}
static u32 construct(const Kind *k, u32 src, u32 n) {
  if (n == 0) return DATA(*k->empty);
  u32 r = s_create(k, n, 0);
  copy_chars(k, DATA(r), src, n);
  set_len_sharable(k, r, n);
  return DATA(r);
}
static u32 xlen(const Kind *k, u32 s) {
  if (!s) hm_die("basic_string::basic_string from NULL");
  return k->cs == 1 ? (u32)strlen(G(s)) : (u32)wcslen(G(s));
}
static void mutate(const Kind *k, u32 obj, u32 pos, u32 len1, u32 len2) {
  u32 r = REP(STR(obj));
  u32 old = R_LEN(r), nsz = old + len2 - len1, how_much = old - pos - len1;
  if (nsz > R_CAP(r) || (s32)R_REF(r) > 0) {
    u32 n = s_create(k, nsz, R_CAP(r));
    copy_chars(k, DATA(n), DATA(r), pos);
    copy_chars(k, DATA(n) + (pos + len2) * k->cs, DATA(r) + (pos + len1) * k->cs, how_much);
    dispose(k, r);
    STR(obj) = DATA(n);
    r = n;
  } else if (how_much && len1 != len2) {
    copy_chars(k, DATA(r) + (pos + len2) * k->cs, DATA(r) + (pos + len1) * k->cs, how_much);
  }
  set_len_sharable(k, r, nsz);
}
static void reserve(const Kind *k, u32 obj, u32 res) {
  u32 r = REP(STR(obj));
  if (res != R_CAP(r) || (s32)R_REF(r) > 0) {
    if (res < R_LEN(r)) res = R_LEN(r);
    u32 d = clone(k, r, res - R_LEN(r));
    dispose(k, r);
    STR(obj) = d;
  }
}
static void leak_hard(const Kind *k, u32 obj) {
  u32 r = REP(STR(obj));
  if (r == *k->empty) return;
  if ((s32)R_REF(r) > 0) mutate(k, obj, 0, 0, 0);
  R_REF(REP(STR(obj))) = (u32)-1;
}
static void leak(const Kind *k, u32 obj) { if ((s32)R_REF(REP(STR(obj))) >= 0) leak_hard(k, obj); }
static void append(const Kind *k, u32 obj, u32 src, u32 n) {
  if (!n) return;
  u32 r = REP(STR(obj));
  u32 len = R_LEN(r), nl = len + n;
  if (nl > max_size(k)) hm_die("basic_string::append length error");
  if (nl > R_CAP(r) || (s32)R_REF(r) > 0) {
    /* source may live inside this string: keep its offset across the reallocation */
    int inside = src >= DATA(r) && src <= DATA(r) + len * k->cs;
    u32 off = src - DATA(r);
    reserve(k, obj, nl);
    if (inside) src = STR(obj) + off;
  }
  copy_chars(k, STR(obj) + len * k->cs, src, n);
  set_len_sharable(k, REP(STR(obj)), nl);
}
static void append_fill(const Kind *k, u32 obj, u32 n, u32 c) {
  if (!n) return;
  u32 len = R_LEN(REP(STR(obj))), nl = len + n;
  if (nl > R_CAP(REP(STR(obj))) || (s32)R_REF(REP(STR(obj))) > 0) reserve(k, obj, nl);
  for (u32 i = 0; i < n; i++) put_char(k, STR(obj) + (len + i) * k->cs, c);
  set_len_sharable(k, REP(STR(obj)), nl);
}
static void assign(const Kind *k, u32 obj, u32 other) {
  if (STR(obj) != STR(other)) {
    u32 t = grab(k, REP(STR(other)));
    dispose(k, REP(STR(obj)));
    STR(obj) = t;
  }
}
static void resize(const Kind *k, u32 obj, u32 n, u32 c) {
  u32 sz = R_LEN(REP(STR(obj)));
  if (n > max_size(k)) hm_die("basic_string::resize length error");
  if (sz < n) append_fill(k, obj, n - sz, c);
  else if (n < sz) mutate(k, obj, n, sz - n, 0);
}
static s32 compare(const Kind *k, u32 a, u32 alen, u32 b, u32 blen) {
  u32 n = alen < blen ? alen : blen;
  for (u32 i = 0; i < n; i++) {
    u32 x = k->cs == 1 ? L8(a + i) : L32(a + 4 * i), y = k->cs == 1 ? L8(b + i) : L32(b + 4 * i);
    if (x != y) return k->cs == 1 ? (s32)(u8)x - (s32)(u8)y : ((s32)x < (s32)y ? -1 : 1);
  }
  return (s32)(alen - blen);
}

/* ---- std::string ------------------------------------------------------------------------------ */

HM_FN(I__ZNSs4_Rep9_S_createEjjRKSaIcE) { RET32(s_create(&KS, ARG(0), ARG(1))); }
HM_FN(I__ZNSs4_Rep10_M_destroyERKSaIcE) { hm_free(ARG(0)); RET32(0); }
HM_FN(I__ZNSs12_M_leak_hardEv) { leak_hard(&KS, ARG(0)); RET32(0); }
HM_FN(I__ZNSsC1EPKcRKSaIcE) { STR(ARG(0)) = construct(&KS, ARG(1), xlen(&KS, ARG(1))); RET32(0); }
HM_FN(I__ZNSsC1ERKSs) { STR(ARG(0)) = grab(&KS, REP(STR(ARG(1)))); RET32(0); }
HM_FN(I__ZNSsC1ERKSsjj) {
  u32 src = STR(ARG(1)), sz = R_LEN(REP(src)), pos = ARG(2), n = ARG(3);
  if (pos > sz) hm_die("basic_string::basic_string out of range");
  if (n > sz - pos) n = sz - pos;
  STR(ARG(0)) = construct(&KS, src + pos, n);
  RET32(0);
}
HM_FN(I__ZNSsD1Ev) { dispose(&KS, REP(STR(ARG(0)))); RET32(0); }
HM_FN(I__ZNSs6assignERKSs) { assign(&KS, ARG(0), ARG(1)); RET32(ARG(0)); }
HM_FN(I__ZNSs6assignEPKcj) {   /* assign(const char *, size_type): copy first, the source may be inside this string */
  u32 d = construct(&KS, ARG(1), ARG(2));
  dispose(&KS, REP(STR(ARG(0))));
  STR(ARG(0)) = d;
  RET32(ARG(0));
}
HM_FN(I__ZNSs6resizeEjc) { resize(&KS, ARG(0), ARG(1), ARG(2) & 0xff); RET32(0); }
HM_FN(I__ZNKSs7compareERKSs) {
  u32 a = STR(ARG(0)), b = STR(ARG(1));
  RET32(compare(&KS, a, R_LEN(REP(a)), b, R_LEN(REP(b))));
}
HM_FN(I__ZNKSs7compareEPKc) {
  u32 a = STR(ARG(0));
  RET32(compare(&KS, a, R_LEN(REP(a)), ARG(1), xlen(&KS, ARG(1))));
}

/* ---- std::wstring ------------------------------------------------------------------------------ */

#define W(name) HM_FN(I__ZNSbIwSt11char_traitsIwESaIwEE##name)
#define WK(name) HM_FN(I__ZNKSbIwSt11char_traitsIwESaIwEE##name)
W(4_Rep9_S_createEjjRKS1_) { RET32(s_create(&KW, ARG(0), ARG(1))); }
W(4_Rep10_M_destroyERKS1_) { hm_free(ARG(0)); RET32(0); }
W(12_M_leak_hardEv) { leak_hard(&KW, ARG(0)); RET32(0); }
W(C1EPKwRKS1_) { STR(ARG(0)) = construct(&KW, ARG(1), xlen(&KW, ARG(1))); RET32(0); }
W(C1ERKS2_) { STR(ARG(0)) = grab(&KW, REP(STR(ARG(1)))); RET32(0); }
W(C1ERKS2_jj) {
  u32 src = STR(ARG(1)), sz = R_LEN(REP(src)), pos = ARG(2), n = ARG(3);
  if (pos > sz) hm_die("wstring::wstring out of range");
  if (n > sz - pos) n = sz - pos;
  STR(ARG(0)) = construct(&KW, src + pos * 4, n);
  RET32(0);
}
W(D1Ev) { dispose(&KW, REP(STR(ARG(0)))); RET32(0); }
W(6assignERKS2_) { assign(&KW, ARG(0), ARG(1)); RET32(ARG(0)); }
W(6resizeEjw) { resize(&KW, ARG(0), ARG(1), ARG(2)); RET32(0); }
W(7reserveEj) { reserve(&KW, ARG(0), ARG(1)); RET32(0); }
W(6appendEPKwj) { append(&KW, ARG(0), ARG(1), ARG(2)); RET32(ARG(0)); }
W(6appendERKS2_) { u32 s = STR(ARG(1)); append(&KW, ARG(0), s, R_LEN(REP(s))); RET32(ARG(0)); }
W(6appendEjw) { append_fill(&KW, ARG(0), ARG(1), ARG(2)); RET32(ARG(0)); }
W(7replaceEjjPKwj) {
  u32 obj = ARG(0), pos = ARG(1), n1 = ARG(2), s = ARG(3), n2 = ARG(4);
  u32 sz = R_LEN(REP(STR(obj)));
  if (pos > sz) hm_die("wstring::replace out of range");
  if (n1 > sz - pos) n1 = sz - pos;
  u32 tmp = 0;
  if (n2) { tmp = hm_malloc(n2 * 4); memcpy(G(tmp), G(s), (size_t)n2 * 4); } /* source may alias */
  mutate(&KW, obj, pos, n1, n2);
  if (n2) { memcpy(G(STR(obj) + pos * 4), G(tmp), (size_t)n2 * 4); hm_free(tmp); }
  RET32(obj);
}
/* begin()/end() return a __normal_iterator by hidden pointer: arg0 = result, arg1 = this. */
W(5beginEv) { leak(&KW, ARG(1)); L32(ARG(0)) = STR(ARG(1)); RETSRET(ARG(0)); }
W(3endEv) { leak(&KW, ARG(1)); u32 p = STR(ARG(1)); L32(ARG(0)) = p + R_LEN(REP(p)) * 4; RETSRET(ARG(0)); }
WK(7compareERKS2_) {
  u32 a = STR(ARG(0)), b = STR(ARG(1));
  RET32(compare(&KW, a, R_LEN(REP(a)), b, R_LEN(REP(b))));
}
WK(4findEPKwjj) {
  u32 d = STR(ARG(0)), sz = R_LEN(REP(d)), s = ARG(1), pos = ARG(2), n = ARG(3);
  if (n == 0) RET32(pos <= sz ? pos : NPOS);
  if (n > sz) RET32(NPOS);
  for (; pos + n <= sz; pos++)
    if (!memcmp(G(d + pos * 4), G(s), (size_t)n * 4)) RET32(pos);
  RET32(NPOS);
}

/* ---- std::wostringstream ----------------------------------------------------------------------
 * The game inlines the destructor and str(), so the object follows libstdc++'s i386 layout:
 *   +0x00 ostream vptr  +0x04 stringbuf (vptr, 6 buffer pointers, locale @+0x20, mode @+0x24,
 *   _M_string @+0x28)  +0x2c basic_ios / ios_base (vptr, precision @+0x30, width @+0x34,
 *   flags @+0x38). We keep the text directly in _M_string. */
#define VT_OSS   hm_sym.vt_oss   /* copy-relocated vtable of basic_ostringstream<wchar_t> */
#define VTT_OSS  hm_sym.vtt_oss
#define VT_SBUF  hm_sym.vt_sbuf
#define VT_IOS   hm_sym.vt_ios
#define OSS_IOS  0x2cu
#define IOS_PREC 0x04u
#define IOS_FLAGS 0x0cu

static void oss_append_ascii(u32 obj, const char *s) {
  u32 n = (u32)strlen(s);
  u32 tmp = hm_malloc(n * 4 + 4);
  for (u32 i = 0; i < n; i++) L32(tmp + 4 * i) = (u8)s[i];
  append(&KW, obj + 0x28, tmp, n);
  hm_free(tmp);
}
static u32 ios_of(u32 os) { return os + L32(L32(os) - 12); } /* virtual base via vtable */

HM_FN(I__ZNSt19basic_ostringstreamIwSt11char_traitsIwESaIwEEC1ESt13_Ios_Openmode) {
  u32 o = ARG(0);
  memset(G(o), 0, 0x2c + 0x70);
  L32(o + 0x00) = VT_OSS + 12;
  L32(o + 0x04) = VT_SBUF + 8;
  L32(o + 0x24) = ARG(1) | 0x10; /* ios_base::out */
  L32(o + 0x28) = DATA(HM_WEMPTY_REP);
  L32(o + OSS_IOS) = VT_IOS + 8;
  L32(o + OSS_IOS + IOS_PREC) = 6;
  L32(o + OSS_IOS + IOS_FLAGS) = 0x1002; /* skipws | dec */
  RET32(0);
}
HM_FN(I__ZNSt19basic_ostringstreamIwSt11char_traitsIwESaIwEED1Ev) {
  u32 o = ARG(0);
  dispose(&KW, REP(STR(o + 0x28)));
  L32(o + 0x28) = DATA(HM_WEMPTY_REP);
  RET32(0);
}
HM_FN(I__ZNSt13basic_ostreamIwSt11char_traitsIwEElsEi) {
  u32 os = ARG(0), ios = ios_of(os), fl = L32(ios + IOS_FLAGS);
  char b[32];
  s32 v = ARGS(1);
  if (fl & (1u << 3)) snprintf(b, sizeof b, "%x", (u32)v);       /* hex */
  else if (fl & (1u << 6)) snprintf(b, sizeof b, "%o", (u32)v);  /* oct */
  else snprintf(b, sizeof b, (fl & (1u << 11)) ? "%+d" : "%d", v); /* showpos */
  oss_append_ascii(os, b);
  RET32(os);
}
HM_FN(I__ZNSt13basic_ostreamIwSt11char_traitsIwEE9_M_insertIdEERS2_T_) {
  u32 os = ARG(0), ios = ios_of(os), fl = L32(ios + IOS_FLAGS);
  int prec = (s32)L32(ios + IOS_PREC);
  double v = ARGD(1);
  char b[512];
  u32 ff = fl & ((1u << 2) | (1u << 8)); /* fixed | scientific */
  if (ff == (1u << 2)) snprintf(b, sizeof b, "%.*f", prec, v);
  else if (ff == (1u << 8)) snprintf(b, sizeof b, "%.*e", prec, v);
  else snprintf(b, sizeof b, "%.*g", prec ? prec : 6, v);
  oss_append_ascii(os, b);
  RET32(os);
}
/* basic_stringbuf::str() const: arg0 = result wstring (hidden pointer), arg1 = this (stringbuf). */
HM_FN(I__ZNKSt15basic_stringbufIwSt11char_traitsIwESaIwEE3strEv) {
  u32 sb = ARG(1);
  STR(ARG(0)) = grab(&KW, REP(STR(sb + 0x24)));
  RETSRET(ARG(0));
}
HM_FN(I__ZNSt6localeD1Ev) { RET32(0); }
HM_FN(I__ZNSt8ios_baseD2Ev) { RET32(0); }
HM_FN(I__ZNSt8ios_base4InitC1Ev) { RET32(0); }
HM_FN(I__ZNSt8ios_base4InitD1Ev) { RET32(0); }

void hm_cxx_init(void) {
  /* vtable copies: virtual-base offset at [-12] is what inlined code reads */
  L32(VT_OSS + 0) = OSS_IOS;
  u32 fake = hm_malloc(64);
  memset(G(fake), 0, 64);
  L32(fake) = OSS_IOS;                 /* construction vtable basic_ostream-in-ostringstream */
  L32(fake + 32) = (u32)-(s32)OSS_IOS;  /* its basic_ios part: offset-to-top */
  L32(VTT_OSS + 0) = VT_OSS + 12;
  L32(VTT_OSS + 4) = fake + 12;
  L32(VTT_OSS + 8) = fake + 32 + 12;
}

/* ---- operator new / delete ---------------------------------------------------------------------- */

HM_FN(I__Znwj) { u32 p = hm_malloc(ARG(0)); if (!p) hm_die("operator new failed"); RET32(p); }
HM_FN(I__Znaj) { u32 p = hm_malloc(ARG(0)); if (!p) hm_die("operator new[] failed"); RET32(p); }
HM_FN(I__ZdlPv) { hm_free(ARG(0)); RET32(0); }
HM_FN(I__ZdaPv) { hm_free(ARG(0)); RET32(0); }
HM_FN(I__ZSt17__throw_bad_allocv) { hm_die("std::bad_alloc"); }
HM_FN(I__ZSt20__throw_length_errorPKc) { hm_die("std::length_error: %s", (char *)ARGP(0)); }
HM_FN(I__ZSt20__throw_out_of_rangePKc) { hm_die("std::out_of_range: %s", (char *)ARGP(0)); }

/* ---- std::list node ------------------------------------------------------------------------------
 * _List_node_base: +0 next, +4 prev */
#define NX(n) L32((n) + 0)
#define PV(n) L32((n) + 4)
HM_FN(I__ZNSt15_List_node_base4hookEPS_) {
  u32 t = ARG(0), pos = ARG(1);
  NX(t) = pos; PV(t) = PV(pos); NX(PV(pos)) = t; PV(pos) = t;
  RET32(0);
}
HM_FN(I__ZNSt15_List_node_base6unhookEv) {
  u32 t = ARG(0), n = NX(t), p = PV(t);
  NX(p) = n; PV(n) = p;
  RET32(0);
}
/* this->transfer(first, last): move [first, last) before this */
HM_FN(I__ZNSt15_List_node_base8transferEPS_S0_) {
  u32 pos = ARG(0), first = ARG(1), last = ARG(2);
  if (pos != last) {
    NX(PV(last)) = pos;
    NX(PV(first)) = last;
    NX(PV(pos)) = first;
    u32 tmp = PV(pos);
    PV(pos) = PV(last);
    PV(last) = PV(first);
    PV(first) = tmp;
  }
  RET32(0);
}
HM_FN(I__ZNSt15_List_node_base4swapERS_S0_) {
  u32 x = ARG(0), y = ARG(1);
  if (NX(x) != x) {
    if (NX(y) != y) {
      u32 t;
      t = NX(x); NX(x) = NX(y); NX(y) = t;
      t = PV(x); PV(x) = PV(y); PV(y) = t;
      PV(NX(x)) = x; NX(PV(x)) = x;
      PV(NX(y)) = y; NX(PV(y)) = y;
    } else {
      NX(y) = NX(x); PV(y) = PV(x);
      PV(NX(y)) = y; NX(PV(y)) = y;
      NX(x) = PV(x) = x;
    }
  } else if (NX(y) != y) {
    NX(x) = NX(y); PV(x) = PV(y);
    PV(NX(x)) = x; NX(PV(x)) = x;
    NX(y) = PV(y) = y;
  }
  RET32(0);
}

/* ---- red-black tree ---------------------------------------------------------------------------------
 * _Rb_tree_node_base: +0 color (0 red, 1 black), +4 parent, +8 left, +12 right.
 * Header: parent = root, left = leftmost, right = rightmost; header is red. */
#define COL(n) L32((n) + 0)
#define PAR(n) L32((n) + 4)
#define LEFT(n) L32((n) + 8)
#define RIGHT(n) L32((n) + 12)
enum { RED = 0, BLACK = 1 };

static u32 rb_increment(u32 x) {
  if (RIGHT(x)) { x = RIGHT(x); while (LEFT(x)) x = LEFT(x); return x; }
  u32 y = PAR(x);
  while (x == RIGHT(y)) { x = y; y = PAR(y); }
  if (RIGHT(x) != y) x = y;
  return x;
}
static u32 rb_decrement(u32 x) {
  if (COL(x) == RED && PAR(PAR(x)) == x) return RIGHT(x); /* header -> rightmost */
  if (LEFT(x)) { u32 y = LEFT(x); while (RIGHT(y)) y = RIGHT(y); return y; }
  u32 y = PAR(x);
  while (x == LEFT(y)) { x = y; y = PAR(y); }
  return y;
}
HM_FN(I__ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base) { RET32(rb_increment(ARG(0))); }
HM_FN(I__ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base) { RET32(rb_increment(ARG(0))); }
HM_FN(I__ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base) { RET32(rb_decrement(ARG(0))); }
HM_FN(I__ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base) { RET32(rb_decrement(ARG(0))); }

static void rot_left(u32 x, u32 rootp) {
  u32 y = RIGHT(x);
  RIGHT(x) = LEFT(y);
  if (LEFT(y)) PAR(LEFT(y)) = x;
  PAR(y) = PAR(x);
  if (x == L32(rootp)) L32(rootp) = y;
  else if (x == LEFT(PAR(x))) LEFT(PAR(x)) = y;
  else RIGHT(PAR(x)) = y;
  LEFT(y) = x;
  PAR(x) = y;
}
static void rot_right(u32 x, u32 rootp) {
  u32 y = LEFT(x);
  LEFT(x) = RIGHT(y);
  if (RIGHT(y)) PAR(RIGHT(y)) = x;
  PAR(y) = PAR(x);
  if (x == L32(rootp)) L32(rootp) = y;
  else if (x == RIGHT(PAR(x))) RIGHT(PAR(x)) = y;
  else LEFT(PAR(x)) = y;
  RIGHT(y) = x;
  PAR(x) = y;
}

/* (insert_left, x, p, header) */
HM_FN(I__ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_) {
  int insert_left = (u8)ARG(0);
  u32 x = ARG(1), p = ARG(2), h = ARG(3), rootp = h + 4;
  PAR(x) = p; LEFT(x) = 0; RIGHT(x) = 0; COL(x) = RED;
  if (insert_left) {
    LEFT(p) = x;
    if (p == h) { PAR(h) = x; RIGHT(h) = x; }
    else if (p == LEFT(h)) LEFT(h) = x;
  } else {
    RIGHT(p) = x;
    if (p == RIGHT(h)) RIGHT(h) = x;
  }
  while (x != L32(rootp) && COL(PAR(x)) == RED) {
    u32 xpp = PAR(PAR(x));
    if (PAR(x) == LEFT(xpp)) {
      u32 y = RIGHT(xpp);
      if (y && COL(y) == RED) { COL(PAR(x)) = BLACK; COL(y) = BLACK; COL(xpp) = RED; x = xpp; }
      else {
        if (x == RIGHT(PAR(x))) { x = PAR(x); rot_left(x, rootp); }
        COL(PAR(x)) = BLACK; COL(xpp) = RED; rot_right(xpp, rootp);
      }
    } else {
      u32 y = LEFT(xpp);
      if (y && COL(y) == RED) { COL(PAR(x)) = BLACK; COL(y) = BLACK; COL(xpp) = RED; x = xpp; }
      else {
        if (x == LEFT(PAR(x))) { x = PAR(x); rot_right(x, rootp); }
        COL(PAR(x)) = BLACK; COL(xpp) = RED; rot_left(xpp, rootp);
      }
    }
  }
  COL(L32(rootp)) = BLACK;
  RET32(0);
}

/* (z, header) -> node to free (z) */
HM_FN(I__ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_) {
  u32 z = ARG(0), h = ARG(1), rootp = h + 4, lm = h + 8, rm = h + 12;
  u32 y = z, x, xp;
  if (!LEFT(y)) x = RIGHT(y);
  else if (!RIGHT(y)) x = LEFT(y);
  else { y = RIGHT(y); while (LEFT(y)) y = LEFT(y); x = RIGHT(y); }
  if (y != z) {
    PAR(LEFT(z)) = y;
    LEFT(y) = LEFT(z);
    if (y != RIGHT(z)) {
      xp = PAR(y);
      if (x) PAR(x) = PAR(y);
      LEFT(PAR(y)) = x;
      RIGHT(y) = RIGHT(z);
      PAR(RIGHT(z)) = y;
    } else xp = y;
    if (L32(rootp) == z) L32(rootp) = y;
    else if (LEFT(PAR(z)) == z) LEFT(PAR(z)) = y;
    else RIGHT(PAR(z)) = y;
    PAR(y) = PAR(z);
    u32 c = COL(y); COL(y) = COL(z); COL(z) = c;
    y = z;
  } else {
    xp = PAR(y);
    if (x) PAR(x) = PAR(y);
    if (L32(rootp) == z) L32(rootp) = x;
    else if (LEFT(PAR(z)) == z) LEFT(PAR(z)) = x;
    else RIGHT(PAR(z)) = x;
    if (L32(lm) == z) {
      if (!RIGHT(z)) L32(lm) = PAR(z);
      else { u32 t = x; while (LEFT(t)) t = LEFT(t); L32(lm) = t; }
    }
    if (L32(rm) == z) {
      if (!LEFT(z)) L32(rm) = PAR(z);
      else { u32 t = x; while (RIGHT(t)) t = RIGHT(t); L32(rm) = t; }
    }
  }
  if (COL(y) != RED) {
    while (x != L32(rootp) && (!x || COL(x) == BLACK)) {
      if (x == LEFT(xp)) {
        u32 w = RIGHT(xp);
        if (COL(w) == RED) { COL(w) = BLACK; COL(xp) = RED; rot_left(xp, rootp); w = RIGHT(xp); }
        if ((!LEFT(w) || COL(LEFT(w)) == BLACK) && (!RIGHT(w) || COL(RIGHT(w)) == BLACK)) {
          COL(w) = RED; x = xp; xp = PAR(xp);
        } else {
          if (!RIGHT(w) || COL(RIGHT(w)) == BLACK) { COL(LEFT(w)) = BLACK; COL(w) = RED; rot_right(w, rootp); w = RIGHT(xp); }
          COL(w) = COL(xp); COL(xp) = BLACK;
          if (RIGHT(w)) COL(RIGHT(w)) = BLACK;
          rot_left(xp, rootp);
          break;
        }
      } else {
        u32 w = LEFT(xp);
        if (COL(w) == RED) { COL(w) = BLACK; COL(xp) = RED; rot_right(xp, rootp); w = LEFT(xp); }
        if ((!RIGHT(w) || COL(RIGHT(w)) == BLACK) && (!LEFT(w) || COL(LEFT(w)) == BLACK)) {
          COL(w) = RED; x = xp; xp = PAR(xp);
        } else {
          if (!LEFT(w) || COL(LEFT(w)) == BLACK) { COL(RIGHT(w)) = BLACK; COL(w) = RED; rot_left(w, rootp); w = LEFT(xp); }
          COL(w) = COL(xp); COL(xp) = BLACK;
          if (LEFT(w)) COL(LEFT(w)) = BLACK;
          rot_right(xp, rootp);
          break;
        }
      }
    }
    if (x) COL(x) = BLACK;
  }
  RET32(y);
}
