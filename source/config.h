/* config.h -- NBA Jam Switch wrapper configuration.
 * MIT license; see LICENSE. */

#ifndef __CONFIG_H__
#define __CONFIG_H__

// libnbajam.so is fopen()'d relative to the NRO's directory (the homebrew CWD),
// so keep it a bare filename: place the NRO next to it in /switch/nbajam_nx/.
#define SO_NAME "libnbajam.so"
#define NIMBLE_SO_NAME "libNimble.so"
#define CONFIG_NAME "config.txt"
#define LOG_NAME "nbajam_debug.log"

// '/'-absolute paths resolved against the default sdmc device. DATA_ROOT holds
// the app tree the user prepared under release/switch/nbajam_nx/ (libnbajam.so,
// libNimble.so, main.obb, assets/). SAVE_ROOT holds saves/config.
// Overridable from config.txt.
#define DEFAULT_DATA_ROOT "/switch/nbajam_nx"
#define DEFAULT_SAVE_ROOT "/switch/nbajam_nx/save"

// absolute so the log lands in the app dir regardless of the launch CWD
#define LOG_PATH DEFAULT_DATA_ROOT "/nbajam_debug.log"

// Master debug switch: log file (<data_root>/nbajam_debug.log), nxlink stdout,
// and all debugPrintf/[io]/[audio] output. Off for release.
#define DEBUG_LOG 0
// Per-file-operation logging (open/stat/access/fopen). Very noisy and slow
// (one fflush per line during asset loading); requires DEBUG_LOG too.
#define VERBOSE_IO 0

extern int screen_width;
extern int screen_height;

// Android package id the game expects for its data paths.
#define ANDROID_PKG "com.eamobile.nbajam_row_wf"

// language index for config.txt `language`:
// 0 en  1 fr  2 de  3 it  4 es  5 ja  6 ko  7 zh-Hans  (the 8 the game ships)
#define LANG_DEFAULT 0

typedef struct {
  int screen_width;   // -1 = auto
  int screen_height;
  int swap_ab;        // 0 = A confirms (Nintendo, default); 1 = B confirms (PlayStation)
  int language;       // see indices above
  char data_root[256];
  char save_root[256];
} Config;

extern Config config;

int read_config(const char *file);
int write_config(const char *file);

// language index -> game code ("en") / device locale ("en_US") / region ("US")
const char *language_code(int lang);
const char *language_locale(int lang);
const char *language_region(int lang);

#endif
