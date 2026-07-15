/* imports.c -- resolves libnbajam.so's 301 dynamic imports against newlib, host
 * zlib, mesa GLES2/EGL, and our shims. The import list is built from the actual
 * UND symbols of the arm64-v8a libnbajam.so (v4.00.80), so there are no ARM32
 * __aeabi_* helpers here. MIT license; see LICENSE. */

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <malloc.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <ctype.h>
#include <wchar.h>
#include <wctype.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <locale.h>
#include <setjmp.h>
#include <fenv.h>
#include <fcntl.h>
#include <dirent.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <zlib.h>
#include <switch.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#include "config.h"
#include "so_util.h"
#include "util.h"
#include "libc_shim.h"
#include "egl_shim.h"
#include "jni_fake.h"

// real libc/gcc symbols whose addresses we forward verbatim
extern int   __cxa_atexit(void (*)(void *), void *, void *);
extern void  __stack_chk_fail(void);

// ---------------------------------------------------------------------------
// bionic logging
// ---------------------------------------------------------------------------

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
  (void)prio;
#if DEBUG_LOG
  va_list list;
  static char string[0x1000];
  va_start(list, fmt);
  vsnprintf(string, sizeof(string), fmt, list);
  va_end(list);
  debugPrintf("[%s] %s\n", tag ? tag : "", string);
#else
  (void)tag; (void)fmt;
#endif
  return 0;
}

// ---------------------------------------------------------------------------
// errno
// ---------------------------------------------------------------------------

static int *__errno_fake(void) { return &errno; }

// ---------------------------------------------------------------------------
// pthread: bionic's opaque types are zero-inited inline, so lazily back them
// with heap newlib objects stashed in the caller's first pointer slot.
// ---------------------------------------------------------------------------

#define BIONIC_RECURSIVE_MARK 0x8000
#define BIONIC_ERRCHECK_MARK  0x4000

static int to_bionic_errno(int e) {
  switch (e) {
    case 116: return 110; // ETIMEDOUT
    case 45:  return 35;  // EDEADLK
    default:  return e;
  }
}

static int pthread_mutex_init_fake(pthread_mutex_t **uid, const int *mutexattr) {
  pthread_mutex_t *m = calloc(1, sizeof(pthread_mutex_t));
  if (!m) return -1;
  const int recursive = (mutexattr && *mutexattr == 1);
  int ret;
  if (recursive) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    ret = pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
  } else {
    ret = pthread_mutex_init(m, NULL);
  }
  if (ret != 0) { free(m); return -1; }
  *uid = m;
  return 0;
}

static int ensure_mutex(pthread_mutex_t **uid) {
  if (!*uid) return pthread_mutex_init_fake(uid, NULL);
  const uintptr_t v = (uintptr_t)*uid;
  if (v == BIONIC_RECURSIVE_MARK || v == BIONIC_ERRCHECK_MARK) {
    int attr = 1;
    return pthread_mutex_init_fake(uid, &attr);
  }
  return 0;
}

static int pthread_mutex_destroy_fake(pthread_mutex_t **uid) {
  if (uid && *uid && (uintptr_t)*uid > 0x10000) {
    pthread_mutex_destroy(*uid);
    free(*uid);
    *uid = NULL;
  }
  return 0;
}
static int pthread_mutex_lock_fake(pthread_mutex_t **uid) {
  int r = ensure_mutex(uid); if (r) return r;
  return pthread_mutex_lock(*uid);
}
static int pthread_mutex_trylock_fake(pthread_mutex_t **uid) {
  int r = ensure_mutex(uid); if (r) return r;
  return pthread_mutex_trylock(*uid);
}
static int pthread_mutex_unlock_fake(pthread_mutex_t **uid) {
  int r = ensure_mutex(uid); if (r) return r;
  return pthread_mutex_unlock(*uid);
}
static int pthread_mutex_timedlock_fake(pthread_mutex_t **uid, const struct timespec *t) {
  (void)t; // no timeout support: behave as a blocking lock
  int r = ensure_mutex(uid); if (r) return r;
  return pthread_mutex_lock(*uid);
}

static int pthread_cond_init_fake(pthread_cond_t **cnd, const int *condattr) {
  (void)condattr;
  pthread_cond_t *c = calloc(1, sizeof(pthread_cond_t));
  if (!c) return -1;
  if (pthread_cond_init(c, NULL) != 0) { free(c); return -1; }
  *cnd = c;
  return 0;
}
static int pthread_cond_broadcast_fake(pthread_cond_t **cnd) {
  if (!*cnd && pthread_cond_init_fake(cnd, NULL) < 0) return -1;
  return pthread_cond_broadcast(*cnd);
}
static int pthread_cond_signal_fake(pthread_cond_t **cnd) {
  if (!*cnd && pthread_cond_init_fake(cnd, NULL) < 0) return -1;
  return pthread_cond_signal(*cnd);
}
static int pthread_cond_destroy_fake(pthread_cond_t **cnd) {
  if (cnd && *cnd && (uintptr_t)*cnd > 0x10000) {
    pthread_cond_destroy(*cnd);
    free(*cnd);
    *cnd = NULL;
  }
  return 0;
}
static int pthread_cond_wait_fake(pthread_cond_t **cnd, pthread_mutex_t **mtx) {
  if (!*cnd && pthread_cond_init_fake(cnd, NULL) < 0) return -1;
  if (ensure_mutex(mtx)) return -1;
  return pthread_cond_wait(*cnd, *mtx);
}
static int pthread_cond_timedwait_fake(pthread_cond_t **cnd, pthread_mutex_t **mtx, const struct timespec *t) {
  if (!*cnd && pthread_cond_init_fake(cnd, NULL) < 0) return -1;
  if (ensure_mutex(mtx)) return -1;
  return to_bionic_errno(pthread_cond_timedwait(*cnd, *mtx, t));
}

static int pthread_once_fake(volatile int *once_control, void (*init_routine)(void)) {
  if (!once_control || !init_routine) return -1;
  if (__sync_lock_test_and_set(once_control, 1) == 0)
    (*init_routine)();
  return 0;
}

static int pthread_mutexattr_init_fake(int *attr) { if (attr) *attr = 0; return 0; }
static int pthread_mutexattr_settype_fake(int *attr, int type) { if (attr) *attr = type; return 0; }

// new engine threads need tpidr_el0 pointing at a stack-guard block first
typedef struct { void *(*entry)(void *); void *arg; } ThreadStart;

static void *thread_trampoline(void *p) {
  ThreadStart ts = *(ThreadStart *)p;
  free(p);
  tls_setup_guard();
  return ts.entry(ts.arg);
}

static int pthread_create_fake(pthread_t *thread, const void *attr, void *entry, void *arg) {
  (void)attr;
  ThreadStart *ts = malloc(sizeof(*ts));
  if (!ts) return -1;
  ts->entry = (void *(*)(void *))entry;
  ts->arg = arg;
  return pthread_create(thread, NULL, thread_trampoline, ts);
}

static int pthread_setschedparam_fake(pthread_t t, int policy, const void *param) {
  (void)t; (void)policy; (void)param; return 0;
}
static int pthread_setname_np_fake(pthread_t t, const char *name) {
  (void)t; (void)name; return 0;
}

// ---------------------------------------------------------------------------
// small misc shims
// ---------------------------------------------------------------------------

static int sched_yield_fake(void) { svcSleepThread(0); return 0; }
static int sched_get_priority_min_fake(int policy) { (void)policy; return 0; }

static int strerror_r_fake(int err, char *buf, size_t len) {
  snprintf(buf, len, "%s", strerror(err));
  return 0;
}

static void sincosf_fake(float x, float *s, float *c) { *s = sinf(x); *c = cosf(x); }

// bionic struct stat conversion for the fd/link variants (path variant lives in
// libc_shim as stat_fake)
struct bionic_timespec64 { int64_t tv_sec; int64_t tv_nsec; };
struct bionic_stat64 {
  uint64_t st_dev, st_ino;
  uint32_t st_mode, st_nlink, st_uid, st_gid;
  uint64_t st_rdev, __pad1;
  int64_t st_size;
  int32_t st_blksize, __pad2;
  int64_t st_blocks;
  struct bionic_timespec64 st_atim, st_mtim, st_ctim;
  uint32_t __unused4, __unused5;
};

static void fill_bionic_stat(const struct stat *in, void *st) {
  struct bionic_stat64 *out = st;
  memset(out, 0, sizeof(*out));
  out->st_dev = in->st_dev; out->st_ino = in->st_ino;
  out->st_mode = in->st_mode; out->st_nlink = in->st_nlink;
  out->st_uid = in->st_uid; out->st_gid = in->st_gid;
  out->st_rdev = in->st_rdev; out->st_size = in->st_size;
  out->st_blksize = in->st_blksize; out->st_blocks = in->st_blocks;
  out->st_atim.tv_sec = in->st_atime;
  out->st_mtim.tv_sec = in->st_mtime;
  out->st_ctim.tv_sec = in->st_ctime;
}

static int fstat_fake(int fd, void *st) {
  struct stat in;
  if (fstat(fd, &in) != 0) return -1;
  fill_bionic_stat(&in, st);
  return 0;
}
static int lstat_fake(const char *path, void *st) {
  struct stat in;
  char buf[640];
  const char *p = obb_resolve(path, buf, sizeof(buf));
  if (lstat(p, &in) != 0) return -1;
  fill_bionic_stat(&in, st);
  return 0;
}

// bionic statfs (arm64): report a large amount of free space so the engine's
// free-disk-space check passes.
struct bionic_statfs {
  uint64_t f_type, f_bsize, f_blocks, f_bfree, f_bavail;
  uint64_t f_files, f_ffree;
  uint64_t f_fsid;
  uint64_t f_namelen, f_frsize, f_flags, f_spare[4];
};
static int statfs_fake(const char *path, void *buf) {
  (void)path;
  struct bionic_statfs *s = buf;
  memset(s, 0, sizeof(*s));
  s->f_bsize = 0x1000;
  s->f_frsize = 0x1000;
  s->f_blocks = (4ull * 1024 * 1024 * 1024) / 0x1000; // 4 GiB total
  s->f_bfree = s->f_bavail = (2ull * 1024 * 1024 * 1024) / 0x1000; // 2 GiB free
  s->f_namelen = 255;
  return 0;
}

// minimal mmap/munmap: Switch newlib has no real mmap. Anonymous maps become
// page-aligned heap; file maps read the range into heap. munmap frees it.
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#endif
static void *mmap_fake(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
  (void)addr; (void)prot;
  void *p = memalign(0x1000, len ? len : 0x1000);
  if (!p)
    return (void *)-1; // MAP_FAILED
  if (!(flags & MAP_ANONYMOUS) && fd >= 0) {
    off_t cur = lseek(fd, 0, SEEK_CUR);
    lseek(fd, off, SEEK_SET);
    ssize_t got = read(fd, p, len);
    (void)got;
    lseek(fd, cur, SEEK_SET);
  }
  return p;
}
static int munmap_fake(void *addr, size_t len) {
  (void)len;
  if (addr && addr != (void *)-1) free(addr);
  return 0;
}

// ---------------------------------------------------------------------------
// networking: stubbed (multiplayer disabled on this port)
// ---------------------------------------------------------------------------

static int   net_socket(int a, int b, int c) { (void)a;(void)b;(void)c; return -1; }
static int   net_m1_3(long a, long b, long c) { (void)a;(void)b;(void)c; return -1; }
static void *net_null(void) { return NULL; }
static int   net_0(void) { return 0; }
static int   gethostname_fake(char *n, size_t l) { if (n && l) n[0] = 0; return -1; }

// newlib on Switch lacks these unix-y syscalls; stub them.
static int getuid_fake(void) { return 0; }

// ---------------------------------------------------------------------------
// EA Nimble audio middleware entry points (called from libnbajam.so)
// ---------------------------------------------------------------------------

void *EA_Nimble_getEnv(void) { return fake_env; }
void *EA_Nimble_findClass(const char *name) { (void)name; return jni_activity_class(); }

// ---------------------------------------------------------------------------
// OpenSLES: real minimal implementation over audout (see audio.c)
// ---------------------------------------------------------------------------

extern uint32_t slCreateEngine(void **pEngine, uint32_t numOptions, const void *pEngineOptions,
                               uint32_t numInterfaces, const void *pInterfaceIds,
                               const uint8_t *pInterfaceRequired);
extern const void *SL_IID_ENGINE, *SL_IID_PLAY, *SL_IID_RECORD,
                  *SL_IID_ANDROIDSIMPLEBUFFERQUEUE, *SL_IID_ANDROIDCONFIGURATION;

// ---------------------------------------------------------------------------
// import table
// ---------------------------------------------------------------------------

static const DynLibFunction dynlib_functions[] = {
  // --- EA Nimble ---
  { "_ZN2EA6Nimble6getEnvEv", (uintptr_t)&EA_Nimble_getEnv },
  { "_ZN2EA6Nimble9findClassEPKc", (uintptr_t)&EA_Nimble_findClass },

  // --- OpenSLES (stub) ---
  { "slCreateEngine", (uintptr_t)&slCreateEngine },
  { "SL_IID_ENGINE", (uintptr_t)&SL_IID_ENGINE },
  { "SL_IID_PLAY", (uintptr_t)&SL_IID_PLAY },
  { "SL_IID_RECORD", (uintptr_t)&SL_IID_RECORD },
  { "SL_IID_ANDROIDSIMPLEBUFFERQUEUE", (uintptr_t)&SL_IID_ANDROIDSIMPLEBUFFERQUEUE },
  { "SL_IID_ANDROIDCONFIGURATION", (uintptr_t)&SL_IID_ANDROIDCONFIGURATION },

  // --- bionic runtime / stdio backing ---
  { "__sF", (uintptr_t)&fake_sF },
  { "__cxa_atexit", (uintptr_t)&__cxa_atexit },
  { "__cxa_finalize", (uintptr_t)&ret0 },
  { "__errno", (uintptr_t)&__errno_fake },
  { "__stack_chk_fail", (uintptr_t)&__stack_chk_fail },
  { "__android_log_print", (uintptr_t)&__android_log_print },
  { "__ctype_get_mb_cur_max", (uintptr_t)&__ctype_get_mb_cur_max_fake },
  { "android_set_abort_message", (uintptr_t)&android_set_abort_message_fake },
  { "abort", (uintptr_t)&abort },
  { "exit", (uintptr_t)&exit },
  { "openlog", (uintptr_t)&ret0 },
  { "closelog", (uintptr_t)&ret0 },
  { "syslog", (uintptr_t)&ret0 },
  { "sysconf", (uintptr_t)&sysconf_fake },
  { "getenv", (uintptr_t)&getenv },
  { "setenv", (uintptr_t)&setenv },
  { "raise", (uintptr_t)&raise },

  // --- dynamic loader (routed to the EGL/GLES bridge) ---
  { "dl_iterate_phdr", (uintptr_t)&so_dl_iterate_phdr },

  // --- setjmp/longjmp (real newlib symbols) ---
  { "setjmp", (uintptr_t)&setjmp },
  { "longjmp", (uintptr_t)&longjmp },

  // --- memory ---
  { "malloc", (uintptr_t)&malloc },
  { "calloc", (uintptr_t)&calloc },
  { "realloc", (uintptr_t)&realloc },
  { "free", (uintptr_t)&free },
  { "posix_memalign", (uintptr_t)&posix_memalign_fake },
  { "mmap", (uintptr_t)&mmap_fake },
  { "munmap", (uintptr_t)&munmap_fake },

  // --- mem/str ---
  { "memchr", (uintptr_t)&memchr },
  { "memcmp", (uintptr_t)&memcmp },
  { "memcpy", (uintptr_t)&memcpy },
  { "memmove", (uintptr_t)&memmove },
  { "memset", (uintptr_t)&memset },
  { "strcat", (uintptr_t)&strcat },
  { "strchr", (uintptr_t)&strchr },
  { "strcmp", (uintptr_t)&strcmp },
  { "strcpy", (uintptr_t)&strcpy },
  { "strlen", (uintptr_t)&strlen },
  { "strcasecmp", (uintptr_t)&strcasecmp },
  { "strncasecmp", (uintptr_t)&strncasecmp },
  { "strncmp", (uintptr_t)&strncmp },
  { "strncpy", (uintptr_t)&strncpy },
  { "strrchr", (uintptr_t)&strrchr },
  { "strstr", (uintptr_t)&strstr },
  { "strpbrk", (uintptr_t)&strpbrk },
  { "strcoll", (uintptr_t)&strcoll },
  { "strdup", (uintptr_t)&strdup },
  { "strerror", (uintptr_t)&strerror },
  { "strerror_r", (uintptr_t)&strerror_r_fake },
  { "strftime", (uintptr_t)&strftime },
  { "strxfrm", (uintptr_t)&strxfrm },
  { "strtod", (uintptr_t)&strtod },
  { "strtof", (uintptr_t)&strtof },
  { "strtol", (uintptr_t)&strtol },
  { "strtold", (uintptr_t)&strtold },
  { "strtoll", (uintptr_t)&strtoll },
  { "strtoul", (uintptr_t)&strtoul },
  { "strtoull", (uintptr_t)&strtoull },
  { "strtold_l", (uintptr_t)&strtold_l_fake },
  { "strtoll_l", (uintptr_t)&strtoll_l_fake },
  { "strtoull_l", (uintptr_t)&strtoull_l_fake },
  { "atoi", (uintptr_t)&atoi },
  { "atof", (uintptr_t)&atof },
  { "toupper", (uintptr_t)&toupper },
  { "tolower", (uintptr_t)&tolower },
  { "qsort", (uintptr_t)&qsort },
  { "rand", (uintptr_t)&rand },
  { "srand", (uintptr_t)&srand },

  // --- ctype ---
  { "isalnum", (uintptr_t)&isalnum },
  { "islower", (uintptr_t)&islower },
  { "isupper", (uintptr_t)&isupper },
  { "isspace", (uintptr_t)&isspace },
  { "isxdigit", (uintptr_t)&isxdigit },

  // --- wide char / wctype ---
  { "btowc", (uintptr_t)&btowc },
  { "wctob", (uintptr_t)&wctob },
  { "mbtowc", (uintptr_t)&mbtowc },
  { "mbrtowc", (uintptr_t)&mbrtowc },
  { "mbrlen", (uintptr_t)&mbrlen },
  { "mbsrtowcs", (uintptr_t)&mbsrtowcs },
  { "mbsnrtowcs", (uintptr_t)&mbsnrtowcs },
  { "wcrtomb", (uintptr_t)&wcrtomb },
  { "wcsnrtombs", (uintptr_t)&wcsnrtombs },
  { "wcslen", (uintptr_t)&wcslen },
  { "wcscoll", (uintptr_t)&wcscoll },
  { "wcsxfrm", (uintptr_t)&wcsxfrm },
  { "wcstod", (uintptr_t)&wcstod },
  { "wcstof", (uintptr_t)&wcstof },
  { "wcstol", (uintptr_t)&wcstol },
  { "wcstold", (uintptr_t)&wcstold },
  { "wcstoll", (uintptr_t)&wcstoll },
  { "wcstoul", (uintptr_t)&wcstoul },
  { "wcstoull", (uintptr_t)&wcstoull },
  { "wmemchr", (uintptr_t)&wmemchr },
  { "wmemcmp", (uintptr_t)&wmemcmp },
  { "wmemcpy", (uintptr_t)&wmemcpy },
  { "wmemmove", (uintptr_t)&wmemmove },
  { "wmemset", (uintptr_t)&wmemset },
  { "iswalpha", (uintptr_t)&iswalpha },
  { "iswblank", (uintptr_t)&iswblank },
  { "iswcntrl", (uintptr_t)&iswcntrl },
  { "iswdigit", (uintptr_t)&iswdigit },
  { "iswlower", (uintptr_t)&iswlower },
  { "iswprint", (uintptr_t)&iswprint },
  { "iswpunct", (uintptr_t)&iswpunct },
  { "iswspace", (uintptr_t)&iswspace },
  { "iswupper", (uintptr_t)&iswupper },
  { "iswxdigit", (uintptr_t)&iswxdigit },
  { "towlower", (uintptr_t)&towlower },
  { "towupper", (uintptr_t)&towupper },

  // --- locale ---
  { "setlocale", (uintptr_t)&setlocale },
  { "localeconv", (uintptr_t)&localeconv },
  { "newlocale", (uintptr_t)&newlocale_fake },
  { "freelocale", (uintptr_t)&freelocale_fake },
  { "uselocale", (uintptr_t)&uselocale_fake },

  // --- printf / scanf family ---
  { "printf", (uintptr_t)&debugPrintf },
  { "putchar", (uintptr_t)&putchar_fake },
  { "puts", (uintptr_t)&puts_fake },
  { "snprintf", (uintptr_t)&snprintf },
  { "sprintf", (uintptr_t)&sprintf },
  { "swprintf", (uintptr_t)&swprintf },
  { "vsnprintf", (uintptr_t)&vsnprintf },
  { "vsprintf", (uintptr_t)&vsprintf },
  { "vasprintf", (uintptr_t)&vasprintf },
  { "sscanf", (uintptr_t)&sscanf },
  { "vsscanf", (uintptr_t)&vsscanf },
  { "fprintf", (uintptr_t)&fprintf_fake },
  { "vfprintf", (uintptr_t)&vfprintf_fake },

  // --- stdio over fake __sF + buffered fopen ---
  { "fopen", (uintptr_t)&fopen_fake },
  { "fclose", (uintptr_t)&fclose_fake },
  { "fread", (uintptr_t)&fread_fake },
  { "fwrite", (uintptr_t)&fwrite_fake },
  { "fseek", (uintptr_t)&fseek_fake },
  { "ftell", (uintptr_t)&ftell },
  { "fflush", (uintptr_t)&fflush_fake },
  { "ferror", (uintptr_t)&ferror_fake },
  { "feof", (uintptr_t)&feof },
  { "fgetc", (uintptr_t)&fgetc },
  { "fputc", (uintptr_t)&fputc_fake },
  { "fcntl", (uintptr_t)&fcntl },
  { "fsync", (uintptr_t)&fsync },
  { "fstat", (uintptr_t)&fstat_fake },
  { "stat", (uintptr_t)&stat_fake },
  { "lstat", (uintptr_t)&lstat_fake },
  { "statfs", (uintptr_t)&statfs_fake },
  { "remove", (uintptr_t)&remove },
  { "lseek", (uintptr_t)&lseek_fake },
  { "open", (uintptr_t)&open_fake },
  { "__open_2", (uintptr_t)&open_fake },
  { "close", (uintptr_t)&close_fake },
  { "read", (uintptr_t)&read_fake },
  { "write", (uintptr_t)&write },
  { "access", (uintptr_t)&access_fake },
  { "mkdir", (uintptr_t)&mkdir },
  { "getcwd", (uintptr_t)&getcwd },
  { "readlink", (uintptr_t)&readlink_fake },
  { "opendir", (uintptr_t)&opendir },
  { "readdir", (uintptr_t)&readdir },
  { "closedir", (uintptr_t)&closedir },
  { "ioctl", (uintptr_t)&ret0 },
  { "poll", (uintptr_t)&ret0 },

  // --- math ---
  { "acos", (uintptr_t)&acos }, { "acosf", (uintptr_t)&acosf },
  { "asinf", (uintptr_t)&asinf },
  { "atan2f", (uintptr_t)&atan2f },
  { "cosf", (uintptr_t)&cosf },
  { "sinf", (uintptr_t)&sinf },
  { "sinhf", (uintptr_t)&sinhf },
  { "tanf", (uintptr_t)&tanf },
  { "expf", (uintptr_t)&expf },
  { "powf", (uintptr_t)&powf },
  { "log10f", (uintptr_t)&log10f },
  { "log2f", (uintptr_t)&log2f },
  { "ldexpf", (uintptr_t)&ldexpf },
  { "lrintf", (uintptr_t)&lrintf },
  { "lroundf", (uintptr_t)&lroundf },
  { "modf", (uintptr_t)&modf },
  { "sincos", (uintptr_t)&sincos_fake },
  { "sincosf", (uintptr_t)&sincosf_fake },

  // --- fenv ---
  { "fegetenv", (uintptr_t)&fegetenv },
  { "fesetenv", (uintptr_t)&fesetenv },
  { "fesetround", (uintptr_t)&fesetround },

  // --- time ---
  { "clock_gettime", (uintptr_t)&clock_gettime_fake },
  { "gettimeofday", (uintptr_t)&gettimeofday },
  { "gmtime", (uintptr_t)&gmtime },
  { "mktime", (uintptr_t)&mktime },
  { "time", (uintptr_t)&time },
  { "nanosleep", (uintptr_t)&nanosleep },
  { "usleep", (uintptr_t)&usleep },

  // --- syscalls / process ---
  { "getpid", (uintptr_t)&getpid },
  { "getuid", (uintptr_t)&getuid_fake },
  { "getpwuid", (uintptr_t)&ret0 },

  // --- pthread ---
  { "pthread_create", (uintptr_t)&pthread_create_fake },
  { "pthread_join", (uintptr_t)&pthread_join },
  { "pthread_detach", (uintptr_t)&pthread_detach },
  { "pthread_self", (uintptr_t)&pthread_self },
  { "pthread_equal", (uintptr_t)&pthread_equal },
  { "pthread_exit", (uintptr_t)&pthread_exit },
  { "pthread_key_create", (uintptr_t)&pthread_key_create },
  { "pthread_key_delete", (uintptr_t)&pthread_key_delete },
  { "pthread_getspecific", (uintptr_t)&pthread_getspecific },
  { "pthread_setspecific", (uintptr_t)&pthread_setspecific },
  { "pthread_once", (uintptr_t)&pthread_once_fake },
  { "pthread_attr_init", (uintptr_t)&pthread_attr_init },
  { "pthread_attr_destroy", (uintptr_t)&pthread_attr_destroy },
  { "pthread_attr_setstacksize", (uintptr_t)&pthread_attr_setstacksize },
  { "pthread_setname_np", (uintptr_t)&pthread_setname_np_fake },
  { "pthread_setschedparam", (uintptr_t)&pthread_setschedparam_fake },
  { "pthread_mutex_init", (uintptr_t)&pthread_mutex_init_fake },
  { "pthread_mutex_destroy", (uintptr_t)&pthread_mutex_destroy_fake },
  { "pthread_mutex_lock", (uintptr_t)&pthread_mutex_lock_fake },
  { "pthread_mutex_trylock", (uintptr_t)&pthread_mutex_trylock_fake },
  { "pthread_mutex_timedlock", (uintptr_t)&pthread_mutex_timedlock_fake },
  { "pthread_mutex_unlock", (uintptr_t)&pthread_mutex_unlock_fake },
  { "pthread_mutexattr_init", (uintptr_t)&pthread_mutexattr_init_fake },
  { "pthread_mutexattr_settype", (uintptr_t)&pthread_mutexattr_settype_fake },
  { "pthread_mutexattr_destroy", (uintptr_t)&ret0 },
  { "pthread_cond_init", (uintptr_t)&pthread_cond_init_fake },
  { "pthread_cond_destroy", (uintptr_t)&pthread_cond_destroy_fake },
  { "pthread_cond_broadcast", (uintptr_t)&pthread_cond_broadcast_fake },
  { "pthread_cond_signal", (uintptr_t)&pthread_cond_signal_fake },
  { "pthread_cond_wait", (uintptr_t)&pthread_cond_wait_fake },
  { "pthread_cond_timedwait", (uintptr_t)&pthread_cond_timedwait_fake },

  // --- scheduling ---
  { "sched_yield", (uintptr_t)&sched_yield_fake },
  { "sched_get_priority_min", (uintptr_t)&sched_get_priority_min_fake },

  // --- networking (stubbed) ---
  { "socket", (uintptr_t)&net_socket },
  { "bind", (uintptr_t)&net_m1_3 },
  { "send", (uintptr_t)&net_m1_3 },
  { "sendto", (uintptr_t)&net_m1_3 },
  { "recv", (uintptr_t)&net_m1_3 },
  { "recvfrom", (uintptr_t)&net_m1_3 },
  { "setsockopt", (uintptr_t)&net_m1_3 },
  { "getsockname", (uintptr_t)&net_m1_3 },
  { "gethostname", (uintptr_t)&gethostname_fake },
  { "if_indextoname", (uintptr_t)&net_null },
  { "inet_ntop", (uintptr_t)&net_null },
  { "inet_pton", (uintptr_t)&net_0 },

  // --- zlib (host -lz) ---
  { "adler32", (uintptr_t)&adler32 },
  { "crc32", (uintptr_t)&crc32 },
  { "deflate", (uintptr_t)&deflate },
  { "deflateEnd", (uintptr_t)&deflateEnd },
  { "deflateInit2_", (uintptr_t)&deflateInit2_ },
  { "deflateReset", (uintptr_t)&deflateReset },
  { "inflate", (uintptr_t)&inflate },
  { "inflateEnd", (uintptr_t)&inflateEnd },
  { "inflateInit2_", (uintptr_t)&inflateInit2_ },
  { "inflateReset", (uintptr_t)&inflateReset },
  { "inflateReset2", (uintptr_t)&inflateReset2 },

  // --- EGL ---
  { "eglGetProcAddress", (uintptr_t)&eglGetProcAddress },

  // --- GLES2 core (mesa) ---
  { "glActiveTexture", (uintptr_t)&glActiveTexture },
  { "glAttachShader", (uintptr_t)&glAttachShader },
  { "glBindAttribLocation", (uintptr_t)&glBindAttribLocation },
  { "glBindTexture", (uintptr_t)&glBindTexture },
  { "glBlendFunc", (uintptr_t)&glBlendFunc },
  { "glClear", (uintptr_t)&glClear },
  { "glClearColor", (uintptr_t)&glClearColor },
  { "glClearStencil", (uintptr_t)&glClearStencil },
  { "glCompileShader", (uintptr_t)&glCompileShader },
  { "glCompressedTexImage2D", (uintptr_t)&glCompressedTexImage2D },
  { "glCreateProgram", (uintptr_t)&glCreateProgram },
  { "glCreateShader", (uintptr_t)&glCreateShader },
  { "glCullFace", (uintptr_t)&glCullFace },
  { "glDeleteProgram", (uintptr_t)&glDeleteProgram },
  { "glDeleteShader", (uintptr_t)&glDeleteShader },
  { "glDeleteTextures", (uintptr_t)&glDeleteTextures },
  { "glDisable", (uintptr_t)&glDisable },
  { "glDrawArrays", (uintptr_t)&glDrawArrays },
  { "glDrawElements", (uintptr_t)&glDrawElements },
  { "glEnable", (uintptr_t)&glEnable },
  { "glEnableVertexAttribArray", (uintptr_t)&glEnableVertexAttribArray },
  { "glFrontFace", (uintptr_t)&glFrontFace },
  { "glGenTextures", (uintptr_t)&glGenTextures },
  { "glGetError", (uintptr_t)&glGetError },
  { "glGetProgramiv", (uintptr_t)&glGetProgramiv },
  { "glGetShaderiv", (uintptr_t)&glGetShaderiv },
  { "glGetString", (uintptr_t)&glGetString },
  { "glGetUniformLocation", (uintptr_t)&glGetUniformLocation },
  { "glIsTexture", (uintptr_t)&glIsTexture },
  { "glLineWidth", (uintptr_t)&glLineWidth },
  { "glLinkProgram", (uintptr_t)&glLinkProgram },
  { "glPixelStorei", (uintptr_t)&glPixelStorei },
  { "glShaderSource", (uintptr_t)&glShaderSource },
  { "glStencilFunc", (uintptr_t)&glStencilFunc },
  { "glStencilOp", (uintptr_t)&glStencilOp },
  { "glTexImage2D", (uintptr_t)&glTexImage2D },
  { "glTexParameteri", (uintptr_t)&glTexParameteri },
  { "glTexSubImage2D", (uintptr_t)&glTexSubImage2D },
  { "glUniform1f", (uintptr_t)&glUniform1f },
  { "glUniform1fv", (uintptr_t)&glUniform1fv },
  { "glUniform1i", (uintptr_t)&glUniform1i },
  { "glUniform3fv", (uintptr_t)&glUniform3fv },
  { "glUniform4fv", (uintptr_t)&glUniform4fv },
  { "glUniformMatrix4fv", (uintptr_t)&glUniformMatrix4fv },
  { "glUseProgram", (uintptr_t)&glUseProgram },
  { "glValidateProgram", (uintptr_t)&glValidateProgram },
  { "glVertexAttribPointer", (uintptr_t)&glVertexAttribPointer },
  { "glViewport", (uintptr_t)&glViewport },
};

static const size_t dynlib_numfunctions = sizeof(dynlib_functions) / sizeof(*dynlib_functions);

void nbajam_resolve_imports(so_module *mod) {
  so_relocate(mod);
  so_resolve(mod, (DynLibFunction *)dynlib_functions, (int)dynlib_numfunctions, 1);
}
