# BAROQUE (iOS, armv7) -> PS Vita: loader notes

Status: loader core validated on host (parse, map, rebase, bind). Vita glue (src/vita_main.c) is UNCOMPILED/UNTESTED.

## Binary facts (measured)
- Mach-O armv7, decrypted (cryptid=0), PIE, base vmaddr 0x1000, image span 0x309000 (~3 MB)
- crt `start` at 0x26e4 (ARM) -> `main` at 0x4508 (Thumb). We call main directly.
- 58 static initializers (__mod_init_func), 6 ObjC classes (__objc_classlist), 40,386 rebases, 722 bind sites / 278 imports
- All bind addends are 0; lazy pointers live in __DATA,__lazy_symbol (pre-resolved at load, dyld_stub_binder never runs)

## Import breakdown (see out/imports.md for the full list)
gles 79 | libc/other 122 | objc classes 35 | C++ 21 | apple consts/funcs 13 | objc runtime 8
Only 32 imports have real shims so far (shims.c); the rest abort with a log line naming the symbol.

## Known hard problems (in priority order)
1. **UIApplicationMain / ObjC**: needs a mini runtime: objc_msgSend, objc_msgSend_stret, objc_msgSendSuper2,
   objc_setProperty, selector uniquing (__objc_selrefs), class_ro_t/method-list parsing for the 6 game classes.
   Apple-framework classes (NSString, NSDictionary, UIView...) can be tiny native stand-ins, 35 total.
2. **softfp**: iOS armv7 passes floats in r0-r3. Build shims with -mfloat-abi=softfp (or generate wrappers) for
   sinf/cosf/powf/atan2f/fmod, glClearColor, glFogf, glLightf, glMaterialf, glTexEnvf, glClearDepthf ...
3. **libSystem struct layouts**: pthread_mutex_t/attr, sem_t, FILE, stat, DIR differ from newlib -> wrap, don't alias.
4. **iostreams**: game owns std::basic_ifstream/ofstream storage (Apple libstdc++ layout). Shim ctor/read/seekg/close
   treating the object as opaque storage holding a FILE*; also operator! (basic_ios::operator!).
5. **GLES1.1 -> vitaGL**: OES_matrix_palette (glCurrentPaletteMatrixOES, glMatrixIndexPointerOES, glWeightPointerOES,
   glLoadPaletteFromModelViewMatrixOES) is not in vitaGL: do CPU skinning in a shim or a vertex-shader path.
   Also OES framebuffer/renderbuffer entry points, glBlendEquationOES, glGenerateMipmapOES.
6. **Media**: 424 .caf (decode offline), 6 .mp4 via sceAvPlayer, AVAudioPlayer/MPMoviePlayer stand-ins.
7. **Blocks**: __NSConcreteStackBlock, _Block_object_assign/dispose imported -> need libBlocksRuntime-compatible shims.

## Milestones
M1 (now): load + inits run, first unimplemented import is named in the log.  M2: UIApplicationMain + first frame (clear color).
M3: title screen (GL + input).  M4: audio/video.  M5: gameplay perf (500 MHz+, check vitaGL limits).
