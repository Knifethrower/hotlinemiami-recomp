/* hmsplash: progress screen for the one-time on-device build (tools/setup), drawn over the build.
 *   hmsplash <gamedata dir> <setup_log.txt> <setup pid>
 * Everything it shows comes from the player's own game files at run time: the logo is cropped from the game's
 * splash image and the text uses the game's menu font (both from HotlineMiami_GL.wad), and the title music plays
 * from HorseSteppin.ogg. The port ships none of them.
 * Progress comes from the lines hmlift and tools/setup append to setup_log.txt (only lines written after start).
 * Exits on "Build finished." (0), "SETUP FAILED" (1, after showing the reason), or when the setup process is gone.
 * Kept cheap: redraws 4 times a second, music decoded in the audio callback; the launcher runs it niced. */
#include <SDL2/SDL.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../runtime/third_party/stb_vorbis.c"

typedef unsigned char u8;
typedef unsigned int u32;

/* ---- game files -------------------------------------------------------------------------------------- */

/* HotlineMiami_GL.wad: u32 header size, u32 count, per entry u32 name length, name, u32 size, u32 offset
 * (the data starts at the header size value, the end of the table; offsets count from there). */
static u8 *wad_read(const char *wad, const char *want, u32 *len) {
  FILE *f = fopen(wad, "rb");
  if (!f) return NULL;
  u32 hs = 0, n = 0;
  u8 *out = NULL;
  if (fread(&hs, 4, 1, f) != 1 || fread(&n, 4, 1, f) != 1) goto done;
  for (u32 i = 0; i < n; i++) {
    u32 nl = 0, size = 0, off = 0;
    char name[512];
    if (fread(&nl, 4, 1, f) != 1 || nl >= sizeof name || fread(name, 1, nl, f) != nl) goto done;
    name[nl] = 0;
    if (fread(&size, 4, 1, f) != 1 || fread(&off, 4, 1, f) != 1) goto done;
    if (strcmp(name, want)) continue;
    out = malloc(size ? size : 1);
    if (fseek(f, (long)hs + (long)off, SEEK_SET) || fread(out, 1, size, f) != size) { free(out); out = NULL; goto done; }
    *len = size;
    break;
  }
done:
  fclose(f);
  return out;
}

/* A Phyre texture keeps its pixels at the very end of the file, rows bottom-up (GL order): copy them top-down. */
static u8 *phyre_pixels(const u8 *file, u32 len, int w, int h, int bpp) {
  u32 need = (u32)(w * h * bpp);
  if (len < need) return NULL;
  const u8 *px = file + len - need;
  u8 *out = malloc(need);
  for (int y = 0; y < h; y++) memcpy(out + (size_t)y * w * bpp, px + (size_t)(h - 1 - y) * w * bpp, (size_t)w * bpp);
  return out;
}

/* ---- font: AngelCode BMFont XML + one-channel 256x256 page ---------------------------------------------- */

typedef struct { int x, y, w, h, xo, yo, adv, ok; } Glyph;
static Glyph glyphs[128];
static int line_h = 23;
static SDL_Texture *font_tex;

static int attr(const char *line, const char *key) {
  char k[32];
  snprintf(k, sizeof k, " %s=\"", key);
  const char *p = strstr(line, k);
  return p ? atoi(p + strlen(k)) : 0;
}
static void font_load(SDL_Renderer *r, const char *wad) {
  u32 flen = 0, tlen = 0;
  char *fnt = (char *)wad_read(wad, "Fonts/fntMenu.fnt", &flen);
  u8 *tex = wad_read(wad, "GL/Fonts/fntMenu_0.png.phyre", &tlen);
  if (!fnt || !tex) { free(fnt); free(tex); return; }
  fnt = realloc(fnt, flen + 1);
  fnt[flen] = 0;
  for (char *line = strtok(fnt, "\n"); line; line = strtok(NULL, "\n")) {
    if (strstr(line, "<common ")) line_h = attr(line, "lineHeight");
    if (!strstr(line, "<char ")) continue;
    int id = attr(line, "id");
    if (id < 0 || id >= 128) continue;
    glyphs[id] = (Glyph){ attr(line, "x"), attr(line, "y"), attr(line, "width"), attr(line, "height"),
                          attr(line, "xoffset"), attr(line, "yoffset"), attr(line, "xadvance"), 1 };
  }
  u8 *a = phyre_pixels(tex, tlen, 256, 256, 1);
  if (a) {
    u8 *rgba = malloc(256 * 256 * 4);
    for (int i = 0; i < 256 * 256; i++) { rgba[4 * i] = rgba[4 * i + 1] = rgba[4 * i + 2] = 255; rgba[4 * i + 3] = a[i]; }
    font_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, 256, 256);
    SDL_UpdateTexture(font_tex, NULL, rgba, 256 * 4);
    SDL_SetTextureBlendMode(font_tex, SDL_BLENDMODE_BLEND);
    free(rgba);
    free(a);
  }
  free(fnt);
  free(tex);
}
static int text_w(const char *s, float sc) {
  int w = 0;
  for (; *s; s++) { int c = (u8)*s; w += c < 128 && glyphs[c].ok ? glyphs[c].adv : glyphs[' '].adv; }
  return (int)(w * sc);
}
static void text(SDL_Renderer *r, const char *s, int cx, int y, float sc, u8 cr, u8 cg, u8 cb) {
  if (!font_tex) return;
  int ow, oh;   /* any line wider than the screen is shrunk to fit (square and narrow screens) */
  SDL_GetRendererOutputSize(r, &ow, &oh);
  if (text_w(s, sc) > ow * .94f) sc *= ow * .94f / text_w(s, sc);
  SDL_SetTextureColorMod(font_tex, cr, cg, cb);
  float x = cx - text_w(s, sc) / 2.f;
  for (; *s; s++) {
    int c = (u8)*s;
    Glyph *g = c < 128 && glyphs[c].ok ? &glyphs[c] : &glyphs[' '];
    if (g->w > 1) {
      SDL_Rect src = { g->x, g->y, g->w, g->h };
      SDL_Rect dst = { (int)(x + g->xo * sc), (int)(y + g->yo * sc), (int)(g->w * sc + .5f), (int)(g->h * sc + .5f) };
      SDL_RenderCopy(r, font_tex, &src, &dst);
    }
    x += g->adv * sc;
  }
}

/* ---- logo: the title art at the top of the game's 1920x1080 splash image --------------------------------- */

static SDL_Texture *logo_tex;
static int logo_w, logo_h;
static void logo_load(SDL_Renderer *r, const char *wad) {
  u32 len = 0;
  u8 *f = wad_read(wad, "GL/Assets/GL/splash.png.phyre", &len);
  if (!f) { fprintf(stderr, "hmsplash: no splash image in %s\n", wad); return; }
  const int W = 1920, H = 1080;
  u8 *px = phyre_pixels(f, len, W, H, 4);
  free(f);
  if (!px) return;
  /* Rows with something lit, from the top, until a 20-row gap after the logo (the save notice follows). */
  int top = -1, bot = -1, left = W, right = -1, gap = 0;
  for (int y = 0; y < H / 2; y++) {
    int lit = 0;
    for (int x = 0; x < W; x++) {
      const u8 *p = px + ((size_t)y * W + x) * 4;
      int m = p[0] > p[1] ? p[0] : p[1];
      if (p[2] > m) m = p[2];
      if (m > 40) { lit = 1; if (x < left) left = x; if (x > right) right = x; }
    }
    if (lit) { if (top < 0) top = y; bot = y; gap = 0; }
    else if (top >= 0 && ++gap >= 20) break;
  }
  if (top >= 0 && right > left) {
    top = top > 8 ? top - 8 : 0; bot = bot + 8 < H ? bot + 8 : H - 1;
    left = left > 8 ? left - 8 : 0; right = right + 8 < W ? right + 8 : W - 1;
    logo_w = right - left + 1; logo_h = bot - top + 1;
    logo_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, logo_w, logo_h);
    SDL_UpdateTexture(logo_tex, NULL, px + ((size_t)top * W + left) * 4, W * 4);
    SDL_SetTextureBlendMode(logo_tex, SDL_BLENDMODE_BLEND);
    fprintf(stderr, "hmsplash: logo %dx%d at %d,%d%s\n", logo_w, logo_h, left, top, logo_tex ? "" : " (texture failed)");
    if (!logo_tex) fprintf(stderr, "hmsplash: %s\n", SDL_GetError());
  } else fprintf(stderr, "hmsplash: no logo found in the splash image\n");
  free(px);
}

/* ---- music: the title track, looped, faded in and out --------------------------------------------------- */

static stb_vorbis *ogg;
static int ogg_ch;
static volatile float gain_target = 0.6f;
static float gain_now;
static void audio_cb(void *ud, Uint8 *stream, int len) {
  (void)ud;
  short *out = (short *)stream;
  int frames = len / (2 * ogg_ch), got = 0;
  while (got < frames) {
    int n = stb_vorbis_get_samples_short_interleaved(ogg, ogg_ch, out + got * ogg_ch, (frames - got) * ogg_ch);
    if (n <= 0) { stb_vorbis_seek_start(ogg); if (!got && n < 0) break; continue; }
    got += n;
  }
  float step = 1.f / (44100.f * 1.5f);   /* full fade in 1.5 s */
  for (int i = 0; i < frames; i++) {
    if (gain_now < gain_target) gain_now = gain_now + step > gain_target ? gain_target : gain_now + step;
    else if (gain_now > gain_target) gain_now = gain_now - 2 * step < gain_target ? gain_target : gain_now - 2 * step;
    for (int c = 0; c < ogg_ch; c++) out[i * ogg_ch + c] = (short)(out[i * ogg_ch + c] * gain_now);
  }
}
static SDL_AudioDeviceID music_start(const char *path) {
  int err = 0;
  ogg = stb_vorbis_open_filename(path, &err, NULL);
  if (!ogg) return 0;
  stb_vorbis_info in = stb_vorbis_get_info(ogg);
  ogg_ch = in.channels;
  SDL_AudioSpec want = { 0 }, have;
  want.freq = (int)in.sample_rate; want.format = AUDIO_S16SYS; want.channels = (Uint8)in.channels;
  want.samples = 4096; want.callback = audio_cb;
  SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);   /* SDL converts to the device format */
  if (dev) SDL_PauseAudioDevice(dev, 0);
  return dev;
}

/* ---- progress from setup_log.txt ------------------------------------------------------------------------ */

enum { PH_START, PH_GAMEFILES, PH_UNPACK, PH_LIFT, PH_COMPILE, PH_LINK, PH_DONE, PH_FAILED };
typedef struct { int phase, done, total, hot; char fail[160]; } Prog;   /* hot: C while the build waits to cool */

static void scan_log(const char *log, long from, Prog *p) {
  FILE *f = fopen(log, "rb");
  if (!f) return;
  fseek(f, from, SEEK_SET);
  char line[512];
  while (fgets(line, sizeof line, f)) {
    char *cr = strpbrk(line, "\r\n");
    if (cr) *cr = 0;
    int d, t;
    if (sscanf(line, "hmlift: cooling down: %d C", &d) == 1) p->hot = d > 0 ? d : 1;
    else if (strstr(line, "hmlift: cooled down")) p->hot = 0;
    else if (!strncmp(line, "Unpacking the game files", 24)) p->phase = PH_GAMEFILES;
    else if (!strncmp(line, "Unpacking the build tools", 25)) p->phase = PH_UNPACK;
    else if (strstr(line, "hmlift: lifting")) p->phase = PH_LIFT;
    else if (sscanf(line, "hmlift: compiling %d of %d", &d, &t) == 2) { p->phase = PH_COMPILE; p->total = t; p->done = t - d; }
    else if (sscanf(line, "hmlift: compiled %d/%d", &d, &t) == 2) { p->phase = PH_COMPILE; p->done = d; p->total = t; }
    else if (strstr(line, "hmlift: linking")) p->phase = PH_LINK;
    else if (!strncmp(line, "Build finished.", 15)) p->phase = PH_DONE;
    else if (!strncmp(line, "SETUP FAILED: ", 14)) { p->phase = PH_FAILED; snprintf(p->fail, sizeof p->fail, "%s", line + 14); }
    else if (strstr(line, "hmlift: error: ")) snprintf(p->fail, sizeof p->fail, "%s", strstr(line, "hmlift: error: ") + 15);
  }
  fclose(f);
}

/* Lifting about 10 % of the build, compiling 85 %, linking 5 %. */
static float fraction(const Prog *p) {
  switch (p->phase) {
  case PH_GAMEFILES: return .005f;
  case PH_UNPACK: return .01f;
  case PH_LIFT: return .03f;
  case PH_COMPILE: return .10f + (p->total ? .85f * p->done / p->total : 0);
  case PH_LINK: return .96f;
  case PH_DONE: return 1.f;
  default: return 0.f;
  }
}

/* ---- language picker after a finished build ------------------------------------------------------------
 * The game reads its language only from hotline.cfg (the original Qt launcher was the only place to pick one).
 * Numbers = the game's CLocalization::GetCurrentLanguage table: 1-7 by name, anything else English. (The wad's
 * text tables list an empty "Italian" before Japanese; the game never reads it.) 8 = KOREAN: the fan patch puts its
 * text in the English slot, so the launcher writes language=0 and marks conf/korean. The menu font is ASCII. */
static const char *lang_names[] = { "ENGLISH", "FRENCH", "PORTUGUESE BR", "SPANISH", "RUSSIAN", "GERMAN", "POLISH",
                                    "JAPANESE", "KOREAN" };
#define NLANG 9
#define LANG_ROWS 5
enum { IN_NONE, IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT, IN_OK };
static int stick_x, stick_y;   /* last left-stick direction, so a held stick moves once */
static int pick_input(const SDL_Event *e) {
  if (e->type == SDL_KEYDOWN) switch (e->key.keysym.sym) {
    case SDLK_UP: return IN_UP; case SDLK_DOWN: return IN_DOWN; case SDLK_LEFT: return IN_LEFT;
    case SDLK_RIGHT: return IN_RIGHT; case SDLK_RETURN: case SDLK_SPACE: return IN_OK; default: return IN_NONE; }
  if (e->type == SDL_CONTROLLERBUTTONDOWN) switch (e->cbutton.button) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return IN_UP; case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return IN_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return IN_LEFT; case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return IN_RIGHT;
    case SDL_CONTROLLER_BUTTON_A: case SDL_CONTROLLER_BUTTON_START: return IN_OK; default: return IN_NONE; }
  if (e->type == SDL_CONTROLLERAXISMOTION && e->caxis.axis <= SDL_CONTROLLER_AXIS_LEFTY) {
    int v = e->caxis.value > 20000 ? 1 : e->caxis.value < -20000 ? -1 : 0, *last = e->caxis.axis ? &stick_y : &stick_x;
    if (v == *last) return IN_NONE;
    *last = v;
    if (!v) return IN_NONE;
    return e->caxis.axis ? (v < 0 ? IN_UP : IN_DOWN) : (v < 0 ? IN_LEFT : IN_RIGHT);
  }
  if (e->type == SDL_CONTROLLERDEVICEADDED) SDL_GameControllerOpen(e->cdevice.which);
  return IN_NONE;
}

static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }

int main(int argc, char **argv) {
  if (argc < 4) { fprintf(stderr, "usage: hmsplash <gamedata> <setup_log.txt> <setup pid> [<language file> <current>]\n"); return 2; }
  const char *gd = argv[1], *log = argv[2];
  pid_t setup = (pid_t)atoi(argv[3]);
  const char *lang_file = argc > 4 ? argv[4] : NULL;   /* after a finished build: the picked language= number goes here */
  int sel = argc > 5 ? atoi(argv[5]) : 0, picking = 0;
  if (sel < 0 || sel >= NLANG) sel = 0;
  signal(SIGTERM, on_term);
  signal(SIGINT, on_term);
  struct stat st;
  long from = stat(log, &st) ? 0 : (long)st.st_size;   /* the log is appended across runs: read only new lines */

  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER)) { fprintf(stderr, "hmsplash: %s\n", SDL_GetError()); return 3; }
  SDL_DisplayMode dm;
  int ww = 640, wh = 480;
  if (!SDL_GetDesktopDisplayMode(0, &dm)) { ww = dm.w; wh = dm.h; }
  SDL_Window *win = SDL_CreateWindow("Hotline Miami setup", 0, 0, ww, wh, SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_SHOWN);
  SDL_Renderer *r = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED) : NULL;
  if (!r) { fprintf(stderr, "hmsplash: %s\n", SDL_GetError()); SDL_Quit(); return 3; }
  SDL_ShowCursor(SDL_DISABLE);
  SDL_GetRendererOutputSize(r, &ww, &wh);

  char wad[1024], music[1024];
  snprintf(wad, sizeof wad, "%s/HotlineMiami_GL.wad", gd);
  snprintf(music, sizeof music, "%s/HorseSteppin.ogg", gd);
  logo_load(r, wad);
  font_load(r, wad);
  SDL_AudioDeviceID adev = music_start(music);

  Prog p = { PH_START, 0, 0, 0, "" };
  Uint32 t0 = SDL_GetTicks(), end_at = 0, compile_t0 = 0;
  int compile_d0 = -1, rc = 0, tick = 0, late_loaded = 0;
  while (!stop) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      if (e.type == SDL_QUIT) stop = 1;
      int in = pick_input(&e);
      if (!picking || end_at || !in) continue;
      if (in == IN_UP && sel % LANG_ROWS) sel--;
      else if (in == IN_DOWN && sel % LANG_ROWS < LANG_ROWS - 1 && sel + 1 < NLANG) sel++;
      else if (in == IN_LEFT && sel >= LANG_ROWS) sel -= LANG_ROWS;
      else if (in == IN_RIGHT && sel + LANG_ROWS < NLANG) sel += LANG_ROWS;
      else if (in == IN_OK) {
        FILE *f = fopen(lang_file, "w");
        if (f) { fprintf(f, "%d\n", sel); fclose(f); }
        fprintf(stderr, "hmsplash: language %d (%s)\n", sel, lang_names[sel]);
        end_at = SDL_GetTicks() + 700; gain_target = 0;
      }
    }
    if (!picking && tick++ % 2 == 0) {   /* the log every 500 ms */
      /* from the GOG installer, setup first unpacks the game files: take the logo, font and music once they are there */
      if (!late_loaded && !font_tex && !stat(wad, &st) && !stat(music, &st)) {   /* once: music_start keeps its file */
        late_loaded = 1;
        if (!logo_tex) logo_load(r, wad);
        if (!font_tex) font_load(r, wad);
        if (!adev) adev = music_start(music);
      }
      p = (Prog){ PH_START, 0, 0, 0, "" };
      scan_log(log, from, &p);
      if (p.phase == PH_COMPILE && compile_d0 < 0) { compile_d0 = p.done; compile_t0 = SDL_GetTicks(); }
      if (!end_at && p.phase == PH_DONE) {
        if (lang_file) picking = 1;   /* the music keeps playing until a language is picked */
        else { end_at = SDL_GetTicks() + 1500; gain_target = 0; }
      }
      if (!end_at && p.phase == PH_FAILED) { end_at = SDL_GetTicks() + 10000; gain_target = 0; rc = 1; }
      if (!end_at && setup > 0 && kill(setup, 0) && p.phase != PH_DONE) { end_at = SDL_GetTicks() + 1000; gain_target = 0; rc = 1; }
    }
    if (end_at && SDL_GetTicks() >= end_at) break;

    /* layout from the output size: logo in the upper part, then status, bar, details */
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    float sc = wh / 480.f;   /* text scale from a 640x480 layout; narrower screens (720x720) by their width */
    if (ww / 640.f < sc) sc = ww / 640.f;
    if (logo_tex) {
      float s = (ww * .78f) / logo_w;
      if (logo_h * s > wh * .42f) s = wh * .42f / logo_h;
      SDL_Rect d = { (int)((ww - logo_w * s) / 2), (int)(wh * .06f), (int)(logo_w * s), (int)(logo_h * s) };
      SDL_RenderCopy(r, logo_tex, NULL, &d);
    }
    if (picking) {   /* two columns of languages under the title, the picked one pink */
      text(r, "CHOOSE A LANGUAGE", ww / 2, (int)(wh * .53f), sc, 255, 255, 255);
      float ls = sc * .8f;
      for (int i = 0; i < NLANG; i++) {
        int cx = i < LANG_ROWS ? ww * 3 / 10 : ww * 7 / 10, cy = (int)(wh * (.63f + .056f * (i % LANG_ROWS)));
        if (i == sel) text(r, lang_names[i], cx, cy, ls, 255, 40, 150);
        else text(r, lang_names[i], cx, cy, ls, 0, 220, 230);
      }
      const char *hint = "D-PAD: CHOOSE    A: START";
      float hs = sc * .7f;
      if (text_w(hint, hs) > ww * .94f) hs *= ww * .94f / text_w(hint, hs);
      text(r, hint, ww / 2, (int)(wh * .92f), hs, 200, 200, 215);
      SDL_RenderPresent(r);
      SDL_Delay(16);
      continue;
    }
    int ty = (int)(wh * .55f);
    text(r, p.phase == PH_FAILED ? "SETUP FAILED" : p.phase == PH_DONE ? "READY" : "BUILDING THE GAME FOR THIS DEVICE",
         ww / 2, ty, sc, p.phase == PH_FAILED ? 255 : 255, p.phase == PH_FAILED ? 80 : 255, p.phase == PH_FAILED ? 80 : 255);

    int bx = (int)(ww * .12f), bw = (int)(ww * .76f), by = (int)(wh * .67f), bh = (int)(wh * .035f) + 2;
    float fr = fraction(&p);
    SDL_Rect frame = { bx - 2, by - 2, bw + 4, bh + 4 }, fill = { bx, by, (int)(bw * fr), bh };
    SDL_SetRenderDrawColor(r, 0, 220, 230, 255);   /* cyan frame, pink fill */
    SDL_RenderDrawRect(r, &frame);
    SDL_SetRenderDrawColor(r, 255, 40, 150, 255);
    SDL_RenderFillRect(r, &fill);
    if (p.phase < PH_DONE) {   /* a moving highlight so the screen visibly lives between log lines */
      int sw = bw / 12, sx = bx + (int)((SDL_GetTicks() / 8) % (Uint32)(bw + sw)) - sw;
      SDL_Rect sh = { sx < bx ? bx : sx, by, sw, bh };
      if (sh.x + sh.w > bx + bw) sh.w = bx + bw - sh.x;
      if (sh.w > 0) { SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND); SDL_SetRenderDrawColor(r, 255, 255, 255, 40); SDL_RenderFillRect(r, &sh); }
    }

    char line[200], left[64] = "";
    Uint32 el = (SDL_GetTicks() - t0) / 1000;
    switch (p.phase) {
    case PH_START: snprintf(line, sizeof line, "STARTING"); break;
    case PH_GAMEFILES: snprintf(line, sizeof line, "UNPACKING THE GAME FILES"); break;
    case PH_UNPACK: snprintf(line, sizeof line, "UNPACKING THE BUILD TOOLS"); break;
    case PH_LIFT: snprintf(line, sizeof line, "READING THE GAME CODE"); break;
    case PH_COMPILE: snprintf(line, sizeof line, "COMPILING %d / %d", p.done, p.total); break;
    case PH_LINK: snprintf(line, sizeof line, "LINKING"); break;
    case PH_DONE: snprintf(line, sizeof line, "STARTING HOTLINE MIAMI"); break;
    default: snprintf(line, sizeof line, "%s", p.fail[0] ? p.fail : "SEE SETUP_LOG.TXT"); break;
    }
    if (p.hot && p.phase < PH_DONE) snprintf(line, sizeof line, "DEVICE AT %d C: WAITING FOR IT TO COOL DOWN", p.hot);
    text(r, line, ww / 2, by + bh + (int)(14 * sc), sc * .8f, 255, 255, 255);
    if (p.phase == PH_COMPILE && compile_d0 >= 0 && p.done - compile_d0 >= 3) {
      float per = (SDL_GetTicks() - compile_t0) / 1000.f / (p.done - compile_d0);
      int rest = (int)(per * (p.total - p.done)) + 30;
      snprintf(left, sizeof left, "  -  ABOUT %d MIN LEFT", (rest + 59) / 60);
    }
    snprintf(line, sizeof line, p.phase >= PH_DONE ? "%u:%02u" : "ONE-TIME STEP  -  %u:%02u%s", el / 60, el % 60, left);
    float bs = sc * .8f;   /* same size as the line above; shrink only if it would not fit the width */
    if (text_w(line, bs) > ww * .94f) bs *= ww * .94f / text_w(line, bs);
    text(r, line, ww / 2, (int)(wh * .85f), bs, 200, 200, 215);
    SDL_RenderPresent(r);
    SDL_Delay(250);
  }
  if (adev) { gain_target = 0; SDL_Delay(400); SDL_CloseAudioDevice(adev); }
  SDL_Quit();
  return rc;
}
