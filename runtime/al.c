/* OpenAL (the subset the game uses) mixed on SDL2 audio, and vorbisfile on stb_vorbis.
 * Used: buffers (MONO/STEREO 8/16), sources with AL_BUFFER, AL_LOOPING, AL_GAIN, buffer queues
 * (music streaming), AL_SOURCE_STATE / AL_BUFFERS_QUEUED / AL_BUFFERS_PROCESSED. No pitch, no 3D. */
#define _GNU_SOURCE
#include "rt.h"
#include <SDL2/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define STB_VORBIS_HEADER_ONLY
#include "third_party/stb_vorbis.c"

#define MIX_RATE 44100
#define MAXB 4096
#define MAXS 256
#define MAXQ 16

enum { AL_INITIAL = 0x1011, AL_PLAYING = 0x1012, AL_PAUSED = 0x1013, AL_STOPPED = 0x1014 };

typedef struct { float *pcm; u32 frames, rate; int used; } Buf;       /* stereo float */
typedef struct {
  int used, state, looping;
  int streaming, starved;               /* buffers came through alSourceQueueBuffers / ran out of queued data */
  float gain;
  u32 q[MAXQ]; int nq, cur, processed; /* queue of buffer ids; cur = playing index */
  double pos;                         /* frame position in q[cur] (source rate) */
} Src;

static Buf bufs[MAXB];
static Src srcs[MAXS];
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioDeviceID dev;
static u32 underruns, underruns_logged;   /* music stream ran dry (mixer thread) / reported (game thread) */

/* ---- mixer ------------------------------------------------------------------------------------- */

/* Output lateness: gaps between callbacks well beyond one buffer mean the sound card ran out (a skip). */
static u32 late_n, late_logged, late_max_ms;

/* HM_TRACE_AL=1: every source/stream call from the game thread with a millisecond timestamp; a run of identical
 * lines prints once plus a repeat count (diagnosis of music that restarts). */
static int atrace_on = -1;
static char atrace_last[160];
static u32 atrace_rep;
static void atrace(const char *fmt, ...) {
  if (atrace_on < 0) atrace_on = getenv("HM_TRACE_AL") != NULL;
  if (!atrace_on) return;
  char m[160];
  va_list ap; va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
  if (!strcmp(m, atrace_last)) { atrace_rep++; return; }
  if (atrace_rep) fprintf(stderr, "al:        (previous line %u more time(s))\n", atrace_rep);
  atrace_rep = 0;
  memcpy(atrace_last, m, sizeof m);
  fprintf(stderr, "al: %8u %s\n", SDL_GetTicks(), m);
}
static void mix(void *ud, Uint8 *stream, int len) {
  (void)ud;
  float *out = (float *)stream;
  int frames = len / 8;
  static u32 last;
  u32 now = SDL_GetTicks();
  if (last) {
    u32 gap = (u32)(now - last), budget = (u32)(frames * 1000 / MIX_RATE);
    if (gap > 2 * budget + 10) { late_n++; if (gap > late_max_ms) late_max_ms = gap; }
  }
  last = now;
  memset(out, 0, (size_t)len);
  pthread_mutex_lock(&lk);
  for (int s = 1; s < MAXS; s++) {
    Src *src = &srcs[s];
    if (!src->used || src->state != AL_PLAYING || src->nq == 0) continue;
    if (src->starved && src->cur >= src->nq) continue;   /* still waiting for the game to queue more */
    src->starved = 0;
    for (int f = 0; f < frames; f++) {
      if (src->cur >= src->nq) {
        if (src->streaming) { src->starved = 1; underruns++; break; }
        src->state = AL_STOPPED;
        break;
      }
      Buf *b = &bufs[src->q[src->cur]];
      if (!b->used || !b->frames) { src->cur++; src->processed++; src->pos = 0; f--; continue; }
      u32 i = (u32)src->pos;
      if (i >= b->frames) {
        src->pos -= b->frames;
        if (src->looping && src->nq == 1) continue;
        src->cur++; src->processed++;
        if (src->cur >= src->nq) {
          if (src->looping) { src->cur = 0; src->processed = 0; continue; }
          if (src->streaming) {
            /* A music stream ran dry (the game's main thread fell behind). OpenAL would stop the source, and the
             * game's restart then replays the chunks still queued: a stuck few-second loop on a busy handheld.
             * Stay PLAYING and wait silently for the next queued chunk instead. */
            src->starved = 1;
            underruns++;
            break;
          }
          src->state = AL_STOPPED;
          break;
        }
        f--;
        continue;
      }
      double t = src->pos - i;
      u32 j = i + 1 < b->frames ? i + 1 : i;
      float l = (float)(b->pcm[2 * i] * (1 - t) + b->pcm[2 * j] * t);
      float r = (float)(b->pcm[2 * i + 1] * (1 - t) + b->pcm[2 * j + 1] * t);
      out[2 * f] += l * src->gain;
      out[2 * f + 1] += r * src->gain;
      src->pos += (double)b->rate / MIX_RATE;
    }
  }
  pthread_mutex_unlock(&lk);
  for (int k = 0; k < frames * 2; k++) out[k] = out[k] > 1.f ? 1.f : out[k] < -1.f ? -1.f : out[k];
}

/* ---- ALC --------------------------------------------------------------------------------------- */

HM_FN(I_alcOpenDevice) {
  static u32 d;
  if (d) RET32(d);
  if (SDL_InitSubSystem(SDL_INIT_AUDIO)) { fprintf(stderr, "hm: SDL audio: %s\n", SDL_GetError()); RET32(0); }
  extern void hm_crash_handlers_install(void);
  hm_crash_handlers_install();
  SDL_AudioSpec want = { 0 }, have;
  want.freq = MIX_RATE; want.format = AUDIO_F32SYS; want.channels = 2; want.samples = 1024; want.callback = mix;
  dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
  if (!dev) { fprintf(stderr, "hm: SDL_OpenAudioDevice: %s\n", SDL_GetError()); RET32(0); }
  SDL_PauseAudioDevice(dev, 0);
  d = hm_malloc(16);
  RET32(d);
}
HM_FN(I_alcCloseDevice) { if (dev) SDL_CloseAudioDevice(dev); dev = 0; RET32(1); }
HM_FN(I_alcCreateContext) { static u32 c; if (!c) c = hm_malloc(16); RET32(c); }
HM_FN(I_alcDestroyContext) { RET32(0); }
HM_FN(I_alcMakeContextCurrent) { RET32(1); }
HM_FN(I_alGetError) { RET32(0); }

/* ---- buffers ----------------------------------------------------------------------------------- */

HM_FN(I_alGenBuffers) {
  pthread_mutex_lock(&lk);
  for (u32 n = 0; n < ARG(0); n++) {
    u32 id = 1;
    while (id < MAXB && bufs[id].used) id++;
    if (id == MAXB) hm_die("out of AL buffers");
    bufs[id] = (Buf){ NULL, 0, MIX_RATE, 1 };
    L32(ARG(1) + 4 * n) = id;
  }
  pthread_mutex_unlock(&lk);
  RET32(0);
}
HM_FN(I_alDeleteBuffers) {
  pthread_mutex_lock(&lk);
  for (u32 n = 0; n < ARG(0); n++) {
    u32 id = L32(ARG(1) + 4 * n);
    if (id && id < MAXB) { free(bufs[id].pcm); bufs[id] = (Buf){ 0 }; }
  }
  pthread_mutex_unlock(&lk);
  RET32(0);
}
/* alBufferData(buffer, format, data, size, freq) */
HM_FN(I_alBufferData) {
  u32 id = ARG(0), fmt = ARG(1), size = ARG(3), rate = ARG(4);
  if (!id || id >= MAXB) RET32(0);
  int ch = (fmt == 0x1102 || fmt == 0x1103) ? 2 : 1, bits = (fmt == 0x1101 || fmt == 0x1103) ? 16 : 8;
  u32 frames = size / (u32)(ch * bits / 8);
  float *p = malloc((size_t)frames * 2 * sizeof(float) + 8);
  const u8 *d = ARGP(2);
  for (u32 f = 0; f < frames; f++) {
    for (int c = 0; c < 2; c++) {
      int cc = ch == 2 ? c : 0;
      float v = bits == 16 ? (float)(s16)(d[2 * (f * ch + cc)] | d[2 * (f * ch + cc) + 1] << 8) / 32768.f
                           : (float)((int)d[f * ch + cc] - 128) / 128.f;
      p[2 * f + c] = v;
    }
  }
  pthread_mutex_lock(&lk);
  free(bufs[id].pcm);
  bufs[id].pcm = p; bufs[id].frames = frames; bufs[id].rate = rate ? rate : MIX_RATE;
  pthread_mutex_unlock(&lk);
  RET32(0);
}

/* ---- sources ----------------------------------------------------------------------------------- */

HM_FN(I_alGenSources) {
  pthread_mutex_lock(&lk);
  for (u32 n = 0; n < ARG(0); n++) {
    u32 id = 1;
    while (id < MAXS && srcs[id].used) id++;
    if (id == MAXS) hm_die("out of AL sources");
    srcs[id] = (Src){ .used = 1, .state = AL_INITIAL, .gain = 1.f };
    L32(ARG(1) + 4 * n) = id;
  }
  pthread_mutex_unlock(&lk);
  if (ARG(0)) atrace("gen sources %u (first %u)", ARG(0), L32(ARG(1)));
  RET32(0);
}
HM_FN(I_alDeleteSources) {
  pthread_mutex_lock(&lk);
  for (u32 n = 0; n < ARG(0); n++) { u32 id = L32(ARG(1) + 4 * n); if (id && id < MAXS) srcs[id] = (Src){ 0 }; }
  pthread_mutex_unlock(&lk);
  if (ARG(0)) atrace("delete sources %u (first %u)", ARG(0), L32(ARG(1)));
  RET32(0);
}
static Src *src_of(u32 id) { return id && id < MAXS && srcs[id].used ? &srcs[id] : NULL; }

/* AL_LOOPING 0x1007, AL_BUFFER 0x1009 */
static u32 rebind_refused;
HM_FN(I_alSourcei) {
  pthread_mutex_lock(&lk);
  Src *s = src_of(ARG(0));
  int refused = 0;
  if (s) {
    if (ARG(1) == 0x1007) s->looping = ARG(2) != 0;
    else if (ARG(1) == 0x1009) {
      /* OpenAL refuses AL_BUFFER on a PLAYING or PAUSED source (AL_INVALID_OPERATION) and the sound plays on.
       * Accepting it restarted the music from the top every time the game re-set the buffer. */
      if (s->state == AL_PLAYING || s->state == AL_PAUSED) refused = 1;
      else {   /* a single static buffer: a one-shot sound must report STOPPED at its end */
        s->nq = ARG(2) ? 1 : 0; s->q[0] = ARG(2); s->cur = 0; s->processed = 0; s->pos = 0;
        s->streaming = 0; s->starved = 0;
      }
    }
  }
  int st = s ? s->state : 0, nq = s ? s->nq : -1;
  pthread_mutex_unlock(&lk);
  if (s && (ARG(1) == 0x1009 || s->streaming || nq > 0))
    atrace("src %u %s %u (state %x nq %d)%s", ARG(0), ARG(1) == 0x1009 ? "buffer" : ARG(1) == 0x1007 ? "looping" : "param?",
           ARG(2), st, nq, refused ? " REFUSED" : "");
  if (refused && (++rebind_refused & (rebind_refused - 1)) == 0)   /* log at 1, 2, 4, 8, ... */
    fprintf(stderr, "hm: audio: AL_BUFFER on a playing source refused %u time(s) (source %u, buffer %u)\n",
            rebind_refused, ARG(0), ARG(2));
  RET32(0);
}
/* AL_GAIN 0x100A */
HM_FN(I_alSourcef) {
  pthread_mutex_lock(&lk);
  Src *s = src_of(ARG(0));
  if (s && ARG(1) == 0x100A) s->gain = ARGF(2);
  pthread_mutex_unlock(&lk);
  RET32(0);
}
HM_FN(I_alSourcePlay) {
  pthread_mutex_lock(&lk);
  Src *s = src_of(ARG(0));
  int st = 0, nq = -1, cur = -1, strm = 0, lp = 0;
  if (s) {
    st = s->state; nq = s->nq; cur = s->cur; strm = s->streaming; lp = s->looping;
    if (s->state != AL_PLAYING && s->state != AL_PAUSED) { s->cur = 0; s->processed = 0; s->pos = 0; }
    s->state = AL_PLAYING;
  }
  pthread_mutex_unlock(&lk);
  if (s && (strm || lp)) atrace("play src %u (was %x, nq %d cur %d%s%s)", ARG(0), st, nq, cur, strm ? ", stream" : "", lp ? ", looping" : "");
  RET32(0);
}
HM_FN(I_alSourceStop) {
  pthread_mutex_lock(&lk);
  Src *s = src_of(ARG(0));
  int st = 0, strm = 0, lp = 0;
  if (s) { st = s->state; strm = s->streaming; lp = s->looping; s->state = AL_STOPPED; s->processed = s->nq; s->cur = s->nq; }
  pthread_mutex_unlock(&lk);
  if (s && (strm || lp)) atrace("stop src %u (was %x%s%s)", ARG(0), st, strm ? ", stream" : "", lp ? ", looping" : "");
  RET32(0);
}
HM_FN(I_alSourceQueueBuffers) {
  pthread_mutex_lock(&lk);
  Src *s = src_of(ARG(0));
  if (s) s->streaming = 1;
  u32 dropped = 0;
  for (u32 n = 0; s && n < ARG(1); n++) { if (s->nq < MAXQ) s->q[s->nq++] = L32(ARG(2) + 4 * n); else dropped++; }
  u32 u = underruns;
  pthread_mutex_unlock(&lk);
  atrace("queue src %u +%u%s", ARG(0), ARG(1), dropped ? " (QUEUE FULL, dropped)" : "");
  if (u != underruns_logged) {   /* report from the game thread, never from the audio callback */
    fprintf(stderr, "hm: audio: music stream ran dry %u time(s) so far (game thread behind)\n", u);
    underruns_logged = u;
  }
  if (late_n != late_logged) {
    fprintf(stderr, "hm: audio: output callback late %u time(s) so far, worst gap %u ms (sound card starved)\n", late_n, late_max_ms);
    late_logged = late_n;
  }
  RET32(0);
}
HM_FN(I_alSourceUnqueueBuffers) {
  pthread_mutex_lock(&lk);
  Src *s = src_of(ARG(0));
  u32 n = ARG(1);
  if (s) {
    if ((int)n > s->processed) n = (u32)s->processed;
    for (u32 i = 0; i < n; i++) L32(ARG(2) + 4 * i) = s->q[i];
    memmove(s->q, s->q + n, (size_t)(s->nq - (int)n) * sizeof s->q[0]);
    s->nq -= (int)n; s->cur -= (int)n; s->processed -= (int)n;
    if (s->cur < 0) s->cur = 0;
  }
  pthread_mutex_unlock(&lk);
  RET32(0);
}
/* AL_SOURCE_STATE 0x1010, AL_BUFFERS_QUEUED 0x1015, AL_BUFFERS_PROCESSED 0x1016 */
HM_FN(I_alGetSourcei) {
  pthread_mutex_lock(&lk);
  Src *s = src_of(ARG(0));
  u32 v = 0;
  if (s) {
    if (ARG(1) == 0x1010) v = (u32)s->state;
    else if (ARG(1) == 0x1015) v = (u32)s->nq;
    else if (ARG(1) == 0x1016) v = (u32)s->processed;
  } else if (ARG(1) == 0x1010) v = AL_STOPPED;
  pthread_mutex_unlock(&lk);
  L32(ARG(2)) = v;
  RET32(0);
}

/* ---- vorbisfile on stb_vorbis ---------------------------------------------------------------------
 * ov_open_callbacks(datasource, vf, initial, ibytes, {read, seek, close, tell} by value):
 * the whole stream is read once through the guest read callback, then decoded from memory.
 * The guest OggVorbis_File keeps our handle in its first word. */

typedef struct { stb_vorbis *v; u8 *data; u32 info; int channels; u32 rate; u32 ds, readf; } Ogg;   /* ds/readf: guest data source + read callback */
#define MAXOGG 64
static Ogg oggs[MAXOGG];
#define OV_ENOTVORBIS (-132)

/* Pull everything the guest read callback still has (from the data source's current position to its end). */
static u8 *read_rest(u32 readf, u32 ds, u32 esp, const u8 *initial, u32 ibytes, size_t *len) {
  size_t cap = 1 << 20, n = 0;
  u8 *data = malloc(cap);
  if (initial && ibytes) { if (ibytes > cap) { cap = ibytes; data = realloc(data, cap); } memcpy(data, initial, ibytes); n = ibytes; }
  u32 chunk = 64 << 10, gbuf = hm_malloc(chunk);
  for (;;) {
    u32 a[4] = { gbuf, 1, chunk, ds };
    u32 got = (u32)hm_gcall(readf, esp, 4, a);
    if (!got || got > chunk) break;
    if (n + got > cap) { while (n + got > cap) cap *= 2; data = realloc(data, cap); }
    memcpy(data + n, G(gbuf), got);
    n += got;
  }
  hm_free(gbuf);
  *len = n;
  return data;
}
HM_FN(I_ov_open_callbacks) {
  u32 ds = ARG(0), vf = ARG(1), initial = ARG(2), ibytes = ARG(3), readf = ARG(4);
  size_t n;
  u8 *data = read_rest(readf, ds, esp, initial ? G(initial) : NULL, initial ? ibytes : 0, &n);
  int err = 0;
  stb_vorbis *v = stb_vorbis_open_memory(data, (int)n, &err, NULL);
  if (!v) { free(data); fprintf(stderr, "hm: stb_vorbis open failed (%d), %zu bytes\n", err, n); RET32((u32)OV_ENOTVORBIS); }
  int h = 1;
  while (h < MAXOGG && oggs[h].v) h++;
  if (h == MAXOGG) hm_die("too many open Ogg streams");
  stb_vorbis_info in = stb_vorbis_get_info(v);
  oggs[h] = (Ogg){ v, data, 0, in.channels, in.sample_rate, ds, readf };
  L32(vf) = 0x4f470000u | (u32)h;
  atrace("ogg %d open, %zu bytes, %.1f s", h, n, (double)stb_vorbis_stream_length_in_samples(v) / in.sample_rate);
  RET32(0);
}
static Ogg *ogg_of(u32 vf) {
  u32 w = L32(vf);
  if ((w & 0xffff0000u) != 0x4f470000u || (w & 0xffff) >= MAXOGG || !oggs[w & 0xffff].v) return NULL;
  return &oggs[w & 0xffff];
}
/* vorbis_info, i386: version, channels, rate, bitrate_upper/nominal/lower/window, codec_setup */
HM_FN(I_ov_info) {
  Ogg *o = ogg_of(ARG(0));
  if (!o) RET32(0);
  if (!o->info) {
    o->info = hm_malloc(32);
    memset(G(o->info), 0, 32);
    L32(o->info + 4) = (u32)o->channels;
    L32(o->info + 8) = o->rate;
  }
  RET32(o->info);
}
/* ov_read(vf, buffer, length, bigendianp, word, sgned, bitstream*) -> bytes (16-bit signed LE) */
HM_FN(I_ov_read) {
  Ogg *o = ogg_of(ARG(0));
  if (!o) RET32((u32)-1);
  int ch = o->channels, len = (s32)ARG(2);
  int frames = stb_vorbis_get_samples_short_interleaved(o->v, ch, (short *)ARGP(1), len / 2);
  if (frames <= 0) {
    /* End of this link. libvorbisfile then keeps reading the data source, and data found there is the next link of
     * a chained stream. The game loops music exactly that way: at the end it rewinds its own reader to byte 0 and
     * calls ov_read again. Without this the song never restarted and the game re-queued its last two chunks
     * (stale data) forever: the stuck "starting over" loop. */
    size_t n;
    u8 *more = read_rest(o->readf, o->ds, esp, NULL, 0, &n);
    stb_vorbis *nv = NULL;
    int err = 0;
    if (n) nv = stb_vorbis_open_memory(more, (int)n, &err, NULL);
    if (nv) {
      stb_vorbis_close(o->v);
      free(o->data);
      o->v = nv; o->data = more;
      atrace("ogg %d end of link: %zu more bytes from the data source, next link", (int)(o - oggs), n);
      frames = stb_vorbis_get_samples_short_interleaved(o->v, ch, (short *)ARGP(1), len / 2);
    } else {
      free(more);
      atrace("ogg %d read: end of stream at %.1f s (%zu more bytes%s)", (int)(o - oggs),
             (double)stb_vorbis_get_sample_offset(o->v) / o->rate, n, n ? ", not Vorbis" : "");
    }
  }
  if (frames < 0) frames = 0;
  if (ARG(6)) L32(ARG(6)) = 0;
  RET32((u32)(frames * ch * 2));
}
HM_FN(I_ov_time_seek) {
  Ogg *o = ogg_of(ARG(0));
  if (!o) RET32((u32)-1);
  double t = ARGD(1);
  int ok = stb_vorbis_seek(o->v, (unsigned)(t * o->rate));
  fprintf(stderr, "hm: audio: ogg %d seek to %.3f s -> %s (now at sample %u)\n", (int)(o - oggs), t, ok ? "ok" : "FAILED",
          stb_vorbis_get_sample_offset(o->v));
  RET32(ok ? 0 : (u32)-1);
}
HM_FN(I_ov_clear) {
  Ogg *o = ogg_of(ARG(0));
  if (o) {
    atrace("ogg %d close at %.1f s", (int)(o - oggs), (double)stb_vorbis_get_sample_offset(o->v) / o->rate);
    stb_vorbis_close(o->v);
    free(o->data);
    if (o->info) hm_free(o->info);
    *o = (Ogg){ 0 };
  }
  L32(ARG(0)) = 0;
  RET32(0);
}
