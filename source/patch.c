/* patch.c -- game-specific patches for libnbajam.so.
 *
 * The PS Vita port hooks a number of internal functions (MenuManager quit
 * flow, PhysFS redirection, OpenAL bridging) using trampoline hooks that call
 * back into the original (SO_CONTINUE). The Switch so_util hook_arm64() is a
 * destructive first-instructions overwrite with no continue support, and most
 * of those hooks are Vita-specific workarounds (slow IO, no OpenSLES). So we
 * start with an empty patch set and add arm64-safe hooks here as on-device
 * testing reveals the need. MIT license; see LICENSE. */

#include "patch.h"
#include "so_util.h"
#include "util.h"

void so_patch(so_module *mod) {
  (void)mod;
  // Intentionally empty for the first bring-up. Candidates to add later:
  //  - _ZN13BGAppDelegate16getFreeDiskSpaceEv -> report free space
  //  - alc_opensles_init / alc_opensles_probe -> ret0 (once audio is wired up)
}
