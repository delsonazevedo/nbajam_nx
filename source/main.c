/* main.c -- NBA Jam (Android v4.00.80) Switch wrapper entry point.
 *
 * Loads the arm64-v8a libnbajam.so, provides a minimal Android-like
 * environment (fake JNI, libc/GLES2/EGL import table), owns the EGL/GLES2
 * context, and drives the NBAJamActivity native lifecycle
 * (onCreate/onResume/onSurfaceCreated/onSurfaceChanged/onDrawFrame) plus
 * key/touch/motion input from the Switch pad and touchscreen.
 *
 * MIT license; see LICENSE. */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <switch.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#include "config.h"
#include "util.h"
#include "error.h"
#include "so_util.h"
#include "imports.h"
#include "jni_fake.h"
#include "patch.h"
#include "libc_shim.h"

static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

so_module game_mod;

// reserve a slice for the .so loader; the rest is the newlib heap where the
// game's malloc lands. libnbajam.so's LOAD zone is ~8 MB. Requires full-RAM
// mode (title override / forwarder) for the game's large heap.
#define SO_HEAP_RESERVE (48 * 1024 * 1024)

void __libnx_initheap(void) {
  void *addr;
  size_t size = 0;
  size_t mem_available = 0, mem_used = 0;

  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (mem_available > mem_used + 0x200000)
      size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  size_t so_reserve = SO_HEAP_RESERVE;
  if (so_reserve > size / 2)
    so_reserve = size / 2;

  extern char *fake_heap_start;
  extern char *fake_heap_end;
  size_t fake_heap_size = size - so_reserve;
  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base = (char *)addr + fake_heap_size;
  heap_so_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base, 0x1000);
  heap_so_limit = (char *)addr + size - (char *)heap_so_base;
}

static void check_syscalls(void) {
  if (!envIsSyscallHinted(0x77)) fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x78)) fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x73)) fatal_error("svcSetProcessMemoryPermission is unavailable.");
  if (envGetOwnProcessHandle() == INVALID_HANDLE) fatal_error("Own process handle is unavailable.");
}

static void check_data(void) {
  struct stat st;
  if (stat(SO_NAME, &st) < 0)
    fatal_error("Could not find\n%s.\nPlace it next to the NRO.", SO_NAME);
}

// Resolve the app's data directory from the launch CWD so the port works from
// any folder under /switch (not just /switch/nbajam_nx). Falls back to the
// compile-time default when the CWD doesn't hold libnbajam.so.
static void resolve_data_root(void) {
  char cwd[256];
  if (!getcwd(cwd, sizeof(cwd)) || !cwd[0]) return;
  // drop any "device:" prefix ("sdmc:/switch/x" -> "/switch/x")
  char *colon = strchr(cwd, ':');
  char *base = colon ? colon + 1 : cwd;
  if (!base[0]) return;
  size_t l = strlen(base);
  while (l > 1 && base[l - 1] == '/') base[--l] = 0; // strip trailing slashes
  // only adopt it if the game binary is actually there
  char so[300];
  snprintf(so, sizeof(so), "%s/%s", base, SO_NAME);
  struct stat st;
  if (stat(so, &st) != 0) return;
  snprintf(config.data_root, sizeof(config.data_root), "%s", base);
  snprintf(config.save_root, sizeof(config.save_root), "%s/save", base);
}

static void set_screen_size(int w, int h) {
  if (w <= 0 || h <= 0 || w > 1920 || h > 1080) {
    if (appletGetOperationMode() == AppletOperationMode_Console) {
      screen_width = 1920; screen_height = 1080;
    } else {
      screen_width = 1280; screen_height = 720;
    }
  } else {
    screen_width = w; screen_height = h;
  }
}

// ---------------------------------------------------------------------------
// EGL / GLES2 context (mesa). The game imports GL by name but never creates an
// EGL context itself, so the wrapper owns it.
// ---------------------------------------------------------------------------

static EGLDisplay s_dpy = EGL_NO_DISPLAY;
static EGLSurface s_surf = EGL_NO_SURFACE;
static EGLContext s_ctx = EGL_NO_CONTEXT;

static int egl_setup(void) {
  s_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (s_dpy == EGL_NO_DISPLAY) return -1;
  if (eglInitialize(s_dpy, NULL, NULL) == EGL_FALSE) return -2;
  if (eglBindAPI(EGL_OPENGL_ES_API) == EGL_FALSE) return -3;

  const EGLint cfg_attr[] = {
    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
    EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
    EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
    EGL_NONE
  };
  EGLConfig cfg;
  EGLint num = 0;
  if (eglChooseConfig(s_dpy, cfg_attr, &cfg, 1, &num) == EGL_FALSE || num < 1)
    return -4;

  NWindow *win = nwindowGetDefault();
  nwindowSetDimensions(win, screen_width, screen_height);
  s_surf = eglCreateWindowSurface(s_dpy, cfg, (EGLNativeWindowType)win, NULL);
  if (s_surf == EGL_NO_SURFACE) return -5;

  const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
  s_ctx = eglCreateContext(s_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
  if (s_ctx == EGL_NO_CONTEXT) return -6;
  return 0;
}

// ---------------------------------------------------------------------------
// NBAJamActivity native entry points
// ---------------------------------------------------------------------------

static int  (*e_JNI_OnLoad)(void *vm, void *reserved);
static void (*e_nativeOnCreate)(void *env, void *thiz);
static void (*e_nativeOnResume)(void *env, void *thiz);
static void (*e_nativeOnPause)(void *env, void *thiz);
static void (*e_nativeOnSurfaceCreated)(void *env, void *thiz);
static void (*e_nativeOnSurfaceChanged)(void *env, void *thiz, int w, int h, int il, int ir, int it, int ib);
static void (*e_nativeOnDrawFrame)(void *env, void *thiz);
static void (*e_nativeKeyDown)(void *env, void *thiz, int keycode);
static void (*e_nativeKeyUp)(void *env, void *thiz, int keycode);
static void (*e_nativeTouchBegan)(void *env, void *thiz, int x, int y, int idx);
static void (*e_nativeTouchMoved)(void *env, void *thiz, int x, int y, int idx);
static void (*e_nativeTouchEnded)(void *env, void *thiz, int x, int y, int idx);
static void (*e_nativeMotion)(void *env, void *thiz, int unk, float x, float y);

#define A "Java_com_eamobile_nbajam_NBAJamActivity_"

static void resolve_entry_points(void) {
  e_JNI_OnLoad             = (void *)so_try_find_addr_rx(&game_mod, "JNI_OnLoad");
  e_nativeOnCreate         = (void *)so_find_addr_rx(&game_mod, A "nativeOnCreate");
  e_nativeOnResume         = (void *)so_find_addr_rx(&game_mod, A "nativeOnResume");
  e_nativeOnPause          = (void *)so_try_find_addr_rx(&game_mod, A "nativeOnPause");
  e_nativeOnSurfaceCreated = (void *)so_find_addr_rx(&game_mod, A "nativeOnSurfaceCreated");
  e_nativeOnSurfaceChanged = (void *)so_find_addr_rx(&game_mod, A "nativeOnSurfaceChanged");
  e_nativeOnDrawFrame      = (void *)so_find_addr_rx(&game_mod, A "nativeOnDrawFrame");
  e_nativeKeyDown          = (void *)so_try_find_addr_rx(&game_mod, A "nativeKeyDown");
  e_nativeKeyUp            = (void *)so_try_find_addr_rx(&game_mod, A "nativeKeyUp");
  e_nativeTouchBegan       = (void *)so_try_find_addr_rx(&game_mod, A "nativeTouchBegan");
  e_nativeTouchMoved       = (void *)so_try_find_addr_rx(&game_mod, A "nativeTouchMoved");
  e_nativeTouchEnded       = (void *)so_try_find_addr_rx(&game_mod, A "nativeTouchEnded");
  e_nativeMotion           = (void *)so_try_find_addr_rx(&game_mod, A "nativeMotion");
}

// ---------------------------------------------------------------------------
// input: Switch pad + touchscreen -> Android keycodes / touch / motion
// ---------------------------------------------------------------------------

#define AKEYCODE_DPAD_UP    19
#define AKEYCODE_DPAD_DOWN  20
#define AKEYCODE_DPAD_LEFT  21
#define AKEYCODE_DPAD_RIGHT 22
#define AKEYCODE_BUTTON_A   96
#define AKEYCODE_BUTTON_B   97
#define AKEYCODE_BUTTON_X   99
#define AKEYCODE_BUTTON_Y   100
#define AKEYCODE_BUTTON_L1  102
#define AKEYCODE_BUTTON_R1  103
#define AKEYCODE_BUTTON_L2  104
#define AKEYCODE_BUTTON_R2  105
#define AKEYCODE_BUTTON_START  108
#define AKEYCODE_BUTTON_SELECT 109

static PadState pad;

static struct { u64 sw; int key; } s_btnmap[] = {
  { HidNpadButton_A,      AKEYCODE_BUTTON_A },   // east  -> confirm
  { HidNpadButton_B,      AKEYCODE_BUTTON_B },   // south -> cancel
  { HidNpadButton_X,      AKEYCODE_BUTTON_X },
  { HidNpadButton_Y,      AKEYCODE_BUTTON_Y },
  { HidNpadButton_L,      AKEYCODE_BUTTON_L1 },
  { HidNpadButton_R,      AKEYCODE_BUTTON_R1 },
  { HidNpadButton_ZL,     AKEYCODE_BUTTON_L2 },
  { HidNpadButton_ZR,     AKEYCODE_BUTTON_R2 },
  { HidNpadButton_Plus,   AKEYCODE_BUTTON_START },
  { HidNpadButton_Minus,  AKEYCODE_BUTTON_SELECT },
  { HidNpadButton_Up,     AKEYCODE_DPAD_UP },
  { HidNpadButton_Down,   AKEYCODE_DPAD_DOWN },
  { HidNpadButton_Left,   AKEYCODE_DPAD_LEFT },
  { HidNpadButton_Right,  AKEYCODE_DPAD_RIGHT },
};

static u64 s_prev_buttons = 0;
static int s_touching = 0;

static void poll_input(void) {
  void *cls = jni_activity_object();
  padUpdate(&pad);
  const u64 cur = padGetButtons(&pad);

  for (unsigned i = 0; i < sizeof(s_btnmap) / sizeof(*s_btnmap); i++) {
    const u64 m = s_btnmap[i].sw;
    if ((cur & m) && !(s_prev_buttons & m)) { if (e_nativeKeyDown) e_nativeKeyDown(fake_env, cls, s_btnmap[i].key); }
    else if (!(cur & m) && (s_prev_buttons & m)) { if (e_nativeKeyUp) e_nativeKeyUp(fake_env, cls, s_btnmap[i].key); }
  }
  s_prev_buttons = cur;

  // left stick -> analog motion (normalized [-1,1], SDL-style up = negative)
  if (e_nativeMotion) {
    HidAnalogStickState l = padGetStickPos(&pad, 0);
    float x = l.x / 32767.0f;
    float y = -l.y / 32767.0f;
    if (x < 0.16f && x > -0.16f) x = 0.0f;
    if (y < 0.16f && y > -0.16f) y = 0.0f;
    e_nativeMotion(fake_env, cls, 0, x, y);
  }

  // single-finger touch, scaled from the 1280x720 panel to the surface size
  HidTouchScreenState ts = {0};
  if (hidGetTouchScreenStates(&ts, 1) && ts.count > 0) {
    int x = (int)((float)ts.touches[0].x * screen_width  / 1280.0f);
    int y = (int)((float)ts.touches[0].y * screen_height / 720.0f);
    if (!s_touching) { if (e_nativeTouchBegan) e_nativeTouchBegan(fake_env, cls, x, y, 0); s_touching = 1; }
    else             { if (e_nativeTouchMoved) e_nativeTouchMoved(fake_env, cls, x, y, 0); }
  } else if (s_touching) {
    if (e_nativeTouchEnded) e_nativeTouchEnded(fake_env, cls, 0, 0, 0);
    s_touching = 0;
  }
}

// ---------------------------------------------------------------------------
// render / game thread (owns the EGL context)
// ---------------------------------------------------------------------------

static Thread s_game_thread;
static volatile int s_game_running = 1;
static volatile int s_focused = 1;
static int s_paused = 0;

static void game_thread_fn(void *arg) {
  (void)arg;
  tls_setup_guard(); // bionic stack canary from tpidr_el0+0x28

  eglMakeCurrent(s_dpy, s_surf, s_surf, s_ctx);

  void *cls = jni_activity_object();
  debugPrintf(">> game thread: eglMakeCurrent done, cls=%p\n", cls);
  if (e_JNI_OnLoad) { debugPrintf(">> JNI_OnLoad...\n"); e_JNI_OnLoad(fake_vm, NULL); debugPrintf(">> JNI_OnLoad ok\n"); }
  debugPrintf(">> nativeOnCreate...\n");         e_nativeOnCreate(fake_env, cls);         debugPrintf(">> nativeOnCreate ok\n");
  debugPrintf(">> nativeOnResume...\n");         e_nativeOnResume(fake_env, cls);         debugPrintf(">> nativeOnResume ok\n");
  debugPrintf(">> nativeOnSurfaceCreated...\n"); e_nativeOnSurfaceCreated(fake_env, cls); debugPrintf(">> nativeOnSurfaceCreated ok\n");
  debugPrintf(">> nativeOnSurfaceChanged(%d,%d)...\n", screen_width, screen_height);
  e_nativeOnSurfaceChanged(fake_env, cls, screen_width, screen_height, 0, 0, 0, 0);
  debugPrintf(">> nativeOnSurfaceChanged ok; entering draw loop\n");

  while (s_game_running) {
    if (!s_focused) {
      if (!s_paused && e_nativeOnPause) { e_nativeOnPause(fake_env, cls); s_paused = 1; }
      svcSleepThread(16 * 1000 * 1000);
      continue;
    }
    if (s_paused) { e_nativeOnResume(fake_env, cls); s_paused = 0; }

    poll_input();
    e_nativeOnDrawFrame(fake_env, cls);
    eglSwapBuffers(s_dpy, s_surf);
  }
}

int main(void) {
  cpu_boost(1);

  if (read_config(CONFIG_NAME) != 0)
    write_config(CONFIG_NAME);

  if (config.swap_ab) { // PlayStation layout: confirm on B (south)
    s_btnmap[0].key = AKEYCODE_BUTTON_B;
    s_btnmap[1].key = AKEYCODE_BUTTON_A;
  }

  check_syscalls();
  check_data();
  resolve_data_root(); // adopt the actual launch folder as the data root
  mkdir(config.save_root, 0777);
  // the game's PhysFS calcUserDir uses getenv("HOME") and stat()s it, so point
  // it at an existing writable directory or PHYSFS_init fails.
  setenv("HOME", config.save_root, 1);

  // seed the game's language selection (it reads a "Language" file in its data
  // dir; writing it also skips the first-boot language menu). config-driven.
  {
    char lpath[300];
    snprintf(lpath, sizeof(lpath), "%s/Language", config.data_root);
    FILE *lf = fopen(lpath, "w");
    if (lf) { fputs(language_code(config.language), lf); fclose(lf); }
  }

  set_screen_size(config.screen_width, config.screen_height);

  if (egl_setup() != 0)
    fatal_error("Could not create the EGL/GLES2 context.");

  debugPrintf("== NBA Jam Switch wrapper booting; data_root=%s ==\n", config.data_root);
  debugPrintf("== EGL context created (%dx%d) ==\n", screen_width, screen_height);

  if (so_load(&game_mod, SO_NAME, heap_so_base, heap_so_limit) < 0)
    fatal_error("Could not load\n%s.", SO_NAME);
  debugPrintf("== so_load ok ==\n");

  nbajam_resolve_imports(&game_mod);
  debugPrintf("== imports resolved ==\n");
  so_patch(&game_mod);

  // resolve exports before so_finalize maps the code and locks load_base out
  resolve_entry_points();
  if (!e_nativeOnCreate || !e_nativeOnDrawFrame || !e_nativeOnSurfaceChanged)
    fatal_error("Could not resolve NBAJamActivity entry points.");

  so_finalize(&game_mod);
  so_flush_caches(&game_mod);
  debugPrintf("== so_finalize ok; running init_array ==\n");

  tls_setup_guard();
  so_execute_init_array(&game_mod);
  so_free_temp(&game_mod);
  debugPrintf("== init_array done ==\n");

  jni_init();

  padConfigureInput(8, HidNpadStyleSet_NpadStandard);
  padInitializeAny(&pad);
  hidInitializeTouchScreen();

  if (R_FAILED(threadCreate(&s_game_thread, game_thread_fn, NULL, NULL, 4 * 1024 * 1024, 0x2C, -2)))
    fatal_error("Could not create the game thread.");
  threadStart(&s_game_thread);

  // Adaptive CPU boost: the menu->match load is CPU-bound (PVR texture decode,
  // scene setup) and coincides with heavy OBB reads. Boost while the game is
  // actively reading the OBB (loading) and for a short tail afterwards; drop to
  // normal during gameplay so the GPU clock (lowered in FastLoad) is restored.
  uint64_t last_obb = obb_bytes_total();
  int boosted = 1;        // starts boosted from cpu_boost(1) at startup
  int idle_frames = 0;
  while (appletMainLoop() && s_game_running) {
    AppletFocusState fs = appletGetFocusState();
    s_focused = (fs == AppletFocusState_InFocus);

    uint64_t cur = obb_bytes_total();
    if (cur - last_obb > 64 * 1024) {        // >64 KB read since last frame -> loading
      idle_frames = 0;
      if (!boosted) { cpu_boost(1); boosted = 1; }
    } else if (boosted && ++idle_frames > 120) { // ~2 s after reads stop -> gameplay
      cpu_boost(0);
      boosted = 0;
    }
    last_obb = cur;

    svcSleepThread(16 * 1000 * 1000);
  }

  s_game_running = 0;
  threadWaitForExit(&s_game_thread);
  threadClose(&s_game_thread);

  if (s_ctx != EGL_NO_CONTEXT) {
    eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(s_dpy, s_ctx);
    eglDestroySurface(s_dpy, s_surf);
    eglTerminate(s_dpy);
  }

  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);
  return 0;
}
