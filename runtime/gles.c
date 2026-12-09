/* GLES 2 versions of the desktop GL calls the game makes (es:custom in gl.spec).
 * hm_gles is set when the context is GLES 2 (always on aarch64, HM_GLES=1 on PC). */
#define _GNU_SOURCE
#include "rt.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_opengles2.h>
#include <stdlib.h>
#include <string.h>

int hm_gles;

void hm_cg_predraw(void);
void hm_cg_postdraw(void);

#define F(var, name) static void *var; if (!var) { var = SDL_GL_GetProcAddress(name); if (!var) hm_die("GLES: %s missing", name); }

/* ---- enables / hints / pixel store ------------------------------------------------------------- */

static int es_cap(u32 c) {
  switch (c) {
  case GL_BLEND: case GL_CULL_FACE: case GL_DEPTH_TEST: case GL_DITHER: case GL_POLYGON_OFFSET_FILL:
  case GL_SAMPLE_ALPHA_TO_COVERAGE: case GL_SAMPLE_COVERAGE: case GL_SCISSOR_TEST: case GL_STENCIL_TEST: return 1;
  }
  return 0;
}
u32 hm_es_glEnable(u32 esp) { F(f, "glEnable"); if (es_cap(ARG(0))) ((void (*)(GLenum))f)(ARG(0)); return 0; }
u32 hm_es_glDisable(u32 esp) { F(f, "glDisable"); if (es_cap(ARG(0))) ((void (*)(GLenum))f)(ARG(0)); return 0; }
u32 hm_es_glHint(u32 esp) { F(f, "glHint"); if (ARG(0) == GL_GENERATE_MIPMAP_HINT) ((void (*)(GLenum, GLenum))f)(ARG(0), ARG(1)); return 0; }
u32 hm_es_glPixelStorei(u32 esp) {
  F(f, "glPixelStorei");
  if (ARG(0) == GL_PACK_ALIGNMENT || ARG(0) == GL_UNPACK_ALIGNMENT) ((void (*)(GLenum, GLint))f)(ARG(0), (GLint)ARG(1));
  return 0;
}
u32 hm_es_glClearDepth(u32 esp) { F(f, "glClearDepthf"); ((void (*)(GLfloat))f)((GLfloat)ARGD(0)); return 0; }

/* ---- draws ----------------------------------------------------------------------------------------- */

/* glDrawRangeElements(mode, start, end, count, type, indices) -> glDrawElements */
u32 hm_es_glDrawRangeElements(u32 esp) {
  F(f, "glDrawElements");
  hm_cg_predraw();
  ((void (*)(GLenum, GLsizei, GLenum, const void *))f)(ARG(0), (GLsizei)ARG(3), ARG(4), ARGP(5));
  hm_cg_postdraw();
  return 0;
}

/* ---- pixel buffer objects (no PBOs in ES 2): contents live in guest memory --------------------------
 * The game fills an unpack PBO (map or BufferData) and then uploads textures with a NULL/offset
 * pointer. Binds, data and maps of PIXEL_PACK/UNPACK never reach GL; uploads read from guest memory. */
#define PBO_PACK 0x88EB
#define PBO_UNPACK 0x88EC
#define MAXBUF 65536
static u32 pbo_mem[MAXBUF], pbo_size[MAXBUF];
static u32 pbo_bound[2]; /* [0] pack, [1] unpack */
static int is_pbo(u32 target) { return target == PBO_PACK || target == PBO_UNPACK; }

u32 hm_es_glBindBuffer(u32 esp) {
  if (is_pbo(ARG(0))) { pbo_bound[ARG(0) == PBO_UNPACK] = ARG(1); return 0; }
  F(f, "glBindBuffer");
  ((void (*)(GLenum, GLuint))f)(ARG(0), ARG(1));
  return 0;
}
u32 hm_es_glBufferData(u32 esp) {
  u32 t = ARG(0), size = ARG(1);
  if (is_pbo(t)) {
    u32 id = pbo_bound[t == PBO_UNPACK];
    if (!id || id >= MAXBUF) return 0;
    if (pbo_size[id] < size) { if (pbo_mem[id]) hm_free(pbo_mem[id]); pbo_mem[id] = hm_malloc(size); pbo_size[id] = size; }
    if (ARG(2)) memcpy(G(pbo_mem[id]), ARGP(2), size);
    return 0;
  }
  extern void hm_gl_forget_target(u32 target);
  hm_gl_forget_target(t);   /* new storage ends a mapping of the old one */
  F(f, "glBufferData");
  ((void (*)(GLenum, GLsizeiptr, const void *, GLenum))f)(t, (GLsizeiptr)(s32)size, ARGP(2), ARG(3));
  return 0;
}
u32 hm_es_glBufferSubData(u32 esp) {
  u32 t = ARG(0);
  if (is_pbo(t)) {
    u32 id = pbo_bound[t == PBO_UNPACK];
    if (id && id < MAXBUF && pbo_mem[id] && ARG(1) + ARG(2) <= pbo_size[id]) memcpy(G(pbo_mem[id] + ARG(1)), ARGP(3), ARG(2));
    return 0;
  }
  F(f, "glBufferSubData");
  ((void (*)(GLenum, GLintptr, GLsizeiptr, const void *))f)(t, (GLintptr)(s32)ARG(1), (GLsizeiptr)(s32)ARG(2), ARGP(3));
  return 0;
}
u32 hm_es_glDeleteBuffers(u32 esp) {
  for (u32 i = 0; i < ARG(0); i++) {
    u32 id = L32(ARG(1) + 4 * i);
    if (id && id < MAXBUF && pbo_mem[id]) { hm_free(pbo_mem[id]); pbo_mem[id] = 0; pbo_size[id] = 0; }
    if (id == pbo_bound[0]) pbo_bound[0] = 0;
    if (id == pbo_bound[1]) pbo_bound[1] = 0;
    extern void hm_gl_forget(u32 buffer);
    hm_gl_forget(id);   /* deleting a mapped buffer ends its mapping */
  }
  F(f, "glDeleteBuffers");
  ((void (*)(GLsizei, const GLuint *))f)((GLsizei)ARG(0), ARGP(1));
  return 0;
}
/* gl.c's map/unmap ask here first: a PBO map is a pointer into its guest memory. 1 = handled. */
int hm_es_pbo_map(u32 target, u32 offset, u32 *ret) {
  if (!hm_gles || !is_pbo(target)) return 0;
  u32 id = pbo_bound[target == PBO_UNPACK];
  *ret = (id && id < MAXBUF && pbo_mem[id]) ? pbo_mem[id] + offset : 0;
  return 1;
}
int hm_es_pbo_unmap(u32 target) { return hm_gles && is_pbo(target); }
/* Bytes a w x h upload reads (rows padded to the default GL_UNPACK_ALIGNMENT of 4). */
static size_t upload_bytes(u32 w, u32 h, u32 fmt, u32 type) {
  u32 comps = fmt == GL_RGBA || fmt == 0x80E1 /* BGRA */ ? 4 : fmt == GL_RGB ? 3 : fmt == GL_LUMINANCE_ALPHA ? 2 : 1;
  u32 size = type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2 : 4;
  return (((size_t)w * comps * size + 3) & ~(size_t)3) * h;
}
/* Texture data pointer: with an unpack PBO bound, `px` is an offset into it. Like GL, a read past the end of the
 * buffer gets no data (NULL): GL refuses such an upload (GL_INVALID_OPERATION), while handing the driver the
 * pointer read heap garbage into the texture (colored static over floors on Mali, 2026-12-03). */
static void *unpack_ptr(u32 px, size_t need) {
  u32 id = pbo_bound[1];
  if (!id) return G(px);
  if (id >= MAXBUF || !pbo_mem[id] || (size_t)px + need > pbo_size[id]) return NULL;
  return G(pbo_mem[id] + px);
}

/* ---- textures ----------------------------------------------------------------------------------------- */

/* Intensity textures (I in all four channels, used for fonts) have no ES format: they become
 * LUMINANCE_ALPHA, and their luminance uploads are expanded to (I, I) pairs. */
#define MAXTEX 65536
static u8 tex_intensity[MAXTEX];
static u16 tex_w[MAXTEX], tex_h[MAXTEX];   /* level-0 size, for glGetTexImage */
static u32 bound_tex(void) {
  F(f, "glGetIntegerv");
  GLint t = 0;
  ((void (*)(GLenum, GLint *))f)(GL_TEXTURE_BINDING_2D, &t);
  return (u32)t;
}
static int is_intensity(u32 ifmt) { return ifmt >= 0x8049 && ifmt <= 0x804C; }
static void *expand_la(const void *px, u32 w, u32 h) {
  if (!px) return NULL;
  u8 *d = malloc((size_t)w * h * 2);
  const u8 *s = px;
  for (size_t i = 0; i < (size_t)w * h; i++) d[2 * i] = d[2 * i + 1] = s[i];
  return d;
}

static u32 es_ifmt(u32 ifmt, u32 fmt) {
  switch (ifmt) {
  case 0x8058: /* RGBA8 */ case 4: return GL_RGBA;
  case 0x8051: /* RGB8 */ case 3: return GL_RGB;
  case 0x8040: /* LUMINANCE8 */ return GL_LUMINANCE;
  case 0x803C: /* ALPHA8 */ return GL_ALPHA;
  case 0x81A5: case 0x81A6: case 0x81A7: return GL_DEPTH_COMPONENT;
  }
  if (fmt == GL_DEPTH_COMPONENT) return GL_DEPTH_COMPONENT;
  return ifmt;
}
/* glTexImage2D(target, level, ifmt, w, h, border, format, type, pixels) */
u32 hm_es_glTexImage2D(u32 esp) {
  F(f, "glTexImage2D");
  u32 fmt = ARG(6), type = ARG(7), w = ARG(3), h = ARG(4);
  void *px = (ARG(8) || pbo_bound[1]) ? unpack_ptr(ARG(8), upload_bytes(w, h, fmt, type)) : NULL, *conv = NULL;
  if (fmt == 0x80E1 /* GL_BGRA */ && type == GL_UNSIGNED_BYTE) { /* swizzle to RGBA */
    fmt = GL_RGBA;
    if (px) {
      conv = malloc((size_t)w * h * 4);
      const u8 *s = px; u8 *d = conv;
      for (size_t i = 0; i < (size_t)w * h; i++) { d[4 * i] = s[4 * i + 2]; d[4 * i + 1] = s[4 * i + 1]; d[4 * i + 2] = s[4 * i]; d[4 * i + 3] = s[4 * i + 3]; }
      px = conv;
    }
  }
  if (fmt == GL_DEPTH_COMPONENT && type == GL_FLOAT) type = GL_UNSIGNED_INT;
  u32 ifmt = es_ifmt(ARG(2), fmt), t = bound_tex();
  if (t < MAXTEX) tex_intensity[t] = (u8)is_intensity(ARG(2));
  if (t < MAXTEX && ARG(1) == 0) { tex_w[t] = (u16)w; tex_h[t] = (u16)h; }
  if (is_intensity(ARG(2)) && fmt == GL_LUMINANCE && type == GL_UNSIGNED_BYTE) {
    ifmt = fmt = GL_LUMINANCE_ALPHA;
    px = conv = expand_la(px, w, h);
  }
  /* No data: a surface the game fills later, or an upload whose bound PBO is too small (GL refuses it, so the
   * texture holds nothing). Mali/PowerVR would show old memory; upload zeros (transparent). */
  int zeroed = 0;
  if (!px && type == GL_UNSIGNED_BYTE && w && h) {
    u32 bpp = fmt == GL_RGBA ? 4 : fmt == GL_RGB ? 3 : fmt == GL_LUMINANCE_ALPHA ? 2 : 1;
    size_t stride = ((size_t)w * bpp + 3) & ~(size_t)3;   /* default GL_UNPACK_ALIGNMENT 4 */
    px = conv = calloc(stride, h);
    zeroed = 1;
  }
  static int trace = -1;
  if (trace < 0) trace = getenv("HM_TRACE_TEX") != NULL;
  if (trace && w * h >= 128 * 128)
    fprintf(stderr, "tex: teximage tex %u level %u %ux%u game ifmt %#x fmt %#x type %#x data %s unpack-pbo %u (size %u, storage %d, need %zu)\n",
            t, ARG(1), w, h, ARG(2), fmt, type, zeroed ? "zero-filled" : px ? "yes" : "none",
            pbo_bound[1], pbo_bound[1] && pbo_bound[1] < MAXBUF ? pbo_size[pbo_bound[1]] : 0, pbo_bound[1] && pbo_bound[1] < MAXBUF && pbo_mem[pbo_bound[1]], upload_bytes(w, h, ARG(6), ARG(7)));
  F(ge, "glGetError");
  GLenum before = ((GLenum (*)(void))ge)();
  ((void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))f)(
      ARG(0), (GLint)ARG(1), (GLint)ifmt, (GLsizei)w, (GLsizei)h, 0, fmt, type, px);
  GLenum after = ((GLenum (*)(void))ge)();
  if ((before || after) && getenv("HM_GL_CHECK")) {
    F(gi, "glGetIntegerv");
    F(gtp, "glGetTexParameteriv");
    GLint pbo = 0, rl = 0, al = 0, imm = 0;
    ((void (*)(GLenum, GLint *))gi)(0x88EF, &pbo);
    ((void (*)(GLenum, GLint *))gi)(0x0CF2, &rl);
    ((void (*)(GLenum, GLint *))gi)(GL_UNPACK_ALIGNMENT, &al);
    ((void (*)(GLenum, GLenum, GLint *))gtp)(GL_TEXTURE_2D, 0x912F, &imm);
    fprintf(stderr, "es: glTexImage2D tex %u game ifmt %#x -> ifmt %#x fmt %#x type %#x %ux%u px %p: error before %#x after %#x"
            " (unpack pbo %d rowlen %d align %d immutable %d)\n",
            t, ARG(2), ifmt, fmt, type, w, h, px, before, after, pbo, rl, al, imm);
  }
  free(conv);
  return 0;
}
/* glTexSubImage2D(target, level, x, y, w, h, format, type, pixels) */
u32 hm_es_glTexSubImage2D(u32 esp) {
  F(f, "glTexSubImage2D");
  u32 fmt = ARG(6), type = ARG(7), w = ARG(4), h = ARG(5), t = bound_tex();
  void *px = (ARG(8) || pbo_bound[1]) ? unpack_ptr(ARG(8), upload_bytes(w, h, fmt, type)) : NULL, *conv = NULL;
  if (!px) return 0;   /* nothing readable (GL refuses the update): leave the texture as it is */
  if (t < MAXTEX && tex_intensity[t] && fmt == GL_LUMINANCE && type == GL_UNSIGNED_BYTE) {
    fmt = GL_LUMINANCE_ALPHA;
    px = conv = expand_la(px, w, h);
  } else if (fmt == 0x80E1 && type == GL_UNSIGNED_BYTE && px) {
    conv = malloc((size_t)w * h * 4);
    const u8 *s = px; u8 *d = conv;
    for (size_t i = 0; i < (size_t)w * h; i++) { d[4 * i] = s[4 * i + 2]; d[4 * i + 1] = s[4 * i + 1]; d[4 * i + 2] = s[4 * i]; d[4 * i + 3] = s[4 * i + 3]; }
    px = conv; fmt = GL_RGBA;
  }
  ((void (*)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))f)(
      ARG(0), (GLint)ARG(1), (GLint)ARG(2), (GLint)ARG(3), (GLsizei)w, (GLsizei)h, fmt, type, px);
  free(conv);
  return 0;
}
/* glGetTexImage(target, level, format, type, pixels): not in ES. The engine maps a texture for reading this way
 * (copyTextureTargetToPixelBufferForRead: pack PBO bound, pixels = offset) - Hotline Miami saves a room's surfaces
 * when you leave it and restores them when you come back. Skipping it left the PBO holding old heap memory, which
 * came back as streaky static over the whole room after a transition. Read the texture through a scratch FBO. */
u32 hm_es_glGetTexImage(u32 esp) {
  u32 fmt = ARG(2), type = ARG(3), lvl = ARG(1), t = bound_tex();
  static int warned;
  if (t >= MAXTEX || !tex_w[t] || lvl || tex_intensity[t] || type != GL_UNSIGNED_BYTE || (fmt != GL_RGBA && fmt != 0x80E1)) {
    if (warned++ < 8) fprintf(stderr, "es: glGetTexImage tex %u level %u fmt %#x type %#x not supported\n", t, lvl, fmt, type);
    return 0;
  }
  u32 w = tex_w[t], h = tex_h[t];
  size_t need = (size_t)w * h * 4;
  u8 *dst;
  u32 id = pbo_bound[0];
  if (id) {
    if (id >= MAXBUF || !pbo_mem[id] || (size_t)ARG(4) + need > pbo_size[id]) {
      if (warned++ < 8) fprintf(stderr, "es: glGetTexImage tex %u %ux%u: pack PBO %u too small\n", t, w, h, id);
      return 0;
    }
    dst = G(pbo_mem[id] + ARG(4));
  } else dst = ARGP(4);
  F(gi, "glGetIntegerv");
  F(gen, "glGenFramebuffers");
  F(bind, "glBindFramebuffer");
  F(att, "glFramebufferTexture2D");
  F(rp, "glReadPixels");
  F(ps, "glPixelStorei");
  static GLuint fbo;
  if (!fbo) ((void (*)(GLsizei, GLuint *))gen)(1, &fbo);
  GLint prev = 0, align = 4;
  ((void (*)(GLenum, GLint *))gi)(0x8CA6 /* FRAMEBUFFER_BINDING */, &prev);
  ((void (*)(GLenum, GLint *))gi)(GL_PACK_ALIGNMENT, &align);
  ((void (*)(GLenum, GLuint))bind)(GL_FRAMEBUFFER, fbo);
  ((void (*)(GLenum, GLenum, GLenum, GLuint, GLint))att)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
  ((void (*)(GLenum, GLint))ps)(GL_PACK_ALIGNMENT, 4);
  ((void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))rp)(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
  ((void (*)(GLenum, GLint))ps)(GL_PACK_ALIGNMENT, align);
  ((void (*)(GLenum, GLenum, GLenum, GLuint, GLint))att)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
  ((void (*)(GLenum, GLuint))bind)(GL_FRAMEBUFFER, (GLuint)prev);
  if (fmt == 0x80E1)   /* BGRA asked: swap R and B */
    for (size_t i = 0; i < (size_t)w * h; i++) { u8 r = dst[4 * i]; dst[4 * i] = dst[4 * i + 2]; dst[4 * i + 2] = r; }
  static int trace = -1;
  if (trace < 0) trace = getenv("HM_TRACE_TEX") != NULL;
  if (trace) fprintf(stderr, "tex: readback tex %u %ux%u fmt %#x into %s %u\n", t, w, h, fmt, id ? "pack-pbo" : "memory", id);
  return 0;
}
static int es_wrap(u32 v) { return v == 0x2900 /* CLAMP */ || v == 0x812D /* CLAMP_TO_BORDER */ ? GL_CLAMP_TO_EDGE : (int)v; }
static int es_tex_pname(u32 p) { return p == GL_TEXTURE_MIN_FILTER || p == GL_TEXTURE_MAG_FILTER || p == GL_TEXTURE_WRAP_S || p == GL_TEXTURE_WRAP_T; }
u32 hm_es_glTexParameteri(u32 esp) {
  F(f, "glTexParameteri");
  u32 p = ARG(1), v = ARG(2);
  if (!es_tex_pname(p)) return 0;
  if (p == GL_TEXTURE_WRAP_S || p == GL_TEXTURE_WRAP_T) v = (u32)es_wrap(v);
  ((void (*)(GLenum, GLenum, GLint))f)(ARG(0), p, (GLint)v);
  return 0;
}
u32 hm_es_glTexParameterf(u32 esp) {
  F(f, "glTexParameteri");
  u32 p = ARG(1);
  if (!es_tex_pname(p)) return 0;
  u32 v = (u32)ARGF(2);
  if (p == GL_TEXTURE_WRAP_S || p == GL_TEXTURE_WRAP_T) v = (u32)es_wrap(v);
  ((void (*)(GLenum, GLenum, GLint))f)(ARG(0), p, (GLint)v);
  return 0;
}
u32 hm_es_glTexParameterfv(u32 esp) { (void)esp; return 0; } /* only BORDER_COLOR is set this way */

/* ---- renderbuffers -------------------------------------------------------------------------------------- */

u32 hm_es_glRenderbufferStorageEXT(u32 esp) {
  F(f, "glRenderbufferStorage");
  u32 fmt = ARG(1);
  if (fmt == GL_DEPTH_COMPONENT) fmt = GL_DEPTH_COMPONENT16;
  ((void (*)(GLenum, GLenum, GLsizei, GLsizei))f)(ARG(0), fmt, (GLsizei)ARG(2), (GLsizei)ARG(3));
  return 0;
}

/* ---- sampler objects (GL 3.3 / ES 3), emulated: state applied to the texture at draw time ---------------- */

typedef struct { int used; int min, mag, ws, wt; } Sampler;
#define MAXSMP 64
static Sampler smp[MAXSMP];
static u32 unit_smp[16];

u32 hm_es_glGenSamplers(u32 esp) {
  for (u32 i = 0; i < ARG(0); i++) {
    u32 id = 1;
    while (id < MAXSMP && smp[id].used) id++;
    if (id == MAXSMP) hm_die("out of emulated samplers");
    smp[id] = (Sampler){ 1, GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR, GL_REPEAT, GL_REPEAT };
    L32(ARG(1) + 4 * i) = id;
  }
  return 0;
}
u32 hm_es_glDeleteSamplers(u32 esp) {
  for (u32 i = 0; i < ARG(0); i++) { u32 id = L32(ARG(1) + 4 * i); if (id < MAXSMP) smp[id].used = 0; }
  return 0;
}
u32 hm_es_glBindSampler(u32 esp) { if (ARG(0) < 16) unit_smp[ARG(0)] = ARG(1) < MAXSMP ? ARG(1) : 0; return 0; }
static void smp_set(u32 id, u32 p, int v) {
  if (!id || id >= MAXSMP || !smp[id].used) return;
  Sampler *s = &smp[id];
  if (p == GL_TEXTURE_MIN_FILTER) s->min = v;
  else if (p == GL_TEXTURE_MAG_FILTER) s->mag = v;
  else if (p == GL_TEXTURE_WRAP_S) s->ws = es_wrap((u32)v);
  else if (p == GL_TEXTURE_WRAP_T) s->wt = es_wrap((u32)v);
}
u32 hm_es_glSamplerParameteri(u32 esp) { smp_set(ARG(0), ARG(1), (int)ARG(2)); return 0; }
u32 hm_es_glSamplerParameterf(u32 esp) { smp_set(ARG(0), ARG(1), (int)ARGF(2)); return 0; }

/* Called by the Cg shim right after it binds a texture on `unit` (active texture = unit). */
void hm_es_apply_sampler(int unit) {
  if (!hm_gles || unit < 0 || unit >= 16 || !unit_smp[unit]) return;
  Sampler *s = &smp[unit_smp[unit]];
  if (!s->used) return;
  F(f, "glTexParameteri");
  void (*tp)(GLenum, GLenum, GLint) = (void (*)(GLenum, GLenum, GLint))f;
  tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, s->min);
  tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, s->mag);
  tp(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, s->ws);
  tp(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, s->wt);
}
