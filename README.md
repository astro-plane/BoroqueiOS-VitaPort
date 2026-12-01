# Baroque for PS Vita

A loader that runs the iOS version of **BAROQUE: The Dark Twisted Fantasy** (Sting, armv7) natively on a hacked PS Vita. There's no emulation: the game's own ARM code is loaded, linked against hand-written replacements for the iOS frameworks it uses (Objective-C runtime, UIKit, OpenGL ES 1.1, audio, StoreKit) and run on the Vita's CPU, with vitaGL for graphics.

**This repository contains no game content.** You need your own copy of the iOS game. The game files go in `ux0:data/baroque/` on the Vita.

**Required game version:** the iOS IPA **version 1.0** (bundle `jp.co.sting.baroque`, armv7, iOS 6.0 SDK, December 2012, universal iPhone/iPad). The loader patches fixed addresses in this binary (for example the purchase check at `0x70ec` and the camera hooks), so other versions won't line up.

## Status

**Working**
- **Boots and plays:** steady 30 fps in gameplay (the old twice-a-second "tick" and loading hitches are fixed).
- **Widescreen:** 16:9, by telling the game its screen is 568×320 points; touch is rescaled to match.
- **Native controls:** a hook on the game's internal pad, so physical buttons drive the game. Touch still works, and SELECT turns on a pointer for touch-only menus.
- **Camera:** pulled back and raised for third person (written into the game's own view matrix), with wall and ground collision, and the pull-back limited in cutscenes. First-person FOV is 90°.
- **Lighting:** done on the CPU (one directional light, matching the game's values), plus bloom and fog matching the iOS pipeline.
- **Audio:** music and sound effects through a custom mixer.
- **In-game purchase unlock:** `unlock=1` (off by default) makes the purchase check pass, for owners of the game. The App Store can no longer restore it because the game is delisted. A separate offline StoreKit restore adapter (`storekitrestore=1`) is also in `objc_rt.c`.
- **Logging:** asynchronous, so writing logs never touches the memory card from the game thread.

**In progress**
- **FMV playback (`src/movie.c`, `movies=1`):** the opening and two event movies (640×480 H.264) through the Vita's SceAvPlayer, drawn 4:3 centred, skippable with START/✕/○. The player now starts and gets frame memory from vitaGL's pools, but no frames come out yet; the latest build logs allocation counts and player events to find out why. If it fails, the game falls back to skipping the movie as before.
- **Angel colours:** in the angel's post-death scene he rendered solid red (or cyan/magenta). Cause: his see-through overlay pass disables GL_COLOR_MATERIAL, and the CPU lighting always used vertex colours instead of the game's material colour and alpha. Fixed in `gl_shims.c` (`matfix=1`, default on; `matfix=0` restores the old behaviour). Waiting for a test on hardware.

## Goals

1. Get FMV playback producing frames, with sound and correct colours (`movieuv=1` swaps chroma if needed).
2. Confirm the angel fix on hardware and check that no other model changes colour.
3. Controller-driven menus: replace the touch pointer with D-pad focus navigation. The PS2 decompilation ([Arch61s/Baroque-Decomp](https://github.com/Arch61s/Baroque-Decomp)) is a useful reference for how the original menus work.
4. Tune the camera against PS2 reference screenshots (hero about 45% of screen height, lower middle).
5. Clean up leftover diagnostics from the performance investigation.
6. Later: make the loader generic for other iOS games (N.O.V.A. 3 is a likely next target).

## Building

### What you need

**On the computer** (macOS or Linux):
- [vitasdk](https://vitasdk.org), with `VITASDK` set and `$VITASDK/bin` on your `PATH`.
- `cmake` (3.10 or newer), `make`, `curl` and `lftp` (`brew install cmake lftp` on macOS).
- **vitaGL built from source with depth/stencil storage**, which the port's frame pipeline needs:
  ```
  git clone https://github.com/Rinnegatamante/vitaGL.git ~/vitaGL
  cd ~/vitaGL && make STORE_DEPTH_STENCIL=1 install
  ```
  `install` copies `libvitaGL.a` and `vitaGL.h` into `$VITASDK/arm-vita-eabi/`.
- vitaGL's dependencies **vitaShaRK**, **SceShaccCgExt** and **math-neon**. These usually come with vitasdk's package manager (`vdpm`); check that `libvitashark.a`, `libSceShaccCgExt.a` and `libmathneon.a` are in `$VITASDK/arm-vita-eabi/lib`.
- **kubridge**: `kubridge.h` in `$VITASDK/arm-vita-eabi/include` and `libkubridge_stub.a` in `$VITASDK/arm-vita-eabi/lib`.

If you have more than one vitasdk installed, make sure `VITASDK` points at the one with vitaGL and kubridge in it. A missing `kubridge.h` error usually means the wrong SDK is selected.

**On the Vita:**
- A hacked Vita (HENkaku/h-encore or Ensō) with **VitaShell**.
- The **kubridge kernel plugin**: `kubridge.skprx` in `ur0:tai/`, listed under `*KERNEL` in `ur0:tai/config.txt`, then reboot.
- The game files: copy the **contents** of `Payload/BAROQUE.app` from your IPA (version 1.0, see above) into `ux0:data/baroque/`. That folder also holds `vita.cfg` and the logs.

### First build and install

```
export VITASDK=$HOME/vitasdk && export PATH=$VITASDK/bin:$PATH
cd ~/baroque_vita
mkdir -p build && cd build
cmake -DCMAKE_POLICY_VERSION_MINIMUM=3.5 .. && make
```

This produces `build/baroque.vpk` (title ID `BARQ00001`). Copy it to the Vita and install it once with VitaShell. That creates the LiveArea bubble "Baroque (loader WIP)".

### Everyday builds

After the first install, only `eboot.bin` changes, and `go.sh` handles it:

```
export VITASDK=$HOME/vitasdk && export PATH=$VITASDK/bin:$PATH
bash ~/baroque_vita/go.sh
```

`go.sh`:
1. Builds with several optimisation variants (`-O2`, `-Os`, …) until one succeeds, because the Vita's ELF converter is picky. A link error stops it at once and prints the missing symbols.
2. Uploads `build/baroque.self` to `ux0:app/BARQ00001/eboot.bin` over VitaShell's FTP.

Before running it:
- **Set your Vita's IP address.** `go.sh` and `logs.sh` use `192.168.0.19:1337`; change it if your Vita has a different address.
- On the Vita, **close the game** and start VitaShell's FTP server with **SELECT**.
- Close FileZilla or any other FTP client: VitaShell allows very few connections.

The build prints `BUILD OK, variant: [...]` and then `UPLOAD DONE`. Launch the game from its bubble.

### Common build problems

| Message | Cause | Fix |
|---|---|---|
| `kubridge.h: No such file or directory` | `VITASDK` points at an SDK without kubridge | Export the right `VITASDK`, or install kubridge into this one |
| `implicit declaration of function ...` | A missing include | Add the `psp2/...` header that declares it |
| `LINK PROBLEM` from `go.sh` | A stub library isn't installed | Install the library named in the `undefined reference` lines |
| `SceAvPlayer stub not found: movies disabled` | No AvPlayer stub in this SDK | Not fatal: the build works, and movies are skipped |

## Testing loop

1. Build and upload with `go.sh`.
2. Start the game, then save the log to your Desktop with `bash logs.sh`.
3. **Line 1 of `loader.txt` must read `[baroque] BUILD updateN …`** for the build you expect. Stale logs have caused confusion before.
4. Crashes write `ux0:data/psp2core-…-eboot.bin.psp2dmp`; `tools/crash.py` helps read them.

## Configuration

`ux0:data/baroque/vita.cfg`, one `key=value` per line, read at start-up. Every risky feature has a switch, so it can be turned off without a rebuild. Commonly used:

| Key | Default | What it does |
|---|---|---|
| `unlock` | 0 | Treat the in-app purchase as owned |
| `storekitrestore` | 0 | Offline StoreKit restore adapter |
| `movies` | 0 | Play FMVs with SceAvPlayer (otherwise they're skipped) |
| `movieuv` | 0 | Swap chroma order if movie colours look wrong |
| `matfix` | 1 | Use material colours when colour-material is off (angel fix) |
| `nolight` / `nospec` / `nocolormat` | 0 | Lighting debug switches |
| `debugkeys` | 0 | L+R+SELECT writes a draw-call capture (`dump_NN.txt`). **Tap, don't hold**: one capture can take ~9 s |
| `campull`, `camzoom`, `camraise`, `fpfov` | | Camera tuning |

The full list is in `HANDOFF.md`, section 7.

## Source map

| File | What it does |
|---|---|
| `src/vita_main.c` | Entry point: loads and patches the game binary, controller hook, unlock patch |
| `src/macho.c` | Mach-O loader: map, rebase, bind |
| `src/objc_rt.c` | Minimal Objective-C runtime and Foundation/UIKit/StoreKit stand-ins, run loop, notifications |
| `src/gl_shims.c` | OpenGL ES 1.1 → vitaGL translation, CPU lighting, FBO pipeline, debug captures, movie display |
| `src/movie.c` | FMV playback through SceAvPlayer |
| `src/audio.c` | Sound mixer |
| `src/libc_shims.c`, `src/sys_shims.c`, `src/shims.c` | libSystem/libc replacements (struct layouts, threads, files) |
| `src/pvrtc.c` | PVRTC texture decoding |
| `src/sjis.c` | Shift-JIS text conversion |
| `tools/` | Log and crash analysis scripts |

## Hard-won rules

Read `HANDOFF.md` before changing anything. The ones that cause most crashes:
- **Floats are softfp** on iOS: shims that take or return floats must be declared `SOFT`.
- **iOS only keeps 4-byte stack alignment**; newlib file I/O and threads need 8. Call through `aligned_call` from guest context.
- **r9 is scratch on iOS** but callee-saved for us; host → guest calls go through `guest_call2`.
- **Never touch the memory card from the game thread during play** (20–80 ms stalls).
