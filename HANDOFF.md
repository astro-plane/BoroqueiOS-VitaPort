# Baroque (iOS) on a hacked PS Vita — HANDOFF

Last updated: 8 Nov 2026, at **update174**. Read this whole file before changing anything.

## 1. What this is

This is a university computer-engineering project. It runs the **iOS** game *Baroque: The Dark Twisted Fantasy* (2012, Sting; armv7 Mach-O, iOS 6 SDK, Alchemy/Intrinsic engine, OpenGL ES 1.1) on a hacked PS Vita.

It works the same way as the Android "so-loader" ports:
- A **custom Mach-O loader** maps the game binary.
- The game's own ARM/Thumb code runs **natively** on the Vita CPU.
- Everything the game imports (libc, pthreads, the Objective-C runtime, UIKit/Foundation stand-ins, OpenGL ES 1.1, AVAudioPlayer) is re-implemented in `src/` on top of vitasdk + **vitaGL**.

- Source: `~/baroque_vita` on the user's Intel Mac (zsh). vitaGL source: `~/vitaGL` (rebuilt with `STORE_DEPTH_STENCIL`; the old lib is `~/libvitaGL_backup.a`).
- Vita app id `BARQ00001`. The game data is the IPA's `Payload/BAROQUE.app` contents on the Vita. Config and logs live in `ux0:data/baroque/`.
- The Vita's IP is `192.168.0.19`. FTP runs on port 1337 (VitaShell, press SELECT to start the FTP server).

## 2. Working loop (the user has no debugger; keep instructions copy-paste exact)

1. The AI edits the files in `src/` and sends `baroque_updateN.zip` containing only the changed files (paths `src/...`, `tools/...`, `CMakeLists.txt`).
2. The user installs and builds:
   `cd ~ && unzip -o ~/Downloads/baroque_updateN.zip -d ~/baroque_vita && bash ~/baroque_vita/go.sh`
   `go.sh` builds with cmake/vitasdk, trying several optimisation variants, then uploads `eboot.bin` over FTP. Close the game on the Vita before uploading.
3. Logs: `bash ~/baroque_vita/logs.sh` saves `loader.txt` to the Desktop. **Line 1 is `[baroque] BUILD updateN …`. Always check it matches the build you expect**, because stale logs have caused confusion before.
4. Crashes: the Vita writes `ux0:data/psp2core-<time>-…-eboot.bin.psp2dmp`. The newest dump has the biggest number.
   - Fetch: `cd ~/Desktop && curl -O "ftp://192.168.0.19:1337/ux0:/data/<exact name>"`. Quit FileZilla first, because VitaShell allows very few connections.
   - Symbols must come from **the same build**: `~/baroque_vita/build/baroque`, the unstripped ELF.
   - Analyse: `python3 ~/baroque_vita/tools/crash.py <dump> ~/baroque_vita/build/baroque`. It prints threads, pc/lr symbols and stack return addresses.
   - The ELF is linked at 0x81000000. The runtime base varies per build and the script reads it from MODULE_INFO.
   - Guest (game) addresses are 0x98xxxxxx. Guest vm address = addr − 0x98000000 + 0x1000.
5. The AI sandbox has no vitasdk. Syntax-check with `gcc -fsyntax-only -w -I<dir of empty fake psp2/*.h, vitaGL.h, kubridge.h>`. Only errors about `Sce*` types, `SCE_*` constants and struct members (`buttons`, `report`…) are expected; any other error is real.
6. Every risky feature sits behind a `vita.cfg` switch, so the user can turn it off without a rebuild.

## 3. Source map (`src/`)

| file | role |
|---|---|
| `vita_main.c` | entry; memblocks via kubridge; runs the guest initializers and `main` via `guest_call2`; clocks 444/222/222/166; **button → virtual touch mapping** (`pad_virtual`, `pad_cfg_line`, `pad_init`); BUILD banner |
| `macho.c/.h` | Mach-O parser/mapper at `LOAD_BASE 0x98000000`, rebases and binds |
| `shims.c`, `libc_shims.c`, `sys_shims.c` | libc/stdio/pthread/semaphore/file shims; usleep pacing hook; watchdog thread (`[hb]` lines); `w_qsort` |
| `objc_rt.c/.h` | mini ObjC runtime and Foundation/UIKit stand-ins; NSTimer run loop; touch → `touchesBegan/Moved/Ended`; AVAudioPlayer methods; `msg()` → `call_guest5` |
| `audio.c` | CAF/IMA4 decoder and mixer; MAIN port 48 kHz; mixer thread priority 65 on core 2 |
| `gl_shims.c` (~175 KB) | every GL ES 1.1/OES entry point → vitaGL; frame present; vita.cfg parser; profiler; GPU lighting shader; draw batching; debug captures |
| `pvrtc.c` | software PVRTC decoder (diagnostics only) |
| `sjis.c/.h` | Shift-JIS ↔ UTF-8 |
| `tools/bgm.sh` | converts the BGM (AAC) to IMA4 on the Mac with afconvert, already done |
| `tools/crash.py` | crash-dump reader (section 2) |
| `bqlog.h` | force-included: makes `fflush(stderr)` a no-op (stderr is buffered and flushed by a background thread) |

## 4. ABI rules — the source of most crashes

Calling between Vita (AAPCS) code and iOS armv7 code has three traps:

1. **Floats are softfp.** iOS passes floats in core registers. Shims that take or return floats are declared `SOFT` (`__attribute__((pcs("aapcs")))`).
2. **Stack alignment.** iOS keeps only 4-byte stack alignment, but newlib file I/O and threading need 8.
   - Shims doing file I/O or other heavy libc work from guest context go through `aligned_call` (objc_rt.c) or `ALIGN_TRAMP` (GL wrappers).
   - **Never do `fopen`/`sscanf`-heavy work inside guest callbacks** (the run loop, touch, timers). update125 crashed in `_fopen_r` that way.
   - Read config in `gl_init` (called from `main` on the host stack) instead. Pad settings are parsed there through `pad_cfg_line`.
3. **r9 is scratch on iOS** but callee-saved for us. Any host → guest call must save r9.
   - Done by `guest_call2` (vita_main.c; used for the initializers, main, thread start and qsort comparators) and `call_guest5` (objc_rt.c; every `msg()`).
   - Before update127 this caused "random" crashes that came and went with unrelated code changes. update121/122 crashed in fprintf in the init loop (format pointer kept in r9); update126 crashed in the touch loop.
   - **Any new place that calls a guest function pointer must use these wrappers.**

## 5. Status (update174, 8 Nov 2026)

Working, confirmed on hardware:
- Boot, menus, gameplay, cutscenes, sound and music, Shift-JIS text.
- **Steady 30 fps in gameplay** (occasional 29). The twice-a-second "tick" and the load hitches are fixed (section 6).
- **16:9 widescreen**: the game is told its screen is 568×320 points (iPhone 5 size). It lays out its HUD for 568 but hit-tests touches in a 480-wide space, so touch x is scaled by 480/width before the game sees it (`gl_touch_sx`).
- **Native controller input** through a hook on the game's internal pad (section 7a). Touch still works, and SELECT turns on a pointer for the touch menus.

New in update174, not yet confirmed on hardware:
- **Camera pulled back and up**: `camzoom` 1.6, `camraise` 60, applied after the game's camera update.
- **First-person FOV 90** (horizontal), applied while the camera is in first-person mode.

Open items:
1. Tune the camera against the user's PS2 reference screenshot (red courtyard). On PS2 the hero is about 45% of screen height and sits in the lower middle.
2. Cleanup: the tick investigation left many diagnostics in gl_shims, objc_rt and sys_shims (gap finder, wait sampler thread, clock call chains, execute-state histograms, per-frame sync counters). Remove them or put them behind one `debug=1` switch.
3. Later: making the loader generic for the next games (N.O.V.A. 3 is the likely next target; a Modern Combat 3 Vita port exists via the Android so-loader route).

## 5b. Third-person camera zoom-out (update176-190, confirmed working)
The game's own camera distance could not be changed (globals 185/300, eye +0x7c, cam +0x48 all had no visible effect),
so the zoom-out is done in GL (gl_shims w_glLoadMatrixf): every perspective modelview gets an eye-space shift of
`campull` back (default 165) and `camraise` up (default -20) plus a world-up lift so the camera never sits lower than the
game's own. proj_adjust extends the far plane by campull*1.5; fog start/end are shifted by the pull actually applied.
- **Per frame, from the pad hook (cam_frame):** gameplay = `**(nl 0x26045c) & 3` and third person (`*O & 0x20` clear).
  Do NOT drive it from the camera update call (0x2cc7c): the game only calls that while the hero's +0x24 bit 0 is set,
  which stays clear at story start / after first person until the right stick moves (update187).
- **Camera data:** cam = *(O+4); rotation rows at +0x18/+0x28/+0x38 (+0x38 = Z axis, target->eye), position +0x48 = the
  drawn camera. Hero position = `*(*(*(nl 0x260434)+0x14)+0x20)+0xc`. Look-at = point on the view ray nearest the hero.
- **Cutscenes:** pull-back only while the camera looks at the hero (ray passes within 160 of him, 100..700 away).
- **Walls/ground:** the game's sphere sweep `0x3ad5c(origin, offset, &radius=20)` (non-zero = hit; its follow camera
  uses it at 0x767ec) from look-at to the pulled-back eye; on a hit a 4-step binary search finds the pull that fits.
  Smoothing: pull in over ~6 frames, hold 20 frames, ease out 5%/frame (update184 - instant pull-in made it bounce).
- **HUD:** drawn under the same perspective with depth test on. It is recognised by a modelview with no rotation and
  skipped - but only while the camera is tilted (|sin pitch| >= 0.01). A level camera lined up behind the hero gives the
  hero/weapons rotation-free modelviews too (update190 fix for floating weapons / "original zoom until stick moves").
- **First person:** FOV `fpfov` (90) set in proj_adjust, gated on follow-active (menus are 3D).
- **update202/203 (default now, `camreal=1`): the pull-back goes into the game's own view matrix** instead of the GL
  modelview: a column-major 4x4 in the heap (found at 0x9829d150; located each frame by `v_find` = rotation equals the
  transpose of cam +0x18, translation ~ -R*pos), written at the start of the frame (pad hook) and again at glClear.
  This fixed floors/objects disappearing: the game culls with that matrix, so with the GL-only shift it skipped
  anything only the pulled-back camera could see. GL shift stays as the fallback when the matrix isn't found
  (`camreal=0` forces the old way). Moving cam +0x48 (update197) has no effect - it is not what is drawn.
- Diagnostics still in: `[cam]` (per 2 s), `[pull]` (per 30 frames), `[sa]`, `[vreal]` lines; cam_scan (off) finds copies.

## 6. Performance work and the "tick" (don't redo)

**Threads (important):**
- The game's real engine (whole game loop, all drawing) runs on the thread it creates at launch (`pthread_create` fn vm4139 → 0x46a4).
- The iOS main thread only pumps the NSTimer `execute` and input.
- update165 pins the engine thread to **core 1 at priority 100** (the game asks for priority 1.0). The UI/main thread goes to **core 2**, next to the audio mixer (priority 65). The watchdog and log writer run on core 0.
- Leave vitaGL's garbage-collector thread on any core; moving it to core 0 (update166) made things worse.
- cfg: `workercore=`, `maincore=`.

**Frame pacing:**
- `pace=2` (default): the game's own frame limiter is the only clock.
  - The limiter is at vm 0xaec14. Its budget is 1000/fps ms.
  - Its fps comes from an int at 0x297c20 (nl ptr 0x260554). The game sets 20; the pad hook rewrites it to `fps=` (30) every frame.
  - Its frame skip (skip counter 0x2d3db0, stores at 0xaecb4/0xaecbc) is NOPed at load (`frameskip=1` keeps it).
- The NSTimer `execute` has interval 1/30. My run loop fires frame timers (interval ≤ 50 ms) on every pass, so they don't add a second clock.
- The run loop and the game clock use the Vita process timer (`sceKernelGetProcessTimeWide`), not gettimeofday.

**THE TICK — root cause:** memory-card I/O on the engine thread.
- **The trigger:** any fopen/fwrite on ux0 blocks the calling thread 20–80 ms; the wait sampler showed the waitType 0x10 object 1065d.
- **Old offenders, now removed:**
  - a debug `dumpdraw.flag` fopen every 15 frames (2/s);
  - the per-second `[perf]`/`[prof]` fprintfs (1/s);
  - unbuffered stderr in general.
- **Now:** stderr is fully buffered (256 KB). A low-priority core-0 thread flushes it every 0.25 s. `fflush(stderr)` is a no-op through `src/bqlog.h`, which CMake force-includes. The game's own `_fflush` maps to `bq_fflush`. Per-second stats go through `plog()` (gl_shims), its own async buffer.
- **`synclog=1` restores immediate writes** for crash hunting.
- **Rule: never touch the memory card from the game thread during play.**
- Data files the game opens (fopen "r", ifstream) get 64 KB stdio buffers, which makes loads faster.

**Earlier work, still in place:**
- draw batching (`batch=1`) and the redundant-state filter;
- GPU lighting shader (`gpulight=1`);
- texture alpha scan and dumps only with `texdiag=1`;
- mallinfo only every 10 s.

**Diagnostics in the profiler (once per second, worst frame):**
- buckets (draws, uploads, swap, sleeping, rest);
- frames over 40/50 ms;
- GL calls, objc messages and clock reads per frame;
- biggest gap between GL calls;
- engine-thread run time and preemptions (`sceKernelGetThreadInfo`);
- wait-sampler categories.
These found the tick. Keep the method: measure where the thread *waits*, not just where it runs.

## 7. vita.cfg keys (`ux0:data/baroque/vita.cfg`, one `key=value` per line)

- **Display/perf:** `width` (default 568), `height`, `scale`, `fps` (30), `pace` (2), `frameskip` (0), `gameclock` (0), `workercore` (1), `maincore` (2), `parambuf`, `gpulight`, `lightmt`, `batch`, `statefilter`, `glcheck`, `synclog`
- **Camera/view:**
  - `camzoom` (1.6, 1 = iOS) and `camraise` (60): third-person camera pulled back and up;
  - `fpfov` (90): first-person horizontal FOV in degrees;
  - `fov` (1.0): widens every perspective;
  - `campull` / `camraise` in gl_shims: old matrix approach, off, it broke the menus;
  - `camdist` / `camdistance`: old approaches, off.
- **Rendering:** `cpulight nolight nofog charfog bloom fxalpha fxcull fxmode cull view normalize fixfmt nocolormat nospec swpvrtc pvrtcvar reupload depthrange tracefrom`
- **Debug:**
  - `debugkeys`: L+R+SELECT capture, R+SELECT debug modes, L+START fast-forward;
  - `texdiag`: texture alpha scan and dumps;
  - `padspy`: controller logging.
- **Audio:** `volume`, `nosound`, `audiocore`
- **Controls:**
  - `nativepad` (1)
  - `rscale` (2.1) and `rcurve` (1.8): camera stick
  - `rinverty`, `lscale`, `deadzone`
  - `quickturn` (frames, 1 = instant like the PS2)
  - `rearitems` (1), `pointerspeed`
  - `pad=0` turns off the virtual touches
  - `padlog`, `hudanchor` (0), `touchscale` (auto 480/width)
  - `lstick`, `rstick`
  - `pos_<target>=x,y` (480-wide touch space), `btn_<button>=<target>`, `ps2_<button>=<hex PS2 bits>`

### 7a. Controls (update141+)

| Vita | Does | How |
|---|---|---|
| Left stick | Move (analog) | pad +0x1c/+0x20/+0x24 (x, y, magnitude) |
| Right stick | Camera | pad +0x28/+0x2c/+0x30 |
| ✕ | Attack | tap → R2 (0x200) pressed on release; hold ≥ 12 frames → R1 (0x800) held = charge |
| △ | Map | R3 (0x4) |
| ○ | Use item | virtual touch on the item slot |
| □ | ITEM | HUD touch |
| L | VIEW | HUD touch |
| R | LOCK | HUD touch |
| START | Pause | HUD touch |
| D-pad ← / → | Previous / next item | touches on the item arrows |
| D-pad ↓ | Quick turn | calls the game's turn routine 0x2e70c(obj, π) on obj = *(*(nl 0x260434) + 0x14); instant by default |
| D-pad ↑ | Camera re-centre | calls 0x76270(*(O + 4)), the routine the double-tap uses |
| SELECT | Pointer mode | left stick/D-pad move a crosshair, ✕ taps |
| Rear touch left / right | Previous / next item | |
| START + SELECT | Quit | |

Notes on the camera stick and the pad:
- The game ignores each camera axis below 0.5, so values start at 0.5 and add |stick|^rcurve × (rscale − 0.5).
- The pad object is the value of nl 0x2603ac.
- The pad's key-config table is at pad+0x320. Slot 8 is CONFIG; pressing it opened the config menu.
- Pad::Update (0xd470) is called from 0xd56a. It is redirected through a cave in the unused `__stub_helper` (0x2188bc) to `pad_hook_entry` (vita_main.c).
- The camera update call at 0x2cc7c goes through cave+8 to `cam_hook_entry`.
- The on-screen stick sprites (pad+0x240/+0x244, colour through lookup 0xb02e4) are made invisible unless a real finger is on the stick (`hidestick`).

## 8. Game/engine facts worth knowing

- **Frame pipeline:** FBO1 is the scene (480×320 + 16-bit depth). FBO3 is the bright pass (REVERSE_SUBTRACT threshold), FBO2 the blur, FBO4 the composite (tex1 + tex2 at alpha 102 × `bloom`). The shim then presents the final texture (`present_fallback` + `present_restore`).
- **vitaGL quirks:**
  - It loses depth/blend/etc. state on framebuffer bind, so `depth_reapply()` re-sends it after every FBO bind and clear.
  - The alpha-test ref is ignored.
  - Any GL state the shim changes for itself must be restored, because the game sets some state only once. That was the update107 bug (texenv left on REPLACE).
- **Lighting:** one directional light. Ambient (0.35, 0.30, 0.25), diffuse (0.75, 0.65, 0.55). Linear fog 610.5–1100, dark red in gameplay, black in cutscenes.
- **Audio:**
  - Sound effects are IMA4 CAF.
  - The BGM was converted from AAC to IMA4 32 kHz stereo with `tools/bgm.sh`. The originals are in `~/baroque_bgm/orig`.
  - CAF 'desc' chunk offsets: rate at 0, format at 8, bytes per packet at 16, frames per packet at 20, channels at **24**.
  - The game creates a new AVAudioPlayer per play. Voices are pooled per sound, and sounds are cached by path.
- **Threads:** the iOS main thread runs the NSTimer run loop. The timer `execute` has interval 1/30 and only pumps; the real game loop runs on the game-created engine thread (vm4139), see section 6. Named semaphores `alchemyNNN` act as mutexes and never contend.
- **Watchdog:** it forces a crash dump if a semaphore blocks for 6 s, or if there is no semaphore activity for 12 s after beat 30.

## 9. Lessons / traps

- **Memory-card I/O on the game thread = hitches** (20–80 ms per open or write). Log asynchronously, buffer file reads, and never poll for files in a frame loop.
- **Find the right thread first.** The game draws on its own engine thread, not the iOS main thread. Several rounds were wasted measuring the wrong thread and blaming clocks.
- **Two clocks fight.** Only one thing may pace frames (now the game's own limiter at 30).
- **Variadic printf of doubles from objc_rt.c prints garbage.** Print integers (µs) instead. A "garbled" timer interval turned out to be only the print.
- **Patching guest code:** do it in the staging buffer before `commit_image`, check the original bytes first, and go through caves in `__stub_helper` (unused, because all imports are bound eagerly). Thumb BL encoding is in `enc_bl`.
- **Every guest-function call from host code goes through `guest_call2`** (r9), and the hooks align the stack.

- Check the BUILD banner on every log.
- Mysterious crashes in libc called from our code right after guest code ran: suspect r9 or stack alignment first (section 4).
- Measure, don't guess. Use the profiler lines and in-frame readbacks, not screenshots. Per-draw GPU readbacks distort timing and once produced a false "NaN hero".
- Keep diagnostics off by default. They cost real frame time (texture scan, file dumps, mallinfo).
- AI-generated descriptions of the iOS controls the user found online were partly wrong; verify against screenshots or the binary.
- The user is non-technical with the toolchain, works on an Intel Mac, and prefers one exact command at a time. FileZilla/Cyberduck have been unreliable; use curl/lftp commands. Desktop icons may be hidden; `open -R <file>` reveals a file in Finder.
