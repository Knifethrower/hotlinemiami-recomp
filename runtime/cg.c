/* NVIDIA Cg runtime emulation: Cg source -> GLSL (1.20 / ES 1.00 common subset), programs
 * linked per vertex/fragment pair at draw time, parameters uploaded before each draw.
 * Covers the Cg subset of the game's PhyreEngine shaders: structs with semantics, global
 * uniforms, mul / tex2D / lerp / saturate / frac, discard. */
#define _GNU_SOURCE
#include "rt.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_opengl.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- GL entry points used by the shim (host side) --------------------------------------------- */

#define GLFN(ret, name, args) static ret (*name) args
GLFN(GLuint, xCreateShader, (GLenum));
GLFN(void, xShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *));
GLFN(void, xCompileShader, (GLuint));
GLFN(void, xGetShaderiv, (GLuint, GLenum, GLint *));
GLFN(void, xGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *));
GLFN(GLuint, xCreateProgram, (void));
GLFN(void, xAttachShader, (GLuint, GLuint));
GLFN(void, xBindAttribLocation, (GLuint, GLuint, const GLchar *));
GLFN(void, xLinkProgram, (GLuint));
GLFN(void, xGetProgramiv, (GLuint, GLenum, GLint *));
GLFN(void, xGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *));
GLFN(void, xUseProgram, (GLuint));
GLFN(GLint, xGetUniformLocation, (GLuint, const GLchar *));
GLFN(void, xUniform1i, (GLint, GLint));
GLFN(void, xUniform1fv, (GLint, GLsizei, const GLfloat *));
GLFN(void, xUniform2fv, (GLint, GLsizei, const GLfloat *));
GLFN(void, xUniform3fv, (GLint, GLsizei, const GLfloat *));
GLFN(void, xUniform4fv, (GLint, GLsizei, const GLfloat *));
GLFN(void, xUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *));
GLFN(void, xVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *));
GLFN(void, xEnableVertexAttribArray, (GLuint));
GLFN(void, xDisableVertexAttribArray, (GLuint));
GLFN(void, xActiveTexture, (GLenum));
GLFN(void, xBindTexture, (GLenum, GLuint));
GLFN(void, xGetIntegerv, (GLenum, GLint *));

static void gl_load(void) {
  if (xCreateShader) return;
#define L(v, n) do { *(void **)&v = SDL_GL_GetProcAddress(n); if (!v) hm_die("GL: %s missing", n); } while (0)
  L(xCreateShader, "glCreateShader"); L(xShaderSource, "glShaderSource"); L(xCompileShader, "glCompileShader");
  L(xGetShaderiv, "glGetShaderiv"); L(xGetShaderInfoLog, "glGetShaderInfoLog"); L(xCreateProgram, "glCreateProgram");
  L(xAttachShader, "glAttachShader"); L(xBindAttribLocation, "glBindAttribLocation"); L(xLinkProgram, "glLinkProgram");
  L(xGetProgramiv, "glGetProgramiv"); L(xGetProgramInfoLog, "glGetProgramInfoLog"); L(xUseProgram, "glUseProgram");
  L(xGetUniformLocation, "glGetUniformLocation"); L(xUniform1i, "glUniform1i"); L(xUniform1fv, "glUniform1fv");
  L(xUniform2fv, "glUniform2fv"); L(xUniform3fv, "glUniform3fv"); L(xUniform4fv, "glUniform4fv");
  L(xUniformMatrix4fv, "glUniformMatrix4fv"); L(xVertexAttribPointer, "glVertexAttribPointer");
  L(xEnableVertexAttribArray, "glEnableVertexAttribArray"); L(xDisableVertexAttribArray, "glDisableVertexAttribArray");
  L(xActiveTexture, "glActiveTexture"); L(xBindTexture, "glBindTexture"); L(xGetIntegerv, "glGetIntegerv");
#undef L
}

/* ---- string builder ------------------------------------------------------------------------------ */

typedef struct { char *s; size_t n, cap; } Sb;
static void sb_put(Sb *b, const char *s, size_t n) {
  if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->s = realloc(b->s, b->cap); }
  memcpy(b->s + b->n, s, n); b->n += n; b->s[b->n] = 0;
}
static void sb_puts(Sb *b, const char *s) { sb_put(b, s, strlen(s)); }
static void sb_printf(Sb *b, const char *f, ...) {
  char t[1024]; va_list ap; va_start(ap, f); int n = vsnprintf(t, sizeof t, f, ap); va_end(ap);
  sb_put(b, t, (size_t)(n < (int)sizeof t ? n : (int)sizeof t - 1));
}

/* ---- data model ------------------------------------------------------------------------------------ */

enum { T_FLOAT = 1, T_VEC2, T_VEC3, T_VEC4, T_MAT4, T_SAMPLER, T_MAT3, T_MAT2, T_INT };
typedef struct { char name[64]; int type, count; float *val; u32 tex; int unit; int dirty; int used; } Uni;
typedef struct { char name[64]; char sem[32]; int ftype; int loc; } Var; /* entry input/output field */
typedef struct {
  int stage;                 /* 0 vertex, 1 fragment */
  char *glsl;
  Uni uni[64]; int nuni;
  Var in[16]; int nin;
  u32 handle;
  GLuint shader;
} Prog;

#define MAXP 1024
static Prog *progs[MAXP]; static u32 nprogs = 1;

/* CGparameter handle: 0x5000_0000 | prog << 8 | index; vertex inputs use index | 0x80 */
#define PH(p, i) (0x50000000u | ((p) << 8) | (u32)(i))
static Prog *ph_prog(u32 h) { u32 p = (h >> 8) & 0xfffff; if ((h & 0xf0000000u) != 0x50000000u || !p || p >= nprogs) hm_die("bad CGparameter %#x", h); return progs[p]; }
static int ph_idx(u32 h) { return (int)(h & 0xff); }

/* ---- Cg -> GLSL ---------------------------------------------------------------------------------- */

static int type_of(const char *t) {
  if (!strncmp(t, "float4x4", 8) || !strncmp(t, "half4x4", 7)) return T_MAT4;
  if (!strncmp(t, "float3x3", 8) || !strncmp(t, "half3x3", 7)) return T_MAT3;
  if (!strncmp(t, "float2x2", 8)) return T_MAT2;
  if (!strncmp(t, "sampler", 7)) return T_SAMPLER;
  if (!strcmp(t, "int")) return T_INT;
  size_t n = strlen(t);
  if (!strncmp(t, "float", 5) || !strncmp(t, "half", 4) || !strncmp(t, "fixed", 5)) {
    char c = t[n - 1];
    return c == '2' ? T_VEC2 : c == '3' ? T_VEC3 : c == '4' ? T_VEC4 : T_FLOAT;
  }
  return 0;
}
static int ncomp(int t) { return t == T_VEC2 ? 2 : t == T_VEC3 ? 3 : t == T_VEC4 ? 4 : t == T_MAT4 ? 16 : t == T_MAT3 ? 9 : t == T_MAT2 ? 4 : 1; }
static const char *swz(int t) { return t == T_VEC2 ? ".xy" : t == T_VEC3 ? ".xyz" : t == T_VEC4 ? "" : ".x"; }

/* Attribute locations by semantic (NVIDIA aliasing convention). */
static int sem_loc(const char *s) {
  if (!strcasecmp(s, "POSITION") || !strcasecmp(s, "POSITION0")) return 0;
  if (!strncasecmp(s, "BLENDWEIGHT", 11)) return 1;
  if (!strncasecmp(s, "NORMAL", 6)) return 2;
  if (!strcasecmp(s, "COLOR") || !strcasecmp(s, "COLOR0") || !strcasecmp(s, "DIFFUSE")) return 3;
  if (!strcasecmp(s, "COLOR1") || !strcasecmp(s, "SPECULAR")) return 4;
  if (!strncasecmp(s, "TEXCOORD", 8)) return 8 + atoi(s + 8);
  if (!strncasecmp(s, "ATTR", 4)) return atoi(s + 4);
  return 15;
}

/* Remove comments, #line, technique/sampler_state blocks; keep the rest. */
static char *clean(const char *src) {
  Sb b = { 0 };
  const char *p = src;
  while (*p) {
    if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') p++; continue; }
    if (p[0] == '/' && p[1] == '*') { p += 2; while (*p && !(p[0] == '*' && p[1] == '/')) p++; if (*p) p += 2; continue; }
    if ((p == src || p[-1] == '\n') && !strncmp(p, "#line", 5)) { while (*p && *p != '\n') p++; continue; }
    if ((p == src || !isalnum((u8)p[-1])) && (!strncmp(p, "technique", 9) || !strncmp(p, "sampler_state", 13))
        && !isalnum((u8)p[p[0] == 't' ? 9 : 13])) {
      int tech = p[0] == 't';
      const char *q = strchr(p, '{');
      if (!q) break;
      int d = 0;
      for (; *q; q++) { if (*q == '{') d++; else if (*q == '}' && --d == 0) { q++; break; } }
      p = q;
      if (!tech) { while (*p && *p != ';') p++; sb_puts(&b, ""); }
      continue;
    }
    sb_put(&b, p, 1);
    p++;
  }
  return b.s ? b.s : strdup("");
}

/* Strip ": SEMANTIC" / ": register(...)" annotations and number suffixes; return new text. */
static char *strip_sem_and_suffix(const char *s) {
  Sb b = { 0 };
  for (const char *p = s; *p;) {
    if (*p == ':' && p[1] != ':' ) {
      const char *q = p + 1; while (*q == ' ' || *q == '\t') q++;
      if (isalpha((u8)*q) || *q == '_') {
        const char *e = q; while (isalnum((u8)*e) || *e == '_') e++;
        if (*e == '(') { int d = 0; for (; *e; e++) { if (*e == '(') d++; else if (*e == ')' && --d == 0) { e++; break; } } }
        const char *r = e; while (*r == ' ' || *r == '\t' || *r == '\r') r++;
        if (*r == ';' || *r == ',' || *r == ')' || *r == '{' || *r == '\n' || *r == '=') { p = e; continue; }
      }
    }
    if (isdigit((u8)*p) && (p == s || !(isalnum((u8)p[-1]) || p[-1] == '_'))) {
      const char *e = p; while (isdigit((u8)*e) || *e == '.') e++;
      if ((*e == 'e' || *e == 'E') && (isdigit((u8)e[1]) || e[1] == '-' || e[1] == '+')) { e += 2; while (isdigit((u8)*e)) e++; }
      int dot = memchr(p, '.', (size_t)(e - p)) != NULL;
      sb_put(&b, p, (size_t)(e - p));
      if ((*e == 'f' || *e == 'F' || *e == 'h' || *e == 'H') && !isalnum((u8)e[1])) { if (!dot) sb_puts(&b, ".0"); e++; }
      p = e;
      continue;
    }
    sb_put(&b, p, 1); p++;
  }
  return b.s ? b.s : strdup("");
}

/* Cg converts bool to float implicitly, GLSL ES does not: in `float x = <comparison>;` (also half/fixed,
 * which are macros for float) wrap the initializer as float(...). Takes ownership of `s`. */
static char *fix_bool_init(char *s) {
  Sb b = { 0 };
  const char *p = s;
  while (*p) {
    const char *q = p;
    int kw = 0;
    if ((q == s || !(isalnum((u8)q[-1]) || q[-1] == '_'))) {
      if (!strncmp(q, "float", 5) && !isalnum((u8)q[5]) && q[5] != '_') kw = 5;
      else if (!strncmp(q, "half", 4) && !isalnum((u8)q[4]) && q[4] != '_') kw = 4;
      else if (!strncmp(q, "fixed", 5) && !isalnum((u8)q[5]) && q[5] != '_') kw = 5;
    }
    if (!kw) { sb_put(&b, p, 1); p++; continue; }
    /* <type> <ident> = <init>; */
    const char *r = q + kw;
    while (*r == ' ' || *r == '\t') r++;
    const char *id = r;
    while (isalnum((u8)*r) || *r == '_') r++;
    const char *after_id = r;
    while (*r == ' ' || *r == '\t') r++;
    if (r == id || after_id == id || *r != '=' || r[1] == '=') { sb_put(&b, p, 1); p++; continue; }
    const char *init = r + 1, *e = init;
    int depth = 0, cmp = 0;
    for (; *e && !(*e == ';' && depth == 0); e++) {
      if (*e == '(') depth++;
      else if (*e == ')') depth--;
      else if (depth == 0 && ((*e == '=' && e[1] == '=') || (*e == '!' && e[1] == '=') || *e == '<' || *e == '>')) cmp = 1;
    }
    if (!cmp || *e != ';') { sb_put(&b, p, 1); p++; continue; }
    sb_put(&b, q, (size_t)(init - q));
    sb_puts(&b, " float(");
    sb_put(&b, init, (size_t)(e - init));
    sb_puts(&b, ")");
    p = e; /* the ';' is copied by the main loop */
  }
  free(s);
  return b.s ? b.s : strdup("");
}

/* Cg widens scalars on swizzle assignment (`c.rgb = w;`), GLSL ES does not: wrap the right side of a plain `=`
 * to a 2-4 component swizzle as vecN(...) (a scalar replicates, a vector of >= N components is truncated). */
static int is_swizzle(const char *p, int n) {
  for (int i = 0; i < n; i++) if (!strchr("xyzwrgbastpq", p[i])) return 0;
  return !(isalnum((u8)p[n]) || p[n] == '_');
}
static char *fix_swizzle_assign(char *s) {
  Sb b = { 0 };
  const char *p = s;
  while (*p) {
    int n = 0;
    if (*p == '.' && p > s && (isalnum((u8)p[-1]) || p[-1] == '_' || p[-1] == ']' || p[-1] == ')')) {
      for (int k = 4; k >= 2; k--) if (is_swizzle(p + 1, k)) { n = k; break; }
    }
    if (!n) { sb_put(&b, p, 1); p++; continue; }
    const char *r = p + 1 + n;
    while (*r == ' ' || *r == '\t') r++;
    if (*r != '=' || r[1] == '=') { sb_put(&b, p, 1); p++; continue; }
    const char *init = r + 1, *e = init;
    int depth = 0;
    for (; *e && !(*e == ';' && depth == 0); e++) { if (*e == '(') depth++; else if (*e == ')') depth--; }
    if (*e != ';') { sb_put(&b, p, 1); p++; continue; }
    sb_put(&b, p, (size_t)(init - p));
    sb_printf(&b, " vec%d(", n);
    sb_put(&b, init, (size_t)(e - init));
    sb_puts(&b, ")");
    p = e;
  }
  free(s);
  return b.s ? b.s : strdup("");
}

typedef struct { const char *start, *end; char name[64]; int is_func, is_struct, is_global; } Item;

/* Split cleaned source into top-level items ending at ';' (depth 0) or a closing '}' of a body. */
static int items_of(const char *s, Item *it, int max) {
  int n = 0; const char *p = s;
  while (*p && n < max) {
    while (isspace((u8)*p)) p++;
    if (!*p) break;
    if (*p == '#') { const char *e = strchr(p, '\n'); it[n] = (Item){ p, e ? e + 1 : p + strlen(p), "", 0, 0, 0 }; n++; p = e ? e + 1 : p + strlen(p); continue; }
    const char *st = p; int d = 0, paren = 0;
    for (; *p; p++) {
      if (*p == '(') paren++; else if (*p == ')') paren--;
      else if (*p == '{') d++;
      else if (*p == '}') { if (--d == 0) { p++; while (isspace((u8)*p)) p++; if (*p == ';') p++; break; } }
      else if (*p == ';' && d == 0 && paren == 0) { p++; break; }
    }
    Item x = { st, p, "", 0, 0, 0 };
    const char *brace = memchr(st, '{', (size_t)(p - st)), *par = memchr(st, '(', (size_t)(p - st));
    if (!strncmp(st, "struct", 6)) {
      x.is_struct = 1; sscanf(st + 6, " %63[A-Za-z0-9_]", x.name);
    } else if (brace && par && par < brace) {
      x.is_func = 1;
      const char *e = par; while (e > st && isspace((u8)e[-1])) e--;
      const char *b0 = e; while (b0 > st && (isalnum((u8)b0[-1]) || b0[-1] == '_')) b0--;
      snprintf(x.name, sizeof x.name, "%.*s", (int)(e - b0), b0);
    } else x.is_global = 1;
    it[n++] = x;
  }
  return n;
}

static const char *PRELUDE =
  "#define float2 vec2\n#define float3 vec3\n#define float4 vec4\n"
  "#define half float\n#define half2 vec2\n#define half3 vec3\n#define half4 vec4\n"
  "#define fixed float\n#define fixed2 vec2\n#define fixed3 vec3\n#define fixed4 vec4\n"
  "#define float2x2 mat2\n#define float3x3 mat3\n#define float4x4 mat4\n"
  "#define int2 ivec2\n#define int3 ivec3\n#define int4 ivec4\n#define bool2 bvec2\n#define bool3 bvec3\n#define bool4 bvec4\n"
  "#define tex2D texture2D\n#define texCUBE textureCube\n#define frac fract\n#define lerp(a,b,t) mix(a,b,t)\n"
  "#define saturate(x) clamp(x, 0.0, 1.0)\n#define mul(a,b) ((a)*(b))\n#define rsqrt inversesqrt\n"
  "#define fmod mod\n#define ddx dFdx\n#define ddy dFdy\n";

/* Find "struct NAME" fields with semantics. */
static int struct_fields(Item *it, int n, const char *sname, Var *out, int max) {
  for (int i = 0; i < n; i++) {
    if (!it[i].is_struct || strcmp(it[i].name, sname)) continue;
    const char *p = memchr(it[i].start, '{', (size_t)(it[i].end - it[i].start)) + 1;
    int k = 0;
    while (p < it[i].end && k < max) {
      char ty[32], nm[64], sem[32] = "";
      int used = 0;
      while (p < it[i].end && isspace((u8)*p)) p++;
      if (*p == '}') break;
      if (sscanf(p, "%31s %63[A-Za-z0-9_] : %31[A-Za-z0-9_]%n", ty, nm, sem, &used) >= 2) {
        out[k].ftype = type_of(ty);
        snprintf(out[k].name, 64, "%s", nm);
        snprintf(out[k].sem, 32, "%s", sem);
        k++;
      }
      const char *e = memchr(p, ';', (size_t)(it[i].end - p));
      if (!e) break;
      p = e + 1;
    }
    return k;
  }
  return -1;
}

static int reachable(Item *it, int n, const char *entry, char *keep) {
  /* mark entry, then any function whose name appears in a kept function body; iterate */
  for (int i = 0; i < n; i++) keep[i] = it[i].is_func && !strcmp(it[i].name, entry);
  int changed = 1, found = 0;
  for (int i = 0; i < n; i++) found |= keep[i];
  while (changed) {
    changed = 0;
    for (int i = 0; i < n; i++) {
      if (!it[i].is_func || keep[i]) continue;
      size_t ln = strlen(it[i].name);
      for (int j = 0; j < n && !keep[i]; j++) {
        if (!keep[j]) continue;
        for (const char *q = it[j].start; q + ln <= it[j].end; q++)
          if (!memcmp(q, it[i].name, ln) && !(isalnum((u8)q[-1]) || q[-1] == '_') && !(isalnum((u8)q[ln]) || q[ln] == '_')) { keep[i] = 1; changed = 1; break; }
      }
    }
  }
  return found;
}

static Prog *translate(const char *src, const char *entry, int stage) {
  Prog *pr = calloc(1, sizeof *pr);
  pr->stage = stage;
  char *c1 = clean(src);
  Item it[512];
  int n = items_of(c1, it, 512);
  char keep[512];
  if (!reachable(it, n, entry, keep)) hm_die("Cg: entry %s not found", entry);

  /* entry signature */
  Item *e = NULL;
  for (int i = 0; i < n; i++) if (keep[i] && it[i].is_func && !strcmp(it[i].name, entry)) e = &it[i];
  char rtype[64] = "", rsem[32] = "", ptype[64] = "", pname[64] = "";
  sscanf(e->start, "%63s", rtype);
  const char *par = strchr(e->start, '('), *cpar = strchr(par, ')');
  { const char *q = cpar + 1; while (isspace((u8)*q)) q++; if (*q == ':') sscanf(q + 1, " %31[A-Za-z0-9_]", rsem); }
  char params[512]; snprintf(params, sizeof params, "%.*s", (int)(cpar - par - 1), par + 1);
  /* support exactly one struct-typed input parameter (all game shaders) */
  if (sscanf(params, " %63s %63[A-Za-z0-9_]", ptype, pname) < 2 && params[strspn(params, " \t\n")]) hm_die("Cg: unsupported entry params '%s'", params);

  Var ins[16], outs[16];
  int nin = ptype[0] ? struct_fields(it, n, ptype, ins, 16) : 0;
  int nout = struct_fields(it, n, rtype, outs, 16);
  if (nin < 0) hm_die("Cg: entry input type %s is not a struct", ptype);

  Sb b = { 0 };
  sb_puts(&b, "#ifdef GL_ES\nprecision highp float;\n#endif\n");
  sb_puts(&b, PRELUDE);
  for (int i = 0; i < n; i++) {
    if (it[i].is_func && !keep[i]) continue;
    char *chunk = strndup(it[i].start, (size_t)(it[i].end - it[i].start));
    if (it[i].is_global && chunk[0] != '#') {
      char ty[32], nm[64]; int cnt = 1;
      const char *q = chunk;
      int is_static = !strncmp(q, "static", 6) || !strncmp(q, "const", 5);
      if (!is_static && !strncmp(q, "uniform", 7)) q += 7;
      if (!is_static && sscanf(q, " %31s %63[A-Za-z0-9_]", ty, nm) == 2 && type_of(ty)) {
        const char *br = strchr(q, '[');
        if (br && br < strchr(q, ';')) cnt = atoi(br + 1);
        if (pr->nuni < 64) {
          Uni *u = &pr->uni[pr->nuni++];
          snprintf(u->name, 64, "%s", nm); u->type = type_of(ty); u->count = cnt ? cnt : 1;
          u->val = calloc((size_t)(ncomp(u->type) * u->count), sizeof(float));
          u->unit = -1;
        }
        char *s2 = strip_sem_and_suffix(q);
        /* drop initializers on uniforms: GLSL 1.20 allows them but ES does not */
        char *eq = strchr(s2, '='); if (eq) { *eq = ';'; eq[1] = 0; }
        sb_printf(&b, "uniform %s\n", s2);
        free(s2); free(chunk);
        continue;
      }
      if (!strncmp(q, "static", 6)) { char *s2 = strip_sem_and_suffix(q + 6); sb_printf(&b, "%s\n", s2); free(s2); free(chunk); continue; }
    }
    char *s2 = fix_swizzle_assign(fix_bool_init(strip_sem_and_suffix(chunk)));
    /* Cg 'in'/'out'/'uniform' qualifiers on function parameters are fine in GLSL except 'uniform' */
    sb_printf(&b, "%s\n", s2);
    free(s2); free(chunk);
  }
  /* A uniform belongs to this stage only if the stage's reachable code reads it. Both stages
   * declare every global, and the linked GLSL program has one uniform per name, so uploading the
   * other stage's (unset) copy would overwrite the real value. */
  for (int u = 0; u < pr->nuni; u++) {
    const char *nm = pr->uni[u].name; size_t ln = strlen(nm);
    for (int i = 0; i < n && !pr->uni[u].used; i++) {
      if (!it[i].is_func || !keep[i]) continue;
      for (const char *q = it[i].start; q + ln <= it[i].end; q++)
        if (!memcmp(q, nm, ln) && !(isalnum((u8)q[-1]) || q[-1] == '_') && !(isalnum((u8)q[ln]) || q[ln] == '_')) { pr->uni[u].used = 1; break; }
    }
  }
  /* samplers get texture units in declaration order */
  int unit = 0;
  for (int i = 0; i < pr->nuni; i++) if (pr->uni[i].type == T_SAMPLER) pr->uni[i].unit = unit++;

  if (stage == 0) {
    for (int i = 0; i < nin; i++) { sb_printf(&b, "attribute vec4 a_%s;\n", ins[i].sem); pr->in[pr->nin] = ins[i]; pr->in[pr->nin].loc = sem_loc(ins[i].sem); pr->nin++; }
    for (int i = 0; i < nout; i++) if (strncasecmp(outs[i].sem, "POSITION", 8)) sb_printf(&b, "varying vec4 v_%s;\n", outs[i].sem);
    sb_puts(&b, "void main() {\n");
    if (ptype[0]) { sb_printf(&b, "  %s IN_;\n", ptype); for (int i = 0; i < nin; i++) sb_printf(&b, "  IN_.%s = a_%s%s;\n", ins[i].name, ins[i].sem, swz(ins[i].ftype)); }
    if (nout >= 0) {
      sb_printf(&b, "  %s o_ = %s(%s);\n", rtype, entry, ptype[0] ? "IN_" : "");
      for (int i = 0; i < nout; i++) {
        if (!strncasecmp(outs[i].sem, "POSITION", 8)) sb_printf(&b, "  gl_Position = o_.%s;\n", outs[i].name);
        else { int k = ncomp(outs[i].ftype); sb_printf(&b, "  v_%s = vec4(o_.%s%s);\n", outs[i].sem, outs[i].name, k == 4 ? "" : k == 3 ? ", 1.0" : k == 2 ? ", 0.0, 1.0" : ", 0.0, 0.0, 1.0"); }
      }
    } else sb_printf(&b, "  gl_Position = %s(%s);\n", entry, ptype[0] ? "IN_" : "");
    sb_puts(&b, "}\n");
  } else {
    for (int i = 0; i < nin; i++) sb_printf(&b, "varying vec4 v_%s;\n", ins[i].sem);
    sb_puts(&b, "void main() {\n");
    if (ptype[0]) { sb_printf(&b, "  %s IN_;\n", ptype); for (int i = 0; i < nin; i++) sb_printf(&b, "  IN_.%s = v_%s%s;\n", ins[i].name, ins[i].sem, swz(ins[i].ftype)); }
    if (nout >= 0) {
      sb_printf(&b, "  %s o_ = %s(%s);\n", rtype, entry, ptype[0] ? "IN_" : "");
      for (int i = 0; i < nout; i++) if (!strncasecmp(outs[i].sem, "COLOR", 5)) sb_printf(&b, "  gl_FragColor = vec4(o_.%s);\n", outs[i].name);
    } else sb_printf(&b, "  gl_FragColor = vec4(%s(%s));\n", entry, ptype[0] ? "IN_" : "");
    if (getenv("HM_CG_DEBUG")) sb_puts(&b, "  gl_FragColor = vec4(1.0, 0.0, 1.0, 1.0);\n");
    sb_puts(&b, "}\n");
    (void)rsem;
  }
  free(c1);
  pr->glsl = b.s;
  return pr;
}

/* ---- GL objects -------------------------------------------------------------------------------- */

static GLuint compile(Prog *p) {
  if (p->shader) return p->shader;
  gl_load();
  Sb s = { 0 };
  extern int hm_gles;
  sb_puts(&s, hm_gles ? "#version 100\n" : "#version 120\n");
  sb_puts(&s, p->glsl);
  GLuint sh = xCreateShader(p->stage ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
  const char *src = s.s;
  xShaderSource(sh, 1, &src, NULL);
  xCompileShader(sh);
  GLint ok = 0; xGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[4096]; xGetShaderInfoLog(sh, sizeof log, NULL, log);
    fprintf(stderr, "hm: Cg->GLSL compile failed:\n%s\n----\n%s\n", log, s.s);
    FILE *f = fopen("/tmp/hm_glsl_fail.txt", "w");
    if (f) { fprintf(f, "%s\n----\n%s\n", log, s.s); fclose(f); }
    hm_die("shader compile failed");
  }
  free(s.s);
  p->shader = sh;
  return sh;
}

typedef struct { u32 vp, fp; GLuint prog; GLint loc[2][64]; } Link;
static Link links[512]; static int nlinks;

static Link *link_pair(u32 vp, u32 fp) {
  for (int i = 0; i < nlinks; i++) if (links[i].vp == vp && links[i].fp == fp) return &links[i];
  if (nlinks == 512) hm_die("too many Cg program pairs");
  Prog *v = progs[vp], *f = progs[fp];
  GLuint pg = xCreateProgram();
  xAttachShader(pg, compile(v));
  xAttachShader(pg, compile(f));
  for (int i = 0; i < v->nin; i++) { char a[48]; snprintf(a, sizeof a, "a_%s", v->in[i].sem); xBindAttribLocation(pg, (GLuint)v->in[i].loc, a); }
  xLinkProgram(pg);
  GLint ok = 0; xGetProgramiv(pg, GL_LINK_STATUS, &ok);
  if (!ok) { char log[4096]; xGetProgramInfoLog(pg, sizeof log, NULL, log); hm_die("Cg program link failed: %s", log); }
  Link *l = &links[nlinks++];
  l->vp = vp; l->fp = fp; l->prog = pg;
  for (int s = 0; s < 2; s++) {
    Prog *p = s ? f : v;
    for (int i = 0; i < p->nuni; i++) l->loc[s][i] = xGetUniformLocation(pg, p->uni[i].name);
  }
  return l;
}

/* ---- bound state + draw hook ---------------------------------------------------------------------- */

static u32 bound[2];        /* program per stage */
static int enabled[2];      /* profile enabled per stage */
static GLuint cur_prog;

u32 hm_draws_cg, hm_draws_ff;
void hm_cg_predraw(void) {
  if (enabled[0] && enabled[1] && bound[0] && bound[1]) hm_draws_cg++; else hm_draws_ff++;
  if (!(enabled[0] && enabled[1] && bound[0] && bound[1])) {
    if (cur_prog) { xUseProgram(0); cur_prog = 0; }
    return;
  }
  Link *l = link_pair(bound[0], bound[1]);
  if (cur_prog != l->prog) { xUseProgram(l->prog); cur_prog = l->prog; }
  for (int s = 0; s < 2; s++) {
    Prog *p = progs[bound[s]];
    for (int i = 0; i < p->nuni; i++) {
      Uni *u = &p->uni[i];
      GLint loc = l->loc[s][i];
      if (loc < 0 || !u->used) continue;
      switch (u->type) {
      case T_FLOAT: xUniform1fv(loc, u->count, u->val); break;
      case T_VEC2: xUniform2fv(loc, u->count, u->val); break;
      case T_VEC3: xUniform3fv(loc, u->count, u->val); break;
      case T_VEC4: xUniform4fv(loc, u->count, u->val); break;
      case T_MAT4: xUniformMatrix4fv(loc, u->count, GL_FALSE, u->val); break;
      case T_SAMPLER:
        xUniform1i(loc, u->unit);
        if (u->tex) {
          extern void hm_es_apply_sampler(int unit);
          xActiveTexture(GL_TEXTURE0 + (GLenum)u->unit); xBindTexture(GL_TEXTURE_2D, u->tex);
          hm_es_apply_sampler(u->unit);
        }
        break;
      default: break;
      }
    }
  }
  xActiveTexture(GL_TEXTURE0);

  /* HM_CG_DEBUG: dump uniforms + relevant GL state for a few draws */
  static int dbg = -1; static u32 ndraw;
  if (dbg < 0) dbg = getenv("HM_CG_DEBUG") != NULL;
  ndraw++;
  static int dseq = -1;
  if (dseq < 0) dseq = getenv("HM_CG_DEBUG_SEQ") != NULL;
  if (dseq && ndraw >= 6000 && ndraw < 6040) {
    GLint vp[4], fb = 0;
    xGetIntegerv(GL_VIEWPORT, vp); xGetIntegerv(0x8CA6, &fb);
    static void (*rpx)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
    if (!rpx) rpx = SDL_GL_GetProcAddress("glReadPixels");
    u8 c[4] = { 0 };
    rpx(vp[0] + vp[2] / 2, vp[1] + vp[3] / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
    GLint bsr = 0, bdr = 0, bsa = 0, bda = 0, msk[4] = { 0 };
    xGetIntegerv(GL_BLEND_SRC_RGB, &bsr); xGetIntegerv(GL_BLEND_DST_RGB, &bdr);
    xGetIntegerv(GL_BLEND_SRC_ALPHA, &bsa); xGetIntegerv(GL_BLEND_DST_ALPHA, &bda);
    xGetIntegerv(GL_COLOR_WRITEMASK, msk);
    static GLboolean (*isen2)(GLenum);
    if (!isen2) isen2 = SDL_GL_GetProcAddress("glIsEnabled");
    fprintf(stderr, "cgseq %u: fbo %d vp %dx%d center rgba(%u,%u,%u,%u) blend %d %#x/%#x a %#x/%#x mask %d%d%d%d prog %u/%u", ndraw, fb, vp[2], vp[3],
            c[0], c[1], c[2], c[3], isen2(GL_BLEND), bsr, bdr, bsa, bda, msk[0], msk[1], msk[2], msk[3], bound[0], bound[1]);
    for (int s = 0; s < 2; s++) {
      Prog *p = progs[bound[s]];
      for (int i = 0; i < p->nuni; i++) {
        Uni *u = &p->uni[i];
        if (!u->used) continue;
        if (u->type == T_SAMPLER) fprintf(stderr, " %s=tex%u", u->name, u->tex);
        else if (u->type == T_MAT4) fprintf(stderr, " %s=[%g %g .. %g %g]", u->name, u->val[0], u->val[5], u->val[12], u->val[13]);
        else { fprintf(stderr, " %s%s=(", s ? "fp." : "vp.", u->name); for (int k = 0; k < ncomp(u->type); k++) fprintf(stderr, "%s%g", k ? "," : "", u->val[k]); fputc(')', stderr); }
      }
    }
    fputc('\n', stderr);
    static u32 shown[64]; static int nshown;
    int seen = 0;
    for (int k = 0; k < nshown; k++) if (shown[k] == (bound[0] << 16 | bound[1])) seen = 1;
    if (!seen && nshown < 64) {
      shown[nshown++] = bound[0] << 16 | bound[1];
      for (int s = 0; s < 2; s++) {
        const char *g = progs[bound[s]]->glsl; size_t gl = strlen(g);
        fprintf(stderr, "---- %s %u glsl tail:\n%s\n----\n", s ? "fp" : "vp", bound[s], gl > 900 ? g + gl - 900 : g);
      }
    }
    if (fb == 0) {
      GLint sc[4] = { 0 }, db = 0;
      xGetIntegerv(GL_SCISSOR_BOX, sc); xGetIntegerv(GL_DRAW_BUFFER, &db);
      fprintf(stderr, "  screen pass state: scissor %d box %d,%d %dx%d drawbuf %#x depth %d stencil %d cull %d alphatest %d\n",
              isen2(GL_SCISSOR_TEST), sc[0], sc[1], sc[2], sc[3], db, isen2(GL_DEPTH_TEST), isen2(GL_STENCIL_TEST),
              isen2(GL_CULL_FACE), isen2(GL_ALPHA_TEST));
      Prog *v = progs[bound[0]];
      for (int i = 0; i < v->nuni; i++)
        if (v->uni[i].type == T_MAT4 && v->uni[i].used) {
          float *m = v->uni[i].val;
          fprintf(stderr, "  %s:", v->uni[i].name);
          for (int k = 0; k < 16; k++) fprintf(stderr, " %g", m[k]);
          fputc('\n', stderr);
        }
      static GLint (*gvai)(GLuint, GLenum, GLint *);
      if (!gvai) gvai = SDL_GL_GetProcAddress("glGetVertexAttribiv");
      for (GLuint a = 0; a < 10; a++) {
        GLint en = 0, buf = 0, sz = 0, st = 0;
        ((void (*)(GLuint, GLenum, GLint *))gvai)(a, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &en);
        if (!en) continue;
        ((void (*)(GLuint, GLenum, GLint *))gvai)(a, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buf);
        ((void (*)(GLuint, GLenum, GLint *))gvai)(a, GL_VERTEX_ATTRIB_ARRAY_SIZE, &sz);
        ((void (*)(GLuint, GLenum, GLint *))gvai)(a, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &st);
        fprintf(stderr, "  attrib %u enabled buf %d size %d stride %d\n", a, buf, sz, st);
        if (a == 0 && buf) {
          static void (*gbsd)(GLenum, GLintptr, GLsizeiptr, void *);
          static void (*bb)(GLenum, GLuint);
          if (!gbsd) { gbsd = SDL_GL_GetProcAddress("glGetBufferSubData"); bb = SDL_GL_GetProcAddress("glBindBuffer"); }
          GLint prev = 0; xGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev);
          void *off = NULL;
          ((void (*)(GLuint, GLenum, void **))SDL_GL_GetProcAddress("glGetVertexAttribPointerv"))(a, GL_VERTEX_ATTRIB_ARRAY_POINTER, &off);
          float v[16] = { 0 };
          bb(GL_ARRAY_BUFFER, (GLuint)buf);
          gbsd(GL_ARRAY_BUFFER, (GLintptr)off, sizeof v, v);
          bb(GL_ARRAY_BUFFER, (GLuint)prev);
          fprintf(stderr, "  vbo %d at offset %p:", buf, off);
          for (int k = 0; k < 16; k++) fprintf(stderr, " %g", v[k]);
          fputc('\n', stderr);
          GLint ebo = 0, esz = 0;
          xGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &ebo);
          if (ebo) {
            u16 ix[8] = { 0 };
            static void (*gbp2)(GLenum, GLenum, GLint *);
            if (!gbp2) gbp2 = SDL_GL_GetProcAddress("glGetBufferParameteriv");
            gbsd(GL_ELEMENT_ARRAY_BUFFER, 0, sizeof ix, ix);
            gbp2(GL_ELEMENT_ARRAY_BUFFER, GL_BUFFER_SIZE, &esz);
            fprintf(stderr, "  ebo %d size %d: %u %u %u %u %u %u %u %u\n", ebo, esz, ix[0], ix[1], ix[2], ix[3], ix[4], ix[5], ix[6], ix[7]);
          }
        }
      }
    }
    if (fb == 0) { /* screen pass: inspect the texture it samples */
      Prog *p = progs[bound[1]];
      for (int i = 0; i < p->nuni; i++) {
        Uni *u = &p->uni[i];
        if (u->type != T_SAMPLER || !u->used || !u->tex) continue;
        static void (*gti)(GLenum, GLint, GLenum, GLenum, void *);
        static void (*gtlp)(GLenum, GLint, GLenum, GLint *);
        static void (*gtp)(GLenum, GLenum, GLint *);
        if (!gti) { gti = SDL_GL_GetProcAddress("glGetTexImage"); gtlp = SDL_GL_GetProcAddress("glGetTexLevelParameteriv"); gtp = SDL_GL_GetProcAddress("glGetTexParameteriv"); }
        xActiveTexture(GL_TEXTURE0 + (GLenum)u->unit);
        GLint w = 0, h = 0, minf = 0, sampler = 0;
        gtlp(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w); gtlp(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
        gtp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &minf);
        xGetIntegerv(0x8919 /* SAMPLER_BINDING */, &sampler);
        u32 lit = 0;
        if (w > 0 && h > 0) {
          u8 *px = malloc((size_t)w * h * 4);
          gti(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
          u32 alpha = 0;
          for (long k = 0; k < (long)w * h; k++) { if (px[4 * k] | px[4 * k + 1] | px[4 * k + 2]) lit++; if (px[4 * k + 3]) alpha++; }
          free(px);
          GLint bs = 0, bd = 0, beq = 0;
          xGetIntegerv(GL_BLEND_SRC_RGB, &bs); xGetIntegerv(GL_BLEND_DST_RGB, &bd); xGetIntegerv(GL_BLEND_EQUATION_RGB, &beq);
          fprintf(stderr, "  alpha>0 pixels %u; blend src %#x dst %#x eq %#x\n", alpha, bs, bd, beq);
        }
        xActiveTexture(GL_TEXTURE0);
        fprintf(stderr, "  screen pass samples tex%u: %dx%d min_filter %#x sampler %d lit %u\n", u->tex, w, h, minf, sampler, lit);
        if (sampler) {
          static void (*gsp)(GLuint, GLenum, GLint *);
          if (!gsp) gsp = SDL_GL_GetProcAddress("glGetSamplerParameteriv");
          GLint smin = 0, smag = 0, w1 = 0, maxl = 0;
          gsp((GLuint)sampler, GL_TEXTURE_MIN_FILTER, &smin); gsp((GLuint)sampler, GL_TEXTURE_MAG_FILTER, &smag);
          xActiveTexture(GL_TEXTURE0 + (GLenum)u->unit);
          gtlp(GL_TEXTURE_2D, 1, GL_TEXTURE_WIDTH, &w1); gtp(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &maxl);
          xActiveTexture(GL_TEXTURE0);
          fprintf(stderr, "  sampler %d min %#x mag %#x; texture level-1 width %d max_level %d\n", sampler, smin, smag, w1, maxl);
        }
        fprintf(stderr, "  vp glsl:\n%s\n", progs[bound[0]]->glsl + strlen(progs[bound[0]]->glsl) - 400);
      }
    }
  }
  if (dbg && (ndraw <= 3 || ndraw == 500 || ndraw == 5000)) {
    GLint vp[4], sc[4], fb = 0, cm[4]; GLboolean bl = 0;
    xGetIntegerv(GL_VIEWPORT, vp); xGetIntegerv(GL_SCISSOR_BOX, sc); xGetIntegerv(0x8CA6 /* FRAMEBUFFER_BINDING */, &fb);
    xGetIntegerv(GL_COLOR_WRITEMASK, cm);
    static GLboolean (*isen)(GLenum);
    if (!isen) isen = SDL_GL_GetProcAddress("glIsEnabled");
    fprintf(stderr, "cgdbg draw %u: prog %u/%u vp %d,%d %dx%d scissor(%d) %d,%d %dx%d fbo %d mask %d%d%d%d depth %d stencil %d blend %d cull %d\n",
            ndraw, bound[0], bound[1], vp[0], vp[1], vp[2], vp[3], isen(GL_SCISSOR_TEST), sc[0], sc[1], sc[2], sc[3], fb,
            cm[0], cm[1], cm[2], cm[3], isen(GL_DEPTH_TEST), isen(GL_STENCIL_TEST), isen(GL_BLEND), isen(GL_CULL_FACE));
    (void)bl;
    for (int s = 0; s < 2; s++) {
      Prog *p = progs[bound[s]];
      for (int i = 0; i < p->nuni; i++) {
        Uni *u = &p->uni[i];
        fprintf(stderr, "  %s %s loc %d:", s ? "fp" : "vp", u->name, l->loc[s][i]);
        for (int k = 0; k < ncomp(u->type) && k < 16; k++) fprintf(stderr, " %g", u->val[k]);
        if (u->type == T_SAMPLER) fprintf(stderr, " tex %u unit %d", u->tex, u->unit);
        fputc('\n', stderr);
      }
    }
  }
}

/* HM_CG_DEBUG_SEQ: after draws to the default framebuffer, report the center pixel. */
void hm_cg_postdraw(void) {
  static int on = -1, n;
  if (on < 0) on = getenv("HM_CG_DEBUG_SEQ") != NULL;
  if (!on || n >= 6) return;
  GLint fb = 1, vp[4];
  xGetIntegerv(0x8CA6, &fb);
  if (fb != 0) return;
  xGetIntegerv(GL_VIEWPORT, vp);
  static void (*rpx)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
  if (!rpx) rpx = SDL_GL_GetProcAddress("glReadPixels");
  u8 c[4] = { 0 };
  rpx(vp[0] + vp[2] / 2, vp[1] + vp[3] / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
  static u32 last_draw;
  extern u32 hm_draws_cg;
  if (hm_draws_cg < 400 && hm_draws_cg == last_draw) return;
  last_draw = hm_draws_cg;
  if (hm_draws_cg > 300) {
    n++;
    int w = vp[2], h = vp[3];
    u8 *row = malloc((size_t)w * 4);
    u32 lit = 0, tot = 0;
    for (int y = 0; y < h; y += h / 16 + 1) {
      rpx(0, y, w, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
      for (int x = 0; x < w; x++, tot++) if (row[4 * x] | row[4 * x + 1] | row[4 * x + 2]) lit++;
    }
    free(row);
    fprintf(stderr, "postdraw fbo0: center rgba(%u,%u,%u,%u) lit %u/%u prog %u/%u\n", c[0], c[1], c[2], c[3], lit, tot, bound[0], bound[1]);
  }
}

/* ---- Cg API thunks ------------------------------------------------------------------------------------ */

enum { CG_PROFILE_GLSLV = 7007, CG_PROFILE_GLSLF = 7008, CG_GL_VERTEX = 8, CG_GL_FRAGMENT = 9 };
#define CG_SOURCE 4112
static u32 last_listing;

HM_FN(I_cgCreateContext) { RET32(0x4c000001u); }
HM_FN(I_cgDestroyContext) { RET32(0); }
HM_FN(I_cgSetParameterSettingMode) { RET32(0); }
HM_FN(I_cgGLSetDebugMode) { RET32(0); }
HM_FN(I_cgGetError) { RET32(0); }
HM_FN(I_cgGetErrorString) { static u32 s; if (!s) s = hm_strdup("CG_NO_ERROR"); RET32(s); }
HM_FN(I_cgGetLastListing) { if (!last_listing) last_listing = hm_strdup(""); RET32(last_listing); }
HM_FN(I_cgGLGetLatestProfile) { RET32(ARG(0) == CG_GL_FRAGMENT ? CG_PROFILE_GLSLF : CG_PROFILE_GLSLV); }
HM_FN(I_cgGLIsProfileSupported) { RET32(1); }

static int stage_of(u32 profile) { return profile == CG_PROFILE_GLSLF || profile == 7000 || profile == 6151 || profile == 6145 ? 1 : 0; }

/* cgCreateProgram(ctx, program_type, source, profile, entry, args) */
HM_FN(I_cgCreateProgram) {
  if (ARG(1) != CG_SOURCE) hm_die("cgCreateProgram: only CG_SOURCE supported (got %u)", ARG(1));
  const char *src = ARGP(2), *entry = ARG(4) ? (const char *)ARGP(4) : "main";
  int stage = stage_of(ARG(3));
  if (getenv("HM_CG_DUMP")) fprintf(stderr, "hm: cgCreateProgram %s stage %d (%zu bytes)\n", entry, stage, strlen(src));
  Prog *p = translate(src, entry, stage);
  if (nprogs >= MAXP) hm_die("too many Cg programs");
  p->handle = nprogs;
  progs[nprogs] = p;
  RET32(0x4d000000u | nprogs++);
}
HM_FN(I_cgCreateProgramFromEffect) { hm_die("cgCreateProgramFromEffect: effects not supported"); }
HM_FN(I_cgDestroyProgram) { RET32(0); }
HM_FN(I_cgGLLoadProgram) { RET32(0); }
HM_FN(I_cgGetProgramString) {
  Prog *p = progs[ARG(0) & 0xffffff];
  RET32(hm_strdup(p->glsl));
}
HM_FN(I_cgGLBindProgram) { u32 h = ARG(0) & 0xffffff; bound[progs[h]->stage] = h; RET32(0); }
HM_FN(I_cgGLUnbindProgram) { bound[stage_of(ARG(0))] = 0; RET32(0); }
HM_FN(I_cgGLEnableProfile) { enabled[stage_of(ARG(0))] = 1; RET32(0); }
HM_FN(I_cgGLDisableProfile) { enabled[stage_of(ARG(0))] = 0; RET32(0); }
HM_FN(I_cgUpdateProgramParameters) { RET32(0); }

HM_FN(I_cgGetNamedParameter) {
  u32 h = ARG(0) & 0xffffff;
  Prog *p = progs[h];
  const char *n = ARGP(1);
  for (int i = 0; i < p->nuni; i++) if (!strcmp(p->uni[i].name, n)) RET32(PH(h, i));
  /* vertex inputs: "IN.Vertex" style or field names */
  const char *dot = strrchr(n, '.');
  const char *fld = dot ? dot + 1 : n;
  for (int i = 0; i < p->nin; i++) if (!strcmp(p->in[i].name, fld)) RET32(PH(h, 0x80 | i));
  RET32(0);
}
/* CGresource values: POSITION0 2113, TEXCOORD0 3220.., COLOR0 2107, TEXUNIT0 2048.. */
HM_FN(I_cgGetParameterResource) {
  Prog *p = ph_prog(ARG(0)); int i = ph_idx(ARG(0));
  if (i & 0x80) {
    int loc = p->in[i & 0x7f].loc;
    RET32(loc == 0 ? 2113 : loc == 3 ? 2107 : loc >= 8 ? 3220 + (loc - 8) : 2113);
  }
  RET32(p->uni[i].type == T_SAMPLER ? 2048u + (u32)p->uni[i].unit : 0);
}
HM_FN(I_cgGetParameterResourceIndex) {
  Prog *p = ph_prog(ARG(0)); int i = ph_idx(ARG(0));
  if (i & 0x80) { int loc = p->in[i & 0x7f].loc; RET32(loc >= 8 ? loc - 8 : 0); }
  RET32(p->uni[i].type == T_SAMPLER ? (u32)p->uni[i].unit : 0);
}
HM_FN(I_cgGLGetTextureEnum) { Prog *p = ph_prog(ARG(0)); RET32(GL_TEXTURE0 + (u32)p->uni[ph_idx(ARG(0))].unit); }

static Uni *uni_of(u32 h) { Prog *p = ph_prog(h); int i = ph_idx(h); if (i & 0x80) hm_die("Cg: uniform set on vertex input"); return &p->uni[i]; }
static void setv(u32 h, u32 off, u32 n, const float *v, int per) {
  if (!h) return;
  Uni *u = uni_of(h);
  u32 total = (u32)(ncomp(u->type) * u->count);
  u32 start = off * (u32)ncomp(u->type), cnt = n * (u32)per;
  if (start + cnt > total) cnt = start < total ? total - start : 0;
  memcpy(u->val + start, v, cnt * sizeof(float));
}
HM_FN(I_cgGLSetParameter1f) { float v = ARGF(1); setv(ARG(0), 0, 1, &v, 1); RET32(0); }
HM_FN(I_cgGLSetParameter2fv) { setv(ARG(0), 0, 1, ARGP(1), 2); RET32(0); }
HM_FN(I_cgGLSetParameter3fv) { setv(ARG(0), 0, 1, ARGP(1), 3); RET32(0); }
HM_FN(I_cgGLSetParameter4fv) { setv(ARG(0), 0, 1, ARGP(1), 4); RET32(0); }
HM_FN(I_cgGLSetParameterArray1f) { setv(ARG(0), ARG(1), ARG(2), ARGP(3), 1); RET32(0); }
HM_FN(I_cgGLSetParameterArray2f) { setv(ARG(0), ARG(1), ARG(2), ARGP(3), 2); RET32(0); }
HM_FN(I_cgGLSetParameterArray3f) { setv(ARG(0), ARG(1), ARG(2), ARGP(3), 3); RET32(0); }
HM_FN(I_cgGLSetParameterArray4f) { setv(ARG(0), ARG(1), ARG(2), ARGP(3), 4); RET32(0); }
HM_FN(I_cgGLSetMatrixParameterfc) { setv(ARG(0), 0, 1, ARGP(1), 16); RET32(0); }
HM_FN(I_cgGLSetMatrixParameterArrayfc) { setv(ARG(0), ARG(1), ARG(2), ARGP(3), 16); RET32(0); }
HM_FN(I_cgGLSetTextureParameter) { if (ARG(0)) uni_of(ARG(0))->tex = ARG(1); RET32(0); }
HM_FN(I_cgGLEnableTextureParameter) { RET32(0); }
HM_FN(I_cgGLDisableTextureParameter) { RET32(0); }

/* vertex streams: cgGLSetParameterPointer(param, fsize, type, stride, pointer) */
HM_FN(I_cgGLSetParameterPointer) {
  gl_load();
  Prog *p = ph_prog(ARG(0)); int i = ph_idx(ARG(0));
  if (!(i & 0x80)) hm_die("Cg: pointer set on a uniform");
  GLenum ty = ARG(2);
  static int dptr = -1, nptr;
  if (dptr < 0) dptr = getenv("HM_CG_DEBUG_PTR") != NULL;
  static u32 seenptr[256];
  u32 key = p->handle << 8 | (u32)(i & 0x7f) << 1 | 1;
  int dup = 0;
  for (int k = 0; k < nptr && k < 256; k++) if (seenptr[k] == key) dup = 1;
  if (dptr && !dup && nptr < 256 && (seenptr[nptr++] = key))
    fprintf(stderr, "cgptr prog %u %s (%s) loc %d size %#x type %#x stride %u ptr %#x\n", p->handle, p->in[i & 0x7f].name,
            p->in[i & 0x7f].sem, p->in[i & 0x7f].loc, ARG(1), ty, ARG(3), ARG(4));
  xVertexAttribPointer((GLuint)p->in[i & 0x7f].loc, (GLint)ARG(1), ty, ty == GL_UNSIGNED_BYTE, (GLsizei)ARG(3), ARGP(4));
  RET32(0);
}
HM_FN(I_cgGLEnableClientState) { gl_load(); Prog *p = ph_prog(ARG(0)); int i = ph_idx(ARG(0)); if (i & 0x80) xEnableVertexAttribArray((GLuint)p->in[i & 0x7f].loc); RET32(0); }
HM_FN(I_cgGLDisableClientState) { gl_load(); Prog *p = ph_prog(ARG(0)); int i = ph_idx(ARG(0)); if (i & 0x80) xDisableVertexAttribArray((GLuint)p->in[i & 0x7f].loc); RET32(0); }
