/* Xlib + GLX emulated on SDL2. Only what PWindowLinuxBase / PInputLinux / CaptureCursor use.
 * Guest structs follow the i386 Xlib layouts. */
#define _GNU_SOURCE
#include "rt.h"
#include <SDL2/SDL.h>
#include <pthread.h>
#include <string.h>

#define X_WINDOW 0x00400001u
#define X_ROOT   0x00000100u
#define X_CMAP   0x00000200u
#define X_CURSOR 0x00000300u
#define X_PIXMAP 0x00000400u

static SDL_Window *win;
static SDL_GLContext ctx;
static u32 dpy_g, vis_g;
static int scr_w = 1280, scr_h = 720, win_w = 1280, win_h = 720;

SDL_Window *hm_sdl_window(void) { return win; }

/* ---- display / screen ---------------------------------------------------------------------- */

HM_FN(I_XInitThreads) { RET32(1); }
HM_FN(I_XSetIOErrorHandler) { RET32(0); }
HM_FN(I_XOpenDisplay) {
  if (dpy_g) RET32(dpy_g);
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) hm_die("SDL_Init: %s", SDL_GetError());
  extern void hm_crash_handlers_install(void);
  hm_crash_handlers_install();   /* after SDL, which may install its own SIGSEGV handler */
  SDL_DisplayMode m;
  if (!SDL_GetDesktopDisplayMode(0, &m)) { scr_w = m.w; scr_h = m.h; }
  dpy_g = hm_malloc(512);
  memset(G(dpy_g), 0, 512);
  u32 scr = hm_malloc(80);
  memset(G(scr), 0, 80);
  L32(scr + 4) = dpy_g;      /* display */
  L32(scr + 8) = X_ROOT;     /* root */
  L32(scr + 12) = (u32)scr_w;
  L32(scr + 16) = (u32)scr_h;
  L32(scr + 36) = 24;        /* root_depth */
  L32(scr + 48) = X_CMAP;    /* cmap */
  L32(scr + 52) = 0xffffff;  /* white_pixel */
  L32(dpy_g + 0x84) = 0;     /* default_screen */
  L32(dpy_g + 0x88) = 1;     /* nscreens */
  L32(dpy_g + 0x8c) = scr;   /* screens */
  RET32(dpy_g);
}
HM_FN(I_XCloseDisplay) { RET32(0); }
HM_FN(I_XFlush) { RET32(1); }
HM_FN(I_XFree) { RET32(1); }

/* ---- GLX ------------------------------------------------------------------------------------- */

HM_FN(I_glXChooseVisual) {
  if (!vis_g) {
    vis_g = hm_malloc(40);
    memset(G(vis_g), 0, 40);
    L32(vis_g + 0) = hm_malloc(32);  /* Visual* (opaque to the game) */
    L32(vis_g + 4) = 0x21;           /* visualid */
    L32(vis_g + 12) = 24;            /* depth */
    L32(vis_g + 16) = 4;             /* TrueColor */
    L32(vis_g + 20) = 0xff0000; L32(vis_g + 24) = 0xff00; L32(vis_g + 28) = 0xff;
    L32(vis_g + 32) = 256; L32(vis_g + 36) = 8;
  }
  RET32(vis_g);
}
HM_FN(I_XCreateColormap) { RET32(X_CMAP); }

/* XCreateWindow(dpy, parent, x, y, w, h, border, depth, class, visual, valuemask, attrs) */
HM_FN(I_XCreateWindow) {
  win_w = (s32)ARG(4); win_h = (s32)ARG(5);
  extern int hm_gles;
#if defined(__aarch64__) || defined(__arm__)
  hm_gles = 1; /* handhelds: GLES 2 only */
#else
  hm_gles = getenv("HM_GLES") != NULL;
#endif
  if (hm_gles) {
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  }
  SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
  SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
  SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
  win = SDL_CreateWindow("Hotline Miami", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, win_w, win_h,
                         SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
  if (!win) hm_die("SDL_CreateWindow: %s", SDL_GetError());
  RET32(X_WINDOW);
}
HM_FN(I_XMapWindow) { if (win) SDL_ShowWindow(win); RET32(1); }
HM_FN(I_XDestroyWindow) { if (win) SDL_DestroyWindow(win); win = NULL; RET32(1); }
HM_FN(I_XMoveResizeWindow) {
  win_w = (s32)ARG(4); win_h = (s32)ARG(5);
  if (win) { SDL_SetWindowSize(win, win_w, win_h); SDL_SetWindowPosition(win, (s32)ARG(2), (s32)ARG(3)); }
  RET32(1);
}
HM_FN(I_XSetStandardProperties) { if (win && ARG(2)) SDL_SetWindowTitle(win, (char *)ARGP(2)); RET32(1); }
HM_FN(I_XSetWMSizeHints) { RET32(0); }
HM_FN(I_XSetWMProtocols) { RET32(1); }
HM_FN(I_XSetInputFocus) { if (win) SDL_RaiseWindow(win); RET32(1); }
HM_FN(I_XSendEvent) { RET32(1); } /* _NET_WM_STATE fullscreen request: the launcher sizes the window */

static u32 atoms[16]; static char atom_names[16][64]; static u32 natoms;
HM_FN(I_XInternAtom) {
  const char *n = ARGP(1);
  for (u32 i = 0; i < natoms; i++) if (!strcmp(atom_names[i], n)) RET32(atoms[i]);
  if (natoms == 16) hm_die("too many atoms");
  strncpy(atom_names[natoms], n, 63);
  atoms[natoms] = 0x1000 + natoms;
  RET32(atoms[natoms++]);
}
static u32 atom(const char *n) { for (u32 i = 0; i < natoms; i++) if (!strcmp(atom_names[i], n)) return atoms[i]; return 0; }

/* XGetWindowAttributes(dpy, w, XWindowAttributes*) - 92 bytes on i386 */
HM_FN(I_XGetWindowAttributes) {
  u32 a = ARG(2);
  memset(G(a), 0, 92);
  int w = win_w, h = win_h;
  if (win) SDL_GetWindowSize(win, &w, &h);
  L32(a + 8) = (u32)w; L32(a + 12) = (u32)h;
  L32(a + 20) = 24;
  L32(a + 24) = vis_g ? L32(vis_g) : 0;
  L32(a + 28) = X_ROOT;
  L32(a + 32) = 1;  /* InputOutput */
  L32(a + 60) = X_CMAP;
  L32(a + 68) = 2;  /* IsViewable */
  L32(a + 88) = L32(dpy_g + 0x8c);
  RET32(1);
}

HM_FN(I_glXCreateContext) {
  if (!win) hm_die("glXCreateContext before XCreateWindow");
  extern int hm_gles;
  if (!hm_gles) SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
  ctx = SDL_GL_CreateContext(win);
  if (ctx && hm_gles) {
    SDL_GL_MakeCurrent(win, ctx);
    const char *(*gs)(unsigned) = (const char *(*)(unsigned))SDL_GL_GetProcAddress("glGetString");
    fprintf(stderr, "hm: GLES context: %s / %s\n", gs(0x1F02 /* VERSION */), gs(0x1F01 /* RENDERER */));
  }
  if (!ctx) hm_die("SDL_GL_CreateContext: %s", SDL_GetError());
  SDL_GL_MakeCurrent(win, NULL);
  RET32(0x00500001u);
}
HM_FN(I_glXDestroyContext) { if (ctx) SDL_GL_DeleteContext(ctx); ctx = NULL; RET32(0); }
HM_FN(I_glXMakeCurrent) {
  int r = ARG(2) ? SDL_GL_MakeCurrent(win, ctx) : SDL_GL_MakeCurrent(win, NULL);
  if (r) fprintf(stderr, "hm: glXMakeCurrent(%s) failed on thread %lx: %s\n", ARG(2) ? "bind" : "release",
                 (unsigned long)pthread_self(), SDL_GetError());
  if (getenv("HM_TRACE_CTX"))
    fprintf(stderr, "ctx: %s on thread %lx -> %d\n", ARG(2) ? "bind" : "release", (unsigned long)pthread_self(), r);
  RET32(r == 0);
}
/* HM_GL_STATS=1: once a second, draw counts and how much of the back buffer is non-black. */
extern u32 hm_draws_cg, hm_draws_ff;
static void gl_stats(void) {
  static int on = -1; static u32 frames;
  if (on < 0) on = getenv("HM_GL_STATS") != NULL;
  if (!on || ++frames % 60) return;
  extern void hm_gl_count_dump(void);
  if (frames % 600 == 0) hm_gl_count_dump();
  int w = win_w, h = win_h;
  SDL_GL_GetDrawableSize(win, &w, &h);
  static void (*rp)(int, int, int, int, unsigned, unsigned, void *);
  static void (*bf)(unsigned, unsigned);
  if (!rp) { rp = SDL_GL_GetProcAddress("glReadPixels"); bf = SDL_GL_GetProcAddress("glBindFramebufferEXT"); }
  u8 *px = malloc((size_t)w * 4);
  u32 lit = 0, total = 0;
  for (int y = 0; y < h; y += h / 16 + 1) {
    rp(0, y, w, 1, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, px);
    for (int x = 0; x < w; x++, total++) if (px[4 * x] | px[4 * x + 1] | px[4 * x + 2]) lit++;
  }
  free(px);
  (void)bf;
  fprintf(stderr, "gl-stats: frame %u draws cg %u ff %u, back buffer %ux%u lit %u/%u\n", frames, hm_draws_cg, hm_draws_ff, w, h, lit, total);
  hm_draws_cg = hm_draws_ff = 0;
}
/* Window alpha: the game blends into the window and leaves alpha below 1 there. On some handhelds (TrimUI Smart Pro
 * under Knulli: SDL "mali" driver, the window has 8 alpha bits even when none are asked for) the display layer blends
 * the window with that alpha, so the panel shows black while a screenshot of the same frame looks right. Before every
 * swap (GLES only), alpha is set to 1 over the whole window with an alpha-only clear; the state it touches is saved and
 * restored. HM_ALPHA_CHECK=1 logs every 300th frame how many pixels of the middle row are not opaque, before and after.
 * Found in the Psychonauts port (same device, same fix). */
static void gl_opaque(void) {
  extern int hm_gles;
  if (!hm_gles) return;
  static void (*cm)(u8, u8, u8, u8), (*cc)(float, float, float, float), (*clr)(u32), (*gb)(u32, u8 *),
      (*gf)(u32, float *), (*gi)(u32, s32 *), (*en)(u32), (*dis)(u32), (*bf)(u32, u32),
      (*rp)(s32, s32, s32, s32, u32, u32, void *);
  static u8 (*ise)(u32);
  static int chk = -1;
  static u32 fr;
  if (!cm) {
    cm = SDL_GL_GetProcAddress("glColorMask"); cc = SDL_GL_GetProcAddress("glClearColor");
    clr = SDL_GL_GetProcAddress("glClear"); gb = SDL_GL_GetProcAddress("glGetBooleanv");
    gf = SDL_GL_GetProcAddress("glGetFloatv"); gi = SDL_GL_GetProcAddress("glGetIntegerv");
    en = SDL_GL_GetProcAddress("glEnable"); dis = SDL_GL_GetProcAddress("glDisable");
    bf = SDL_GL_GetProcAddress("glBindFramebuffer"); ise = SDL_GL_GetProcAddress("glIsEnabled");
    rp = SDL_GL_GetProcAddress("glReadPixels");
    chk = getenv("HM_ALPHA_CHECK") != NULL;
  }
  u8 m[4], sc = ise(0x0C11 /* SCISSOR_TEST */);
  float c[4];
  s32 fb = 0;
  gb(0x0C23 /* COLOR_WRITEMASK */, m); gf(0x0C22 /* COLOR_CLEAR_VALUE */, c); gi(0x8CA6 /* FRAMEBUFFER_BINDING */, &fb);
  if (fb) bf(0x8D40 /* FRAMEBUFFER */, 0);
  if (sc) dis(0x0C11);
  int w = 0, h = 0, probe = chk && ++fr % 300 == 0;
  u32 before = 0, after = 0;
  static u8 row[4096 * 4];
  if (probe) {
    SDL_GL_GetDrawableSize(win, &w, &h);
    if (w > 4096) w = 4096;
    rp(0, h / 2, w, 1, 0x1908 /* RGBA */, 0x1401 /* UNSIGNED_BYTE */, row);
    for (int i = 0; i < w; i++) before += row[4 * i + 3] != 255;
  }
  cm(0, 0, 0, 1); cc(0, 0, 0, 1); clr(0x4000 /* COLOR_BUFFER_BIT */);
  if (probe) {
    rp(0, h / 2, w, 1, 0x1908, 0x1401, row);
    for (int i = 0; i < w; i++) after += row[4 * i + 3] != 255;
    fprintf(stderr, "hm: alpha check: %u of %d pixels not opaque before, %u after\n", before, w, after);
  }
  cm(m[0], m[1], m[2], m[3]); cc(c[0], c[1], c[2], c[3]);
  if (sc) en(0x0C11);
  if (fb) bf(0x8D40, (u32)fb);
}
HM_FN(I_glXSwapBuffers) { gl_stats(); gl_opaque(); SDL_GL_SwapWindow(win); RET32(0); }

/* ---- keyboard: X keysyms <-> SDL keycodes ----------------------------------------------------------- */

static SDL_Keycode sym_to_sdl(u32 ks) {
  if (ks >= 0x20 && ks <= 0x7e) return (SDL_Keycode)(ks >= 'A' && ks <= 'Z' ? ks + 32 : ks);
  if (ks >= 0xffbe && ks <= 0xffc9) return SDLK_F1 + (SDL_Keycode)(ks - 0xffbe);
  if (ks >= 0xffb0 && ks <= 0xffb9) return ks == 0xffb0 ? SDLK_KP_0 : SDLK_KP_1 + (SDL_Keycode)(ks - 0xffb1);
  switch (ks) {
  case 0xff08: return SDLK_BACKSPACE; case 0xff09: return SDLK_TAB; case 0xff0d: return SDLK_RETURN;
  case 0xff13: return SDLK_PAUSE; case 0xff1b: return SDLK_ESCAPE; case 0xffff: return SDLK_DELETE;
  case 0xff50: return SDLK_HOME; case 0xff51: return SDLK_LEFT; case 0xff52: return SDLK_UP;
  case 0xff53: return SDLK_RIGHT; case 0xff54: return SDLK_DOWN; case 0xff55: return SDLK_PAGEUP;
  case 0xff56: return SDLK_PAGEDOWN; case 0xff57: return SDLK_END; case 0xff63: return SDLK_INSERT;
  case 0xff8d: return SDLK_KP_ENTER; case 0xffaa: return SDLK_KP_MULTIPLY; case 0xffab: return SDLK_KP_PLUS;
  case 0xffad: return SDLK_KP_MINUS; case 0xffae: return SDLK_KP_PERIOD; case 0xffaf: return SDLK_KP_DIVIDE;
  case 0xffe1: return SDLK_LSHIFT; case 0xffe2: return SDLK_RSHIFT; case 0xffe3: return SDLK_LCTRL;
  case 0xffe4: return SDLK_RCTRL; case 0xffe9: return SDLK_LALT; case 0xffea: return SDLK_RALT;
  case 0xffeb: return SDLK_LGUI; case 0xffec: return SDLK_RGUI; case 0xffe5: return SDLK_CAPSLOCK;
  }
  return SDLK_UNKNOWN;
}

static SDL_Scancode code_sc[256]; /* X keycode we handed out -> SDL scancode */
static u32 code_sym[256];
static u32 next_code = 8;
HM_FN(I_XKeysymToKeycode) {
  u32 ks = ARG(1);
  for (u32 c = 8; c < next_code; c++) if (code_sym[c] == ks) RET32(c);
  SDL_Keycode k = sym_to_sdl(ks);
  if (k == SDLK_UNKNOWN || next_code > 255) RET32(0);
  u32 c = next_code++;
  code_sym[c] = ks;
  code_sc[c] = SDL_GetScancodeFromKey(k);
  RET32(c);
}
static void pump(void);
HM_FN(I_XQueryKeymap) {
  pump();
  u8 *bits = ARGP(1);
  memset(bits, 0, 32);
  const Uint8 *st = SDL_GetKeyboardState(NULL);
  for (u32 c = 8; c < next_code; c++)
    if (code_sc[c] && st[code_sc[c]]) bits[c >> 3] |= (u8)(1u << (c & 7));
  RET32(1);
}

/* XQueryPointer(dpy, w, root*, child*, root_x*, root_y*, win_x*, win_y*, mask*) */
HM_FN(I_XQueryPointer) {
  pump();
  int x = 0, y = 0;
  Uint32 b = SDL_GetMouseState(&x, &y);
  int gx = x, gy = y;
  if (win) { int wx, wy; SDL_GetWindowPosition(win, &wx, &wy); gx += wx; gy += wy; }
  if (ARG(2)) L32(ARG(2)) = X_ROOT;
  if (ARG(3)) L32(ARG(3)) = 0;
  if (ARG(4)) L32(ARG(4)) = (u32)gx;
  if (ARG(5)) L32(ARG(5)) = (u32)gy;
  if (ARG(6)) L32(ARG(6)) = (u32)x;
  if (ARG(7)) L32(ARG(7)) = (u32)y;
  if (ARG(8)) L32(ARG(8)) = ((b & SDL_BUTTON_LMASK) ? 1u << 8 : 0) | ((b & SDL_BUTTON_MMASK) ? 1u << 9 : 0) | ((b & SDL_BUTTON_RMASK) ? 1u << 10 : 0);
  RET32(1);
}

/* ---- cursor ----------------------------------------------------------------------------------------- */

HM_FN(I_XCreateBitmapFromData) { RET32(X_PIXMAP); }
HM_FN(I_XCreatePixmapCursor) { RET32(X_CURSOR); }
HM_FN(I_XFreeCursor) { RET32(1); }
HM_FN(I_XDefineCursor) { SDL_ShowCursor(SDL_DISABLE); RET32(1); }
HM_FN(I_XUndefineCursor) { SDL_ShowCursor(SDL_ENABLE); RET32(1); }
HM_FN(I_XGrabPointer) { if (win) SDL_SetWindowGrab(win, SDL_TRUE); RET32(0); /* GrabSuccess */ }
HM_FN(I_XUngrabPointer) { if (win) SDL_SetWindowGrab(win, SDL_FALSE); RET32(1); }

/* ---- events: SDL -> i386 XEvent (96 bytes) ------------------------------------------------------------ */

#define QN 256
static u8 q[QN][96];
static u32 qh, qt;
static pthread_mutex_t qlk = PTHREAD_MUTEX_INITIALIZER;

static u8 *qpush(u32 type) {
  if ((qt + 1) % QN == qh) return NULL;
  u8 *e = q[qt];
  memset(e, 0, 96);
  *(u32 *)(e + 0) = type;
  *(u32 *)(e + 12) = dpy_g;
  *(u32 *)(e + 16) = X_WINDOW;
  qt = (qt + 1) % QN;
  return e;
}

static void pump(void) {
  pthread_mutex_lock(&qlk);
  SDL_Event ev;
  while (SDL_PollEvent(&ev)) {
    u8 *e;
    switch (ev.type) {
    case SDL_QUIT:
      if ((e = qpush(33))) { /* ClientMessage WM_DELETE_WINDOW */
        *(u32 *)(e + 20) = atom("WM_PROTOCOLS");
        *(u32 *)(e + 24) = 32;
        *(u32 *)(e + 28) = atom("WM_DELETE_WINDOW");
      }
      break;
    case SDL_WINDOWEVENT:
      if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) qpush(9);
      else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) qpush(10);
      else if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && (e = qpush(22))) {
        *(u32 *)(e + 16) = X_WINDOW; *(u32 *)(e + 20) = X_WINDOW;
        *(u32 *)(e + 32) = (u32)ev.window.data1; *(u32 *)(e + 36) = (u32)ev.window.data2;
      } else if (ev.window.event == SDL_WINDOWEVENT_EXPOSED) qpush(12);
      break;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP:
      if ((e = qpush(ev.type == SDL_MOUSEBUTTONDOWN ? 4 : 5))) {
        *(u32 *)(e + 32) = (u32)ev.button.x; *(u32 *)(e + 36) = (u32)ev.button.y;
        *(u32 *)(e + 52) = ev.button.button == SDL_BUTTON_LEFT ? 1 : ev.button.button == SDL_BUTTON_MIDDLE ? 2 : 3;
      }
      break;
    case SDL_MOUSEWHEEL:
      if (ev.wheel.y && (e = qpush(4))) *(u32 *)(e + 52) = ev.wheel.y > 0 ? 4 : 5;
      if (ev.wheel.y && (e = qpush(5))) *(u32 *)(e + 52) = ev.wheel.y > 0 ? 4 : 5;
      break;
    case SDL_CONTROLLERDEVICEADDED: case SDL_CONTROLLERDEVICEREMOVED: {
      extern void hm_vpad_sdl_event(const SDL_Event *ev);
      hm_vpad_sdl_event(&ev);
      break;
    }
    default: break; /* keys and motion are polled (XQueryKeymap / XQueryPointer) */
    }
  }
  pthread_mutex_unlock(&qlk);
}

HM_FN(I_XPending) {
  pump();
  pthread_mutex_lock(&qlk);
  u32 n = (qt + QN - qh) % QN;
  pthread_mutex_unlock(&qlk);
  RET32(n);
}
HM_FN(I_XNextEvent) {
  for (;;) {
    pump();
    pthread_mutex_lock(&qlk);
    if (qh != qt) {
      memcpy(ARGP(1), q[qh], 96);
      qh = (qh + 1) % QN;
      pthread_mutex_unlock(&qlk);
      RET32(0);
    }
    pthread_mutex_unlock(&qlk);
    SDL_Delay(1);
  }
}
