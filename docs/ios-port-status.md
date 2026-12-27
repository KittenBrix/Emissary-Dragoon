# iOS port: status

What the branch `ios-dragoon-interp` adds to [ios.md](ios.md)'s four remaining items, and what is still unproven.
Everything here was checked by cross-compiling on an Intel Mac (macOS 26.6, Xcode 26.4, iPhoneOS 26.4 SDK). **Nothing
has run on an iPhone or iPad, and nothing was measured on Apple hardware**: no frame rate, memory use or
compatibility is known. No game data was used.

## Building

```sh
git clone https://github.com/AlephZeroChill/Dragoon dragoon && cd dragoon
git checkout 3004f02 && git apply <this repository>/tools/ios/dragoon-ios.patch
DRAGOON_DIR=$PWD BUILD=<folder> VERSION=<version> <this repository>/tools/ios/build-dragoon-engine.sh
```

`$BUILD/engine` then has `libppo_engine_dragoon.a` (arm64, iOS 15.0 and later, 29 MB), `engine-assets/` and
`link-flags.txt`.

## What changed

| Item in ios.md | Done | Not done or unproven |
|---|---|---|
| 1. CMake and cargo | `MKW_PLATFORM_IOS`, and `cargo build --target aarch64-apple-ios` with the SDK and compiler set. `dragoon-capi` and the whole runtime compile, and a small test program links with them. | |
| 2. Interpreter by default | Always on iOS, whatever `BRAWL_DRAGOON_INTERP` says. The code arena is 128 MiB instead of 256. | 128 is a guess, not tuned against Jetsam. `BRAWL_DRAGOON_MEMORY_MB` (48 to 512, iOS only) changes it without a build. |
| 3. Lean memory | `MapSharedViews` uses `vm_allocate` and `vm_remap` on iOS. `MAP_NORESERVE` exists in the iOS SDK, so `Reserve()` is unchanged. | `tests/lean_window_tests.cpp` passes with the `vm_remap` code on macOS x86-64 (4 KiB pages). It has not run on iOS (16 KiB pages, app sandbox). |
| 4. Packaging | The engine as one static library with the launcher's C interface. SDL3 (UIKit, Metal, GameController) and Aurora compile for iOS. | There is no app, `.ipa` or signing here. No touch controls. |

Desktop builds: on macOS x86-64 the generated `build.ninja` is the same as before this branch, except for one more
test (`mkw_lean_window_remap_tests`). The changes to shared files are behind iOS conditions, apart from two that do
the same thing on every platform: `main.cpp` calls `aurora_shutdown` through a function, and `aurora_events.h` has part
of `ExitForAuroraWindowClose` in a function of its own. (The interpreter's profiling counters, off by default, now also
have an arm64 clock.) The runtime and Aurora compile on macOS x86-64. Linux and Windows builds were not tried.

### Dragoon needs a patch

At 3004f02, ios.md's cargo command fails for `aarch64-apple-ios`: `dragoon-x64` does not compile for arm64, and
`dragoon-capi` always depends on it. `tools/ios/dragoon-ios.patch`:

- builds the x86-64 backend only for x86-64 (elsewhere the JIT's constructors return NULL);
- gives `faults::catch` a fallback, which macOS lacked too;
- adds `link_start` and `link_count` to `dragoon_interp_options`, for the next point. Zero means the same as before.

It should go to the Dragoon repository instead of staying here.

### The 8 GiB link table

ios.md does not mention this one. The engine reserves 8 bytes for each possible pc, 8 GiB in one piece, and panics if it
can't. An iOS app without the `com.apple.developer.kernel.extended-virtual-addressing` entitlement is believed to have
too little address space for it (from memory of XNU's limits, not tested on a device). So on iOS the table covers only
0x80000000-0x9FFFFFFF and takes 1 GiB. Any other pc, such as code run at an uncached address, is interpreted one
instruction at a time by `StepOne`: correct, but slow. The return sentinel is one of those pcs, so `RunEngineLoop`
looks for it there on iOS. Dragoon's own test compares the interpreter with the JIT with such a range, and passes on
macOS.

The remaining large reservations are the 1 GiB guest window and the arena.

### Code signing

The interpreter's handlers are ordinary code in the section `__TEXT,__dragoon_interp` (64 KiB in the test program, no
relocations left). `__TEXT` is mapped read and execute, and signing the app covers the section like the rest of the
code. The library does not use `MAP_JIT`, `pthread_jit_write_protect_np` or `shm_open`. This suggests that no JIT
entitlement is needed; only a signed build on a device proves it. The game's own code is data read from the player's
disc, so it is not signed and never mapped executable.

## To check on a device, in this order

1. The app starts: static initialisers run before `main`, and some read settings then, before `launch.env` is known.
2. `vm_remap` over the reserved window works in the sandbox, and so do the 1 GiB reservations.
3. The game boots and draws. Aurora's Metal path is the one Emissary's iOS port uses, but not with this runtime.
4. Memory while playing, against the device's Jetsam limit; then the arena's size. The arena, table and window count only
   for the pages touched.
5. Speed. ios.md's x86-64 figures put the interpreter at about three times the JIT's time per frame.
6. Background and return, closing the game, controllers, sound.

## Known gaps

- **One game per app run.** A second `start` returns `PPO_ENGINE_UNAVAILABLE`. The runtime keeps state that a new game
  would inherit; Emissary's iOS port resets it piece by piece, partly in code Dragoon does not have.
- If the game's thread hangs while closing, nothing ends it: `on_exit` never comes.
- No touch controls: `PPO_ENGINE_TOUCH` is ignored.
- `set_log` does nothing. The runtime writes its own logs under the data directory.
- Built without Brawl Online's core (`BRAWL_ONLINE_ROOT`), so there is no online play. Emissary's port needs a patch to
  that core for iOS.
- The crash and signal handlers of `main.cpp` are installed in the app's process, over the app's own.

## What the launcher would need

The engine is separate from the launcher: its own library, version and assets.

**Entry point.** `const ppo_engine_api *ppo_engine_dragoon(void)`, ABI 1, in `src/ios/dragoon_engine.cpp`.
`src/ios/ppo_engine.h` is a copy of the launcher's header and must follow it.

| Function | Here |
|---|---|
| `info` | id `dragoon`, the version given to the build script (else NULL), core NULL |
| `start` | on the main thread, with a `UIWindowScene*`; reads `launch.env` and `Config.toml` in `data_dir`; `runtime_dir` is `engine-assets` in the app |
| `stop` | asks the game to close; `on_exit` follows, on the game's thread |
| `running`, `probe_disc` | work as described in the header |
| `set_log`, `set_surface` | does nothing; NULL |

The main thread must stay free after `start`, since the engine sends its window work there.

**Manifest.** `ppo-engine.json` with `"v": 1`, `"backend": "dragoon"`, `"hostAbi": 1`, `"version"`, `"core"`, an empty
`"library"` (it is linked into the app), no `core`, `readOnlyCard` or `playback` in `"features"` yet, and `"host"` set to
whatever name the launcher's linked host takes. `"core"` must be a version, and this build has none to give.

**Registration.** In the launcher's `dragoon.rs`: an iOS arm64 build with minimum 15.0. Its check now asks for a JIT for
every build, and iOS must not need one, so that becomes a condition of each build. The linked host needs the getter.

**Linking.** Add `link-flags.txt` and the frameworks SDL and Aurora use: UIKit, Foundation, AVFoundation, AudioToolbox,
CoreAudio, CoreMedia, CoreVideo, CoreGraphics, CoreMotion, CoreHaptics, GameController, Metal, MetalFX, QuartzCore,
OpenGLES, CoreBluetooth, Security, IOKit, UniformTypeIdentifiers; and c++, z, bz2, iconv. This list linked the test
program; it may be longer than needed.

**Beside Emissary in one app.** The two engines share nearly all symbol names. The build script links this one into a
single object that exports only `ppo_engine_dragoon`, so C and C++ names do not clash. Objective-C classes are still
registered by name when the app starts, and both engines bring SDL's (`SDL_uikitview` and others). The runtime then
picks one of each, which is not safe. Before both ship in one app, either they share one SDL, or SDL's classes are
renamed in one of them. A separate framework does not solve it. An app with only one of the engines has no such
problem.
