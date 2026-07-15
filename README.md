<h1 align="center">NBA Jam · Nintendo Switch port</h1>
<div align="center"><img src="extras\NBAJamLogoReboot.webp" width="256"></div>

A wrapper/loader that runs the **Android release of NBA Jam (v4.00.80)** on the
Nintendo Switch. It loads the original `arm64-v8a` game binary
(`libnbajam.so`), provides a minimal Android-like environment (fake JNI, a
bionic→newlib libc shim, and a GLES2/EGL import table backed by mesa), and drives
the game's `NBAJamActivity` native lifecycle directly.

### How to install

On your SD card, the app lives in `/switch/nbajam_nx/`. Copy the contents of
this repo's `release/switch/nbajam_nx/` there:

```
/switch/nbajam_nx/nbajam.nro       <- the port (this repo builds it)
/switch/nbajam_nx/libnbajam.so     <- arm64-v8a game binary (from the APK)
/switch/nbajam_nx/libNimble.so     <- EA Nimble (from the APK)
/switch/nbajam_nx/main.obb         <- game data (from the OBB)
/switch/nbajam_nx/assets/          <- extra assets
```

`libnbajam.so` must be the **arm64-v8a** library from NBA Jam **v4.00.80**
(`lib/arm64-v8a/libnbajam.so` inside the APK) — not the armeabi-v7a one.

Launch it through a **game/title override** (hold R on a game and open it) or a
forwarder, so the port runs with full RAM. It will not work in applet/album mode.

Saves and `config.txt` live in `/switch/nbajam_nx/save/`.

`config.txt` keys:
* `screen_width` / `screen_height` — `-1` = auto (1080p docked, 720p handheld).
* `swap_ab` — `1` = confirm on B (PlayStation-style), `0` = confirm on A (default).
* `language` — game UI language: `0` en · `1` fr · `2` de · `3` it · `4` es ·
  `5` ja · `6` ko · `7` zh-Hans. Written to the game's `Language` file on boot.

### How to build

You need devkitA64 (devkitPro) with these packages:

* `switch-mesa`
* `switch-libdrm_nouveau`
* `switch-zlib`

Then, from the **devkitPro msys2 shell**:

```sh
make
```

On this machine, `build.sh` / `msbuild.sh` wrap that with the right environment.
`msbuild.sh` runs `make` inside the devkitPro **msys2** shell (where
`/opt/devkitpro` exists and the native toolchain finds a writable `TMP`); env
vars do not reliably cross the git-bash↔msys2 runtimes, so the build must run
inside msys2. The output is `nbajam.nro`.

### Credits
- <b>elliencode</b> - the original Android so-loader
- <b>fgsfds</b> and <b>NaGaa95</b> - the Switch so-loader groundwork reused here.
### Legal

This project has no affiliation with Electronic Arts or the NBA. It contains no
game code or assets — you must legally own NBA Jam and supply your own
`libnbajam.so`, `libNimble.so` and `main.obb`. Source under the MIT License;
see LICENSE.
