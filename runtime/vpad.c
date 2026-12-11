/* Virtual Xbox 360-style pad for the game's own joystick code, fed from SDL's game controller API
 * (which gets PortMaster's mapping for the handheld through SDL_GAMECONTROLLERCONFIG).
 *
 * The game (Phyre PInputDevicePadJoystick) opens /dev/input/js%i, reads JSIOCGAXMAP / JSIOCGBTNMAP and
 * 8-byte js_events; it only accepts buttons BTN_SOUTH..BTN_THUMBL and wants the D-pad as HAT0X/HAT0Y.
 * For rumble it finds the event device of js0 in /proc/bus/input/devices, checks EVIOCGBIT(EV_FF) for
 * FF_RUMBLE, uploads an i386 ff_effect with EVIOCSFF and plays it by writing an EV_FF input_event.
 * Handhelds often have no js node for their built-in pad, or report the D-pad as buttons, so the runtime
 * answers all of this itself: js0 + event99 + a matching /proc listing. HM_VPAD=0 = the firmware's devices. */
#define _GNU_SOURCE
#include "rt.h"
#include <SDL2/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define VEV_NUM 99
#define NBTN 11
#define NAX 8
enum { V_NONE, V_JS, V_EV };

static int enabled = -1;
static u8 kind[1024];
static SDL_GameController *gc;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;

/* xpad layout: buttons A B X Y LB RB BACK START GUIDE LS RS; axes LX LY LT RX RY RT HATX HATY */
static const u16 btn_code[NBTN] = { 0x130, 0x131, 0x133, 0x134, 0x136, 0x137, 0x13a, 0x13b, 0x13c, 0x13d, 0x13e };
static const SDL_GameControllerButton btn_sdl[NBTN] = {
  SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
  SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_BACK,
  SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_GUIDE, SDL_CONTROLLER_BUTTON_LEFTSTICK,
  SDL_CONTROLLER_BUTTON_RIGHTSTICK };
static const u8 ax_code[NAX] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x10, 0x11 };

/* js state of the open js0 */
static s16 last_btn[NBTN], last_ax[NAX];
static int need_init;

/* rumble: one uploaded effect is enough for this game */
static u16 ff_strong, ff_weak, ff_len;
static int pad_rumbles = 1;   /* cleared when SDL can't rumble the active controller */

/* Handhelds often have the rumble motor as its own input device (e.g. pm8xxx_vib_ffmemless on the Retroid
 * Pocket Classic) next to a gamepad without force feedback. Then the runtime drives that device directly:
 * the first input device with an FF line and no js handler. Host (aarch64/x86_64) ff_effect: the union is
 * 8-byte aligned, rumble strong/weak at 16/18, 48 bytes; input_event is 24 bytes. */
static int motor_fd = -2;     /* -2 = not looked for yet, -1 = none */
static s16 motor_id = -1;
static int motor_on;
static void motor_find(void) {
  motor_fd = -1;
  FILE *f = fopen("/proc/bus/input/devices", "r");
  if (!f) return;
  char line[256], name[128] = "", handlers[128] = "";
  int has_ff = 0;
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line, "N: Name=", 8)) { snprintf(name, sizeof name, "%s", line + 8); name[strcspn(name, "\n")] = 0; }
    else if (!strncmp(line, "H: Handlers=", 12)) snprintf(handlers, sizeof handlers, "%s", line + 12);
    else if (!strncmp(line, "B: FF=", 6)) has_ff = 1;
    else if (line[0] == '\n') {
      const char *ev = strstr(handlers, "event");
      if (has_ff && ev && !strstr(handlers, "js")) {
        char dev[64];
        snprintf(dev, sizeof dev, "/dev/input/event%d", atoi(ev + 5));
        motor_fd = open(dev, O_RDWR | O_CLOEXEC);
        fprintf(stderr, "hm: pad: rumble motor %s %s%s\n", name, dev, motor_fd < 0 ? " (could not open)" : "");
        if (motor_fd >= 0) break;
      }
      has_ff = 0; name[0] = handlers[0] = 0;
    }
  }
  fclose(f);
}
/* HM_RUMBLE_GPIO=<gpio value file>: an on/off motor (TrimUI Smart Pro / Brick under Knulli: gpio227, as
 * Knulli's knulli-rumble drives it); the launcher sets it. Then it is the only rumble output. */
static int gpio_fd = -2, gpio_state;
static void gpio_off_at_exit(void) { if (gpio_fd >= 0 && gpio_state && write(gpio_fd, "0", 1) < 0) {} }
static int gpio_on(void) {
  if (gpio_fd == -2) {
    const char *p = getenv("HM_RUMBLE_GPIO");
    gpio_fd = p && *p ? open(p, O_WRONLY | O_CLOEXEC) : -1;
    if (p && *p) fprintf(stderr, "hm: pad: rumble gpio %s%s\n", p, gpio_fd < 0 ? " (could not open)" : "");
    if (gpio_fd >= 0) atexit(gpio_off_at_exit);
  }
  return gpio_fd >= 0;
}
static void gpio_set(int on) {
  if (on == gpio_state) return;
  if (write(gpio_fd, on ? "1" : "0", 1) < 0) {}
  gpio_state = on;
}

static void motor_set(u16 s, u16 w, u16 len) {
  if (motor_fd == -2) motor_find();
  if (motor_fd < 0) return;
  u8 ev[24] = {0};
  u16 t = 0x15;
  if (!s && !w) {
    if (!motor_on || motor_id < 0) return;
    memcpy(ev + 16, &t, 2); memcpy(ev + 18, &motor_id, 2);   /* value 0 = stop */
    if (write(motor_fd, ev, sizeof ev) < 0) {}
    motor_on = 0;
    return;
  }
  u8 ef[48] = {0};
  u16 type = 0x50;                                           /* FF_RUMBLE */
  memcpy(ef, &type, 2); memcpy(ef + 2, &motor_id, 2);
  len = len ? len : 1000;
  memcpy(ef + 10, &len, 2); memcpy(ef + 16, &s, 2); memcpy(ef + 18, &w, 2);
  if (ioctl(motor_fd, 0x40304580 /* EVIOCSFF */, ef) < 0) return;
  memcpy(&motor_id, ef + 2, 2);
  s32 one = 1;                                               /* play on every update, as the game does */
  memcpy(ev + 16, &t, 2); memcpy(ev + 18, &motor_id, 2); memcpy(ev + 20, &one, 4);
  if (write(motor_fd, ev, sizeof ev) < 0) {}
  motor_on = 1;
}

static int on(void) {
  if (enabled < 0) {
    const char *e = getenv("HM_VPAD");
    enabled = !(e && *e == '0');
  }
  return enabled;
}

static void open_first(void) {
  if (gc) return;
  for (int i = 0; i < SDL_NumJoysticks(); i++)
    if (SDL_IsGameController(i) && (gc = SDL_GameControllerOpen(i))) {
      pad_rumbles = 1;
      fprintf(stderr, "hm: pad: %s\n", SDL_GameControllerName(gc));
      if (getenv("HM_RUMBLE_PROBE")) {   /* test: one short rumble on the active output when the pad opens */
        if (gpio_on()) { gpio_set(1); usleep(400000); gpio_set(0); fprintf(stderr, "hm: pad: rumble probe gpio\n"); }
        else {
          int rc = SDL_GameControllerRumble(gc, 0x8000, 0x8000, 400);
          fprintf(stderr, "hm: pad: rumble probe rc %d%s%s\n", rc, rc ? ": " : "", rc ? SDL_GetError() : "");
        }
      }
      return;
    }
}

#if SDL_VERSION_ATLEAST(2, 24, 0)
/* PC test (HM_VPAD_TEST=<fifo>): an SDL virtual game controller driven by lines from a FIFO:
 *   "btn <SDL button> 0|1"   "axis <SDL axis> <value>"
 * Its rumble callback logs what the game asks for. Not in device builds (older SDL headers). */
static SDL_Joystick *test_js;
static int test_rumble(void *ud, Uint16 lo, Uint16 hi) { (void)ud; fprintf(stderr, "vpad-test: rumble low %u high %u\n", lo, hi); return 0; }
static void *test_reader(void *p) {
  const char *fifo = p;
  char line[128];
  for (;;) {
    FILE *f = fopen(fifo, "r");
    if (!f) return NULL;
    while (fgets(line, sizeof line, f)) {
      int a, b;
      if (sscanf(line, "btn %d %d", &a, &b) == 2) SDL_JoystickSetVirtualButton(test_js, a, (Uint8)b);
      else if (sscanf(line, "axis %d %d", &a, &b) == 2) SDL_JoystickSetVirtualAxis(test_js, a, (Sint16)b);
      fprintf(stderr, "vpad-test: %s", line);
    }
    fclose(f);
  }
}
static void test_attach(void) {
  const char *fifo = getenv("HM_VPAD_TEST");
  if (!fifo) return;
  SDL_VirtualJoystickDesc d;
  SDL_zero(d);
  d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
  d.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
  d.naxes = SDL_CONTROLLER_AXIS_MAX;
  d.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
  d.name = "hm test pad";
  d.Rumble = test_rumble;
  int idx = SDL_JoystickAttachVirtualEx(&d);
  test_js = idx >= 0 ? SDL_JoystickOpen(idx) : NULL;
  if (!test_js) { fprintf(stderr, "vpad-test: attach failed: %s\n", SDL_GetError()); return; }
  pthread_t t;
  pthread_create(&t, NULL, test_reader, (void *)fifo);
  fprintf(stderr, "vpad-test: virtual controller attached, commands from %s\n", fifo);
}
#else
static void test_attach(void) {}
#endif

static void ensure_sdl(void) {
  static int done;
  if (done) return;
  done = 1;
  if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_HAPTIC))
    fprintf(stderr, "hm: pad: SDL game controller init failed: %s\n", SDL_GetError());
  extern void hm_crash_handlers_install(void);
  hm_crash_handlers_install();
  test_attach();
  open_first();
}

/* x11.c's event pump forwards controller hotplug here */
void hm_vpad_sdl_event(const SDL_Event *ev) {
  if (!on()) return;
  pthread_mutex_lock(&lk);
  if (ev->type == SDL_CONTROLLERDEVICEADDED) open_first();
  else if (ev->type == SDL_CONTROLLERDEVICEREMOVED && gc &&
           ev->cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc))) {
    SDL_GameControllerClose(gc);
    gc = NULL;
    open_first();
  }
  pthread_mutex_unlock(&lk);
}

/* Devices with fewer than two sticks (HM_AIM_MOVE=1, set by the launcher from PortMaster's ANALOG_STICKS):
 * the right stick is made from the walking direction (d-pad or left stick), so the player aims where they
 * walk. Holding L1 keeps the last aim while walking (strafe); L1 is not passed to the game in this mode (L2
 * still picks up: the game reads LB or LT for that). The game walks only on the left stick (the hat is for
 * menus), so the d-pad also drives the left stick while that stick is idle. PC test: the aim ignores a right
 * stick at 20000 and follows one at full length.
 * Turning on the spot: a d-pad press from rest toward a new direction only turns for the first TURN_MS, so a
 * short tap turns without walking; held longer it walks. A press in the direction already faced walks at once. */
#define AIM_MAG 32767   /* right-stick length fed to the game (HM_AIM_MAG overrides, for tuning) */
#define TURN_MS 150     /* HM_TURN_MS overrides */
static int aim_move = -1, aim_mag, turn_ms, dpad_was, turn_only;
static Uint32 dpad_t0;
static s16 aim_x, aim_y;
static void aim_from_move(s16 *b, s16 *a) {
  if (aim_move < 0) {
    const char *e = getenv("HM_AIM_MOVE"), *m = getenv("HM_AIM_MAG");
    aim_move = e && *e == '1';
    aim_mag = m ? atoi(m) : AIM_MAG;
    const char *t = getenv("HM_TURN_MS");
    turn_ms = t ? atoi(t) : TURN_MS;
    if (aim_move) fprintf(stderr, "hm: pad: aim follows movement (L1 holds aim), length %d\n", aim_mag);
  }
  if (!aim_move) return;
  int hold = b[4];
  b[4] = 0;
  float x = a[0], y = a[1];                                   /* the left stick, else the d-pad */
  int dpad = 0;
  if (x * x + y * y < 9000.f * 9000.f) {
    x = a[6]; y = a[7];
    if (x && y) { x *= .7071f; y *= .7071f; }
    dpad = x || y;
    a[0] = (s16)x; a[1] = (s16)y;
    if (dpad && !dpad_was) {                                  /* press from rest: turn first unless already facing */
      float l = sqrtf(x * x + y * y), al = sqrtf((float)aim_x * aim_x + (float)aim_y * aim_y);
      turn_only = !hold && !(al > 0 && (x * aim_x + y * aim_y) / (l * al) > .99f);
      dpad_t0 = SDL_GetTicks();
    }
    if (dpad && turn_only && SDL_GetTicks() - dpad_t0 < (Uint32)turn_ms) a[0] = a[1] = 0;
  }
  dpad_was = dpad;
  if ((x || y) && !hold) {
    float l = sqrtf(x * x + y * y);
    aim_x = (s16)(x / l * aim_mag);
    aim_y = (s16)(y / l * aim_mag);
  }
  a[3] = aim_x;
  a[4] = aim_y;
}

static void cur_state(s16 *b, s16 *a) {
  for (int i = 0; i < NBTN; i++) b[i] = gc ? SDL_GameControllerGetButton(gc, btn_sdl[i]) : 0;
  if (!gc) { memset(a, 0, NAX * sizeof *a); a[2] = a[5] = -32767; return; }
  a[0] = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX);
  a[1] = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY);
  a[3] = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX);
  a[4] = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY);
  /* triggers: SDL 0..32767 -> js -32767 (released) .. 32767 (pressed), as xpad reports them */
  a[2] = (s16)(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT) * 2 - 32767);
  a[5] = (s16)(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) * 2 - 32767);
  a[6] = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_LEFT) ? -32767
       : SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) ? 32767 : 0;
  a[7] = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_UP) ? -32767
       : SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_DOWN) ? 32767 : 0;
  aim_from_move(b, a);
}

/* /proc/bus/input/devices with only the virtual pad (the game looks up js0's event handler here) */
static int proc_listing(void) {
  int fd = memfd_create("hm-input-devices", 0);
  if (fd < 0) return -1;
  char s[512];
  int n = snprintf(s, sizeof s,
    "I: Bus=0003 Vendor=045e Product=028e Version=0114\n"
    "N: Name=\"Microsoft X-Box 360 pad\"\n"
    "P: Phys=hm-virtual-pad\n"
    "S: Sysfs=/devices/virtual/input/input%d\n"
    "U: Uniq=\n"
    "H: Handlers=event%d js0 \n"
    "B: PROP=0\n"
    "B: EV=20000b\n\n", VEV_NUM, VEV_NUM);
  if (write(fd, s, (size_t)n) != n) { close(fd); return -1; }
  lseek(fd, 0, SEEK_SET);
  return fd;
}

static int handle_fd(int k) {
  int fd = open("/dev/null", O_RDWR);
  if (fd >= 0 && fd < 1024) kind[fd] = (u8)k;
  else if (fd >= 0) { close(fd); fd = -1; errno = EMFILE; }
  return fd;
}

/* returns 1 if the path is ours; *ret = fd or -1 with errno set */
int hm_vpad_open(const char *path, int *ret) {
  if (!on()) return 0;
  if (!strncmp(path, "/dev/input/js", 13)) {
    pthread_mutex_lock(&lk);
    ensure_sdl();
    if (atoi(path + 13) != 0 || !gc) { *ret = -1; errno = ENOENT; }
    else {
      *ret = handle_fd(V_JS);
      need_init = 1;
    }
    pthread_mutex_unlock(&lk);
    return 1;
  }
  if (!strncmp(path, "/dev/input/event", 16)) {
    if (atoi(path + 16) != VEV_NUM) { *ret = -1; errno = ENOENT; return 1; }
    pthread_mutex_lock(&lk);
    ensure_sdl();
    *ret = gc ? handle_fd(V_EV) : (errno = ENOENT, -1);
    pthread_mutex_unlock(&lk);
    return 1;
  }
  if (!strcmp(path, "/proc/bus/input/devices")) {
    *ret = proc_listing();
    return 1;
  }
  return 0;
}

void hm_vpad_close(int fd) { if (fd >= 0 && fd < 1024) kind[fd] = V_NONE; }

static void put_event(u8 *o, u32 t, s16 v, u8 type, u8 num) {
  memcpy(o, &t, 4); memcpy(o + 4, &v, 2); o[6] = type; o[7] = num;
}

/* js read: pending changes as js_events; nothing new -> EAGAIN (the game opens js non-blocking) */
int hm_vpad_read(int fd, void *buf, u32 n, s64 *ret) {
  if (fd < 0 || fd >= 1024 || kind[fd] != V_JS) return 0;
  pthread_mutex_lock(&lk);
  if (!gc) { pthread_mutex_unlock(&lk); *ret = -1; errno = ENODEV; return 1; }
  s16 b[NBTN], a[NAX];
  cur_state(b, a);
  u8 *o = buf;
  u32 used = 0, t = SDL_GetTicks();
  for (int i = 0; i < NBTN && used + 8 <= n; i++)
    if (need_init || b[i] != last_btn[i]) { put_event(o + used, t, b[i], (u8)(0x01 | (need_init ? 0x80 : 0)), (u8)i); used += 8; last_btn[i] = b[i]; }
  for (int i = 0; i < NAX && used + 8 <= n; i++)
    if (need_init || a[i] != last_ax[i]) { put_event(o + used, t, a[i], (u8)(0x02 | (need_init ? 0x80 : 0)), (u8)i); used += 8; last_ax[i] = a[i]; }
  need_init = 0;
  pthread_mutex_unlock(&lk);
  if (!used) { *ret = -1; errno = EAGAIN; return 1; }
  *ret = used;
  return 1;
}

/* event99 write: EV_FF play (value > 0) / stop (0) of the uploaded rumble effect */
int hm_vpad_write(int fd, const void *buf, u32 n, s64 *ret) {
  if (fd < 0 || fd >= 1024 || kind[fd] != V_EV) return 0;
  const u8 *e = buf;
  if (n >= 16) {
    u16 type; s32 value;
    memcpy(&type, e + 8, 2); memcpy(&value, e + 12, 4);
    if (type == 0x15 /* EV_FF */) {
      pthread_mutex_lock(&lk);
      /* the game re-plays its effect every frame with the current strength */
      u16 s = value > 0 ? ff_strong : 0, w = value > 0 ? ff_weak : 0;
      static int trace = -1;
      static u16 last_s, last_w;
      if (trace < 0) trace = getenv("HM_TRACE_INPUT") != NULL;
      if (trace && (s != last_s || w != last_w))
        fprintf(stderr, "input: rumble strong %u weak %u len %u (%s)\n", s, w, ff_len,
                gpio_on() ? "gpio" : gc && pad_rumbles ? "pad" : motor_fd >= 0 ? "motor" : "none");
      last_s = s; last_w = w;
      if (gpio_on()) gpio_set(s || w);
      else {
        if (gc && pad_rumbles) {
          if (SDL_GameControllerRumble(gc, s, w, s || w ? (ff_len ? ff_len : 1000) : 0) < 0) pad_rumbles = 0;
        }
        if (!(gc && pad_rumbles)) motor_set(s, w, ff_len);
      }
      pthread_mutex_unlock(&lk);
    }
  }
  *ret = n;
  return 1;
}

int hm_vpad_ioctl(int fd, u32 req, void *arg, int *ret) {
  if (fd < 0 || fd >= 1024 || kind[fd] == V_NONE) return 0;
  *ret = 0;
  if (kind[fd] == V_JS) {
    switch (req) {
    case 0x80046a01: *(u32 *)arg = 0x020100; return 1;              /* JSIOCGVERSION */
    case 0x80016a11: *(u8 *)arg = NAX; return 1;                   /* JSIOCGAXES */
    case 0x80016a12: *(u8 *)arg = NBTN; return 1;                  /* JSIOCGBUTTONS */
    case 0x80406a32: memset(arg, 0, 64); memcpy(arg, ax_code, NAX); return 1;                 /* JSIOCGAXMAP */
    case 0x84006a34: memset(arg, 0, 1024); memcpy(arg, btn_code, sizeof btn_code); return 1; /* JSIOCGBTNMAP */
    }
    if ((req & 0xc000ffffu) == 0x80006a13) {                        /* JSIOCGNAME(len) */
      u32 len = (req >> 16) & 0x3fff;
      snprintf(arg, len, "Microsoft X-Box 360 pad");
      return 1;
    }
  } else {
    if ((req & 0xc000ffffu) == 0x80004535) {                        /* EVIOCGBIT(EV_FF, len) */
      u32 len = (req >> 16) & 0x3fff;
      memset(arg, 0, len);
      if (len > 10) ((u8 *)arg)[10] |= 1;                           /* FF_RUMBLE = 0x50 */
      if (len > 12) ((u8 *)arg)[12] |= 1;                           /* FF_GAIN = 0x60 */
      return 1;
    }
    if (req == 0x402c4580) {                                        /* EVIOCSFF, i386 struct ff_effect (44 bytes) */
      u8 *ef = arg;
      u16 type; s16 id;
      memcpy(&type, ef, 2); memcpy(&id, ef + 2, 2);
      if (type == 0x50) {                                           /* FF_RUMBLE */
        pthread_mutex_lock(&lk);
        memcpy(&ff_len, ef + 10, 2);
        memcpy(&ff_strong, ef + 16, 2);
        memcpy(&ff_weak, ef + 18, 2);
        pthread_mutex_unlock(&lk);
      }
      if (id < 0) { id = 0; memcpy(ef + 2, &id, 2); }
      return 1;
    }
    if (req == 0x40044581) return 1;                                /* EVIOCRMFF */
  }
  *ret = -1;
  errno = ENOTTY;
  return 1;
}
