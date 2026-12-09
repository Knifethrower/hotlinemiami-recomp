/* GL helpers for the generated thunks: guest copies of host strings, mapped-buffer shadows,
 * and glXGetProcAddress with fake guest addresses for host thunks. */
#define _GNU_SOURCE
#include "rt.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_opengl.h>
#include <pthread.h>
#include <string.h>

/* ---- fake guest addresses for host functions ---------------------------------------------- */

#define FAKE_BASE 0xfff00000u
#define FAKE_MAX 1024
static HmFn fakes[FAKE_MAX];
static u32 nfakes;
static pthread_mutex_t fklk = PTHREAD_MUTEX_INITIALIZER;

u32 hm_fake_addr(HmFn fn) {
  pthread_mutex_lock(&fklk);
  for (u32 i = 0; i < nfakes; i++) if (fakes[i] == fn) { pthread_mutex_unlock(&fklk); return FAKE_BASE + 16 * i; }
  if (nfakes == FAKE_MAX) hm_die("out of fake addresses");
  fakes[nfakes] = fn;
  u32 a = FAKE_BASE + 16 * nfakes++;
  pthread_mutex_unlock(&fklk);
  return a;
}
HmFn hm_fake_fn(u32 a) {
  u32 i = (a - FAKE_BASE) / 16;
  if (a < FAKE_BASE || (a & 15) || i >= nfakes) return NULL;
  return fakes[i];
}

/* ---- HM_GL_CHECK=1: glGetError after every void GL call, first 64 errors logged -------------- */

static int glcheck = -1, glerrs;
void hm_gl_check(const char *name) {
  if (glcheck < 0) glcheck = getenv("HM_GL_CHECK") != NULL;
  if (!glcheck) return;
  static GLenum (*ge)(void);
  if (!ge) ge = (GLenum (*)(void))SDL_GL_GetProcAddress("glGetError");
  GLenum e;
  while ((e = ge()) != GL_NO_ERROR)
    if (glerrs++ < 64) fprintf(stderr, "gl: %s -> error %#x\n", name, e);
}

/* ---- HM_GL_TRACE=glFoo,glBar: log raw argument words of the named functions (first 400) ---------- */

int hm_gl_traced(const char *name) {
  const char *l = getenv("HM_GL_TRACE");
  if (!l) return 0;
  size_t n = strlen(name);
  for (const char *p = l; (p = strstr(p, name)); p += n)
    if ((p == l || p[-1] == ',') && (p[n] == 0 || p[n] == ',')) return 1;
  return 0;
}
void hm_gl_trace(const char *name, u32 esp, int nwords) {
  static int count, from = -1;
  if (from < 0) { const char *f = getenv("HM_GL_TRACE_FROM"); from = f ? atoi(f) : 0; }
  if (from > 0) { from--; return; }
  static int max = -1;
  if (max < 0) { const char *m = getenv("HM_GL_TRACE_MAX"); max = m ? atoi(m) : 400; }
  if (count++ >= max) return;
  fprintf(stderr, "gltrace %s(", name);
  for (int i = 0; i < nwords; i++) fprintf(stderr, "%s%#x", i ? ", " : "", L32(esp + 4 + 4 * i));
  fprintf(stderr, ")\n");
}

/* HM_GL_COUNT=1: per-function call counts, printed with the GL stats every 30 s. */
static struct { const char *name; u32 *c; } counters[256];
static int ncounters;
static pthread_mutex_t cntlk = PTHREAD_MUTEX_INITIALIZER;
void hm_gl_count_reg(const char *name, u32 *c) {
  pthread_mutex_lock(&cntlk);
  if (ncounters < 256) counters[ncounters++] = (typeof(counters[0])){ name, c };
  pthread_mutex_unlock(&cntlk);
}
void hm_gl_count_dump(void) {
  if (!getenv("HM_GL_COUNT")) return;
  for (int i = 0; i < ncounters; i++) fprintf(stderr, "glcount %s %u\n", counters[i].name, *counters[i].c);
}

/* HM_NO_FB0_CLEAR=1 (diagnosis): skip glClear while the default framebuffer is bound. */
/* HM_TRACE_TEX=1 (diagnosis): clears of off-screen surfaces that the scissor test or color mask limit. */
int hm_gl_skip_clear(void) {
  static int on = -1, tex = -1;
  if (on < 0) on = getenv("HM_NO_FB0_CLEAR") != NULL;
  if (tex < 0) tex = getenv("HM_TRACE_TEX") != NULL;
  if (!on && !tex) return 0;
  static void (*gi)(GLenum, GLint *);
  static GLboolean (*isen)(GLenum);
  if (!gi) gi = (void (*)(GLenum, GLint *))SDL_GL_GetProcAddress("glGetIntegerv");
  if (!isen) isen = (GLboolean (*)(GLenum))SDL_GL_GetProcAddress("glIsEnabled");
  GLint fb = 0;
  gi(0x8CA6, &fb);
  if (tex && fb) {
    static u32 n_all, n_partial;
    GLint box[4] = {0}, mask[4] = {1, 1, 1, 1};
    int sc = isen(0x0C11);                     /* GL_SCISSOR_TEST */
    gi(0x0C10, box);                           /* GL_SCISSOR_BOX */
    gi(0x0C23, mask);                          /* GL_COLOR_WRITEMASK */
    int partial = sc || !mask[0] || !mask[1] || !mask[2] || !mask[3];
    n_all++;
    if (partial && n_partial++ < 200)
      fprintf(stderr, "tex: clear fb %d LIMITED scissor %d box %d,%d %dx%d mask %d%d%d%d (clear %u of fb-clears %u)\n",
              fb, sc, box[0], box[1], box[2], box[3], mask[0], mask[1], mask[2], mask[3], n_partial, n_all);
    else if (n_all <= 20) fprintf(stderr, "tex: clear fb %d full\n", fb);
  }
  return on && fb == 0;
}

/* ---- strings ------------------------------------------------------------------------------------ */

static struct { u32 name, g; } strs[16];
static u32 nstrs;
u32 hm_gl_string(u32 name, const char *s) {
  if (!s) return 0;
  for (u32 i = 0; i < nstrs; i++) if (strs[i].name == name) return strs[i].g;
  u32 g = hm_strdup(s);
  if (nstrs < 16) strs[nstrs++] = (typeof(strs[0])){ name, g };
  return g;
}

/* ---- mapped buffers: guest shadow, uploaded on unmap ----------------------------------------------- */

typedef void (*pfn_bsd)(GLenum, GLintptr, GLsizeiptr, const void *);
typedef void (*pfn_gbp)(GLenum, GLenum, GLint *);
typedef void (*pfn_gbsd)(GLenum, GLintptr, GLsizeiptr, void *);
static pfn_bsd bsd; static pfn_gbp gbp; static pfn_gbsd gbsd;
static void (*gint)(GLenum, GLint *);
/* A mapping belongs to the buffer object, not the target: the game maps an index buffer through
 * GL_ELEMENT_ARRAY_BUFFER and unmaps it after binding it to GL_ARRAY_BUFFER. */
#define MAXMAP 256   /* the game may map many buffers while a room loads */
static struct { u32 buffer, shadow, offset, length; } maps[MAXMAP];
static pthread_mutex_t maplk = PTHREAD_MUTEX_INITIALIZER;

static u32 bound_buffer(u32 target) {
  GLenum q = target == GL_ARRAY_BUFFER ? GL_ARRAY_BUFFER_BINDING
           : target == GL_ELEMENT_ARRAY_BUFFER ? GL_ELEMENT_ARRAY_BUFFER_BINDING
           : target == 0x88EB ? 0x88ED /* PIXEL_PACK */ : target == 0x88EC ? 0x88EF /* PIXEL_UNPACK */ : 0;
  if (!q) hm_die("glMapBuffer on unsupported target %#x", target);
  GLint b = 0;
  gint(q, &b);
  return (u32)b;
}

static u32 n_map, n_unmap, n_unmatched, n_forgot;
static int slot(u32 buffer, int make) {
  for (int i = 0; i < MAXMAP; i++) if (maps[i].shadow && maps[i].buffer == buffer) return i;
  if (!make) return -1;
  for (int i = 0; i < MAXMAP; i++) if (!maps[i].shadow) return i;
  fprintf(stderr, "hm: mapped buffers: %u maps, %u unmaps, %u unmaps without a mapping, %u dropped by delete/realloc\n",
          n_map, n_unmap, n_unmatched, n_forgot);
  for (int i = 0; i < MAXMAP; i++) fprintf(stderr, "hm:   slot %d: buffer %u, %u bytes at %u\n", i, maps[i].buffer, maps[i].length, maps[i].offset);
  hm_die("too many mapped buffers");
}

/* glDeleteBuffers / glBufferData on a mapped buffer end its mapping (GL unmaps implicitly): drop the shadow. */
void hm_gl_forget(u32 buffer) {
  if (!buffer) return;
  pthread_mutex_lock(&maplk);
  int s = slot(buffer, 0);
  u32 sh = 0;
  if (s >= 0) { sh = maps[s].shadow; maps[s].shadow = 0; n_forgot++; }
  pthread_mutex_unlock(&maplk);
  if (sh) hm_free(sh);
}
void hm_gl_forget_target(u32 target) {
  if (!gint) return;   /* nothing mapped yet */
  if (target == GL_ARRAY_BUFFER || target == GL_ELEMENT_ARRAY_BUFFER) hm_gl_forget(bound_buffer(target));
}

int hm_es_pbo_map(u32 target, u32 offset, u32 *ret);
int hm_es_pbo_unmap(u32 target);

u32 hm_gl_map(u32 target, u32 offset, u32 length, u32 access, int range) {
  u32 pr;
  if (hm_es_pbo_map(target, range ? offset : 0, &pr)) return pr; /* GLES: PBOs live in guest memory */
  if (!bsd) {
    bsd = (pfn_bsd)SDL_GL_GetProcAddress("glBufferSubData");
    gbp = (pfn_gbp)SDL_GL_GetProcAddress("glGetBufferParameteriv");
    gbsd = (pfn_gbsd)SDL_GL_GetProcAddress("glGetBufferSubData");
    gint = (void (*)(GLenum, GLint *))SDL_GL_GetProcAddress("glGetIntegerv");
  }
  if (!range) {
    GLint sz = 0;
    gbp(target, GL_BUFFER_SIZE, &sz);
    offset = 0; length = (u32)sz;
    /* access enum: GL_READ_ONLY 0x88B8, GL_WRITE_ONLY 0x88B9, GL_READ_WRITE 0x88BA */
    access = access == 0x88B9 ? 2u : 3u; /* as MAP_WRITE(2) | MAP_READ(1) bits */
  }
  u32 buf = bound_buffer(target);
  u32 sh = hm_malloc(length ? length : 16);
  if ((access & 1) && length && gbsd) gbsd(target, offset, length, G(sh)); /* GL_MAP_READ_BIT (none in ES 2) */
  pthread_mutex_lock(&maplk);
  int s = slot(buf, 1);
  u32 old = maps[s].shadow;   /* mapped again without an unmap: the new mapping replaces it */
  maps[s].buffer = buf; maps[s].shadow = sh; maps[s].offset = offset; maps[s].length = length;
  n_map++;
  pthread_mutex_unlock(&maplk);
  if (old) hm_free(old);
  return sh;
}

u32 hm_gl_unmap(u32 target) {
  if (hm_es_pbo_unmap(target)) return 1;
  if (!gint) return 0;
  u32 buf = bound_buffer(target);
  pthread_mutex_lock(&maplk);
  int s = slot(buf, 0);
  if (s < 0) {
    if (n_unmatched++ < 5) fprintf(stderr, "hm: glUnmapBuffer(%#x): buffer %u has no mapping\n", target, buf);
    pthread_mutex_unlock(&maplk);
    return 0;
  }
  u32 sh = maps[s].shadow, off = maps[s].offset, len = maps[s].length;
  maps[s].shadow = 0;
  n_unmap++;
  pthread_mutex_unlock(&maplk);
  if (len) bsd(target, off, len, G(sh)); /* the buffer is bound to `target` now */
  hm_free(sh);
  return 1;
}

/* ---- glXGetProcAddress ------------------------------------------------------------------------- */

typedef struct { const char *name; HmFn fn; } HmGlName;
extern const HmGlName hm_gl_names[];

static HM_FN(swap_interval_ext) { SDL_GL_SetSwapInterval((s32)ARG(2)); RET32(0); }
static HM_FN(swap_interval_sgi) { RET32(SDL_GL_SetSwapInterval((s32)ARG(0)) ? 1 : 0); }

HM_FN(I_glXGetProcAddress) {
  const char *n = ARGP(0);
  if (!strcmp(n, "glXSwapIntervalEXT")) RET32(hm_fake_addr(swap_interval_ext));
  if (!strcmp(n, "glXSwapIntervalSGI")) RET32(hm_fake_addr(swap_interval_sgi));
  for (const HmGlName *g = hm_gl_names; g->name; g++)
    if (!strcmp(g->name, n)) RET32(hm_fake_addr(g->fn));
  fprintf(stderr, "hm: glXGetProcAddress(%s): not provided\n", n);
  RET32(0);
}
