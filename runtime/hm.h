/* Header for lifted Hotline Miami code. Guest pointer == host pointer (low 4 GB). */
#ifndef HM_H
#define HM_H
#include <stdint.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
typedef uintptr_t uptr;

/* HM_VOLATILE_MEM: every guest access is volatile (compiler keeps x86 program order; diagnosis). */
#ifdef HM_VOLATILE_MEM
#define HM_MEMQ volatile
#else
#define HM_MEMQ
#endif
typedef HM_MEMQ u8  __attribute__((may_alias, aligned(1))) hm_u8;
typedef HM_MEMQ u16 __attribute__((may_alias, aligned(1))) hm_u16;
typedef HM_MEMQ u32 __attribute__((may_alias, aligned(1))) hm_u32;
typedef HM_MEMQ u64 __attribute__((may_alias, aligned(1))) hm_u64;
typedef HM_MEMQ float  __attribute__((may_alias, aligned(1))) hm_f32;
typedef HM_MEMQ double __attribute__((may_alias, aligned(1))) hm_f64;

#define L8(a)   (*(hm_u8  *)(uptr)(u32)(a))
#define L16(a)  (*(hm_u16 *)(uptr)(u32)(a))
#define L32(a)  (*(hm_u32 *)(uptr)(u32)(a))
#define L64(a)  (*(hm_u64 *)(uptr)(u32)(a))
#define LF32(a) (*(hm_f32 *)(uptr)(u32)(a))
#define LF64(a) (*(hm_f64 *)(uptr)(u32)(a))

typedef u64 (*HmFn)(u32 esp, u32 eax, u32 ecx, u32 edx);
#define HM_FN(n) u64 n(u32 esp, u32 eax, u32 ecx, u32 edx)
typedef struct { u32 addr; HmFn fn; } HmEnt;

/* Per-thread machine state that crosses calls. */
extern __thread double hm_fret;   /* x87 st(0) return value */
extern __thread u32 hm_retimm;    /* bytes popped by `ret N` */
extern __thread u32 hm_fpcw;      /* x87 control word */
extern __thread u32 hm_fsw;       /* x87 status word */

HmFn hm_icall(u32 target);
void hm_cpuid(u32 *a, u32 *b, u32 *c, u32 *d);
_Noreturn void hm_unimpl(void);
_Noreturn void hm_unimpl_at(u32 addr);
_Noreturn void hm_bad_jump(u32 at, u32 target);
_Noreturn void hm_fell_off(u32 func);
_Noreturn void hm_bad_write(void);
_Noreturn void hm_unknown_call(u32 target);
double hm_frndint(double v);
s32 hm_fist16(double v);
s32 hm_fist32(double v);
s64 hm_fist64(double v);
s32 hm_cvtt32(double v);
int hm_cond_rt(u32 fk, u32 cc, u32 fa, u32 fb, u32 fr, u32 fc, double fda, double fdb);   /* IR-lifted code */
void hm_trace_fn(u32 addr, u32 esp);   /* HMLIFT_TRACE debug builds: function entry */

static inline double hm_d64(u64 x) { union { u64 u; double d; } v = { x }; return v.d; }
static inline float hm_u2f(u32 x) { union { u32 u; float f; } v = { x }; return v.f; }

/* Flag kinds; the low byte of fk holds the operand size in bits. */
enum { HM_SUB = 0x100, HM_ADD = 0x200, HM_LOGIC = 0x300, HM_SBB = 0x400, HM_ADC = 0x500,
       HM_FCMP = 0x600, HM_SAHF = 0x700, HM_BT = 0x800, HM_MULOV = 0x900 };

enum { HM_CF = 1, HM_PF = 4, HM_ZF = 0x40, HM_SF = 0x80, HM_OF = 0x800 };

static inline u32 hm_eflags(u32 fk, u32 fa, u32 fb, u32 fr, u32 fc, double fda, double fdb) {
  u32 bits = fk & 0xff, kind = fk & 0xff00;
  u32 m = bits == 32 ? 0xffffffffu : ((1u << bits) - 1);
  u32 sb = 1u << (bits - 1);
  u32 a = fa & m, b = fb & m, r = fr & m, f = 0;
  switch (kind) {
  case HM_FCMP:
    if (__builtin_isunordered(fda, fdb)) return HM_ZF | HM_PF | HM_CF;
    if (fda < fdb) return HM_CF;
    if (fda == fdb) return HM_ZF;
    return 0;
  case HM_SAHF: return fr & (HM_CF | HM_PF | HM_ZF | HM_SF | 0x10);
  case HM_BT: return fr & 1;
  case HM_MULOV: return fr ? (HM_CF | HM_OF) : 0;
  case HM_SUB: if (a < b) f |= HM_CF; if ((a ^ b) & (a ^ r) & sb) f |= HM_OF; break;
  case HM_SBB: if (a < b || (fc && a == b)) f |= HM_CF; if ((a ^ b) & (a ^ r) & sb) f |= HM_OF; break;
  case HM_ADD: if (r < a) f |= HM_CF; if (~(a ^ b) & (a ^ r) & sb) f |= HM_OF; break;
  case HM_ADC: if (r < a || (fc && r == a)) f |= HM_CF; if (~(a ^ b) & (a ^ r) & sb) f |= HM_OF; break;
  default: break; /* LOGIC: CF = OF = 0 */
  }
  if (r == 0) f |= HM_ZF;
  if (r & sb) f |= HM_SF;
  if (!__builtin_parity(r & 0xff)) f |= HM_PF;
  return f;
}

/* cc numbering follows iced_x86::ConditionCode: none,o,no,b,ae,e,ne,be,a,s,ns,p,np,l,ge,le,g */
static inline int hm_cond(u32 fk, u32 cc, u32 fa, u32 fb, u32 fr, u32 fc, double fda, double fdb) {
  u32 f = hm_eflags(fk, fa, fb, fr, fc, fda, fdb);
  int cf = !!(f & HM_CF), zf = !!(f & HM_ZF), sf = !!(f & HM_SF), of = !!(f & HM_OF), pf = !!(f & HM_PF);
  switch (cc) {
  case 1: return of;  case 2: return !of;
  case 3: return cf;  case 4: return !cf;
  case 5: return zf;  case 6: return !zf;
  case 7: return cf | zf; case 8: return !(cf | zf);
  case 9: return sf;  case 10: return !sf;
  case 11: return pf; case 12: return !pf;
  case 13: return sf != of; case 14: return sf == of;
  case 15: return zf | (sf != of); case 16: return !zf && sf == of;
  }
  return 0;
}

#endif
