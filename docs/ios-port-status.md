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

`$BUILD/engine` then has `libppo_engine_dragoon.a` (arm64, iOS 15.0 and later, 29 MB), `engine-assets/`,
`link-flags.txt` and `version`. [tools/ios/test-app](../tools/ios/test-app/README.md) is an app with only this engine;
an unsigned build of it links.

## What changed

| Item in ios.md | Done | Not done or unproven |
|---|---|---|
| 1. CMake and cargo | `MKW_PLATFORM_IOS`, and `cargo build --target aarch64-apple-ios` with the SDK and compiler set. `dragoon-capi` and the whole runtime compile, and a small test program links with them. | |
| 2. Interpreter by default | Always on iOS, whatever `BRAWL_DRAGOON_INTERP` says. The code arena is 128 MiB instead of 256. | 128 is not tuned: see "The size for code". |
| 3. Lean memory | `MapSharedViews` uses `vm_allocate` and `vm_remap` on iOS. `MAP_NORESERVE` exists in the iOS SDK, so `Reserve()` is unchanged. | `tests/lean_window_tests.cpp` passes with the `vm_remap` code on macOS x86-64 (4 KiB pages). It has not run on iOS (16 KiB pages, app sandbox). |
| 4. Packaging | The engine as one static library with the launcher's C interface. SDL3 (UIKit, Metal, GameController) and Aurora compile for iOS. | A test app, never signed or run here. No touch controls. |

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
- adds `link_start` and `link_count` to `dragoon_interp_options`, for the next point. Zero means the same as before;
- makes the interpreter's constructors return NULL when there is too little address space, instead of a panic that ends
  the app.

It should go to the Dragoon repository instead of staying here ([upstream-for-bella.md](upstream-for-bella.md)).

### The 8 GiB link table

ios.md does not mention this one. The engine reserves 8 bytes for each possible pc, 8 GiB in one piece, and panics if it
can't. An iOS app without the `com.apple.developer.kernel.extended-virtual-addressing` entitlement is believed to have
too little address space for it (from memory of XNU's limits, not tested on a device). So on iOS the table covers only
0x80000000-0x9FFFFFFF and takes 1 GiB. Any other pc, such as code run at an uncached address, is interpreted one
instruction at a time by `StepOne`: correct, but slow. The return sentinel is one of those pcs, so `RunEngineLoop`
looks for it there on iOS. Dragoon's own test compares the interpreter with the JIT with such a range, and passes on
macOS.

If iOS refuses the table or the arena, smaller ones are tried, each with a line in the log:

| Table for | Its size | Arena |
|---|---|---|
| 0x80000000-0x9FFFFFFF | 1 GiB | 128 MiB, or what is set |
| 0x80000000-0x93FFFFFF, all of the game's memory | 640 MiB | 48 MiB |
| 0x80000000-0x817FFFFF, the first memory only | 48 MiB | 48 MiB |

The last is for finding out more than for playing: code in the second memory is interpreted one instruction at a time,
and hooks there are not seen (each gives a warning in the log). If that fails too, the game ends with a message that
names the entitlement. Dragoon's `tests/address_space.rs` checks the NULL and the next try on macOS; the steps in
`dragoon_backend.cpp` have only been compiled.

The 1 GiB guest window comes before all this and has no smaller form.

### The size for code

The arena is reserved address space, and only the pages in use count against the app's memory limit. So its size is a
cap on what the code can grow to, not a cost at the start. Half is kept back from code compiled ahead of time. When all
is used, the engine drops everything and compiles again: a stutter, not a crash. A size too big risks the app being
killed for memory, one too small risks those stutters. 128 MiB is half the desktop's and far below what is believed to
be a current iPad's limit. Whether the game fills it is unknown. `BRAWL_DRAGOON_MEMORY_MB` (48 to 512, iOS only) changes
it without a build, and the log says at the start how much memory iOS gives the app.

### Code signing

The interpreter's handlers are ordinary code in the section `__TEXT,__dragoon_interp` (64 KiB in the test program, no
relocations left). `__TEXT` is mapped read and execute, and signing the app covers the section like the rest of the
code. The library does not use `MAP_JIT`, `pthread_jit_write_protect_np` or `shm_open`. This suggests that no JIT
entitlement is needed; only a signed build on a device proves it. The game's own code is data read from the player's
disc, so it is not signed and never mapped executable.

## To check on a device, in this order

The [test app's steps](../tools/ios/test-app/README.md) cover these.

1. The app starts: static initialisers run before `main`, and some read settings then, before `launch.env` is known.
2. `vm_remap` over the reserved window works in the sandbox, and so do the 1 GiB reservations.
3. The game boots and draws. Aurora's Metal path is the one Emissary's iOS port uses, but not with this runtime.
4. Memory while playing, against the device's Jetsam limit; then the arena's size. The arena, table and window count only
   for the pages touched.
5. Speed. ios.md's x86-64 figures put the interpreter at about three times the JIT's time per frame.
6. Background and return, closing the game, controllers, sound.

## Known gaps

- **A second game in one app run is written but has never run.** The sessions are Emissary's `EmissaryBridge.cpp` now,
  and `DragoonBackend::ResetForNewSession` forgets the last game's code pages and hooks.
- Touch controls need the app's part: `ppo_engine_dragoon_input` (`src/ios/dragoon_input.h`) takes the pad's state and
  SDL events. The launcher's overlay calls only Emissary's functions so far, and the test app has none.
- `set_log` gives the lines of the runtime's `console.log` as level 2, since they have no level of their own. The
  function must not print to stdout or stderr: during a game those are the runtime's pipe, so the line would come back.
- Built without Brawl Online's core (`BRAWL_ONLINE_ROOT`), so there is no online play. Emissary's port needs a patch to
  that core for iOS.
- The crash and signal handlers of `main.cpp` are installed in the app's process, over the app's own.

## Launcher integration

The engine is separate from the launcher: its own library, version and files. The launcher's side is on its branch `dragoon-mobile`
([dragoon-releases.md](dragoon-releases.md) says how it is built and released). **No app with both engines has been linked or run.**

**Entry point.** `const ppo_engine_api *ppo_engine_dragoon(void)`, ABI 1, in `src/ios/dragoon_engine.cpp`.
`src/ios/ppo_engine.h` is a copy of the launcher's header and must follow it.

| Function | Here |
|---|---|
| `info` | id `dragoon`, the version given to the build script, core NULL |
| `start` | on the main thread, with a `UIWindowScene*`; reads `launch.env` and `Config.toml` in `data_dir`; `runtime_dir` is `engine-assets` in the app |
| `stop` | asks the game to close; `on_exit` follows, on the game's thread |
| `running`, `probe_disc` | work as described in the header |
| `set_log` | the lines of `console.log`, see "Known gaps" |
| `set_surface` | NULL |

The main thread must stay free after `start`, since the engine sends its window work there.

**Beside Emissary in one app.** The two share nearly all symbol names, so the build script links this one into a single
object that exports only `ppo_engine_dragoon`. Objective-C classes are known to the system by name whatever a library
exports, and both bring SDL's 22. The build script gives this engine's a `Dragoon_` prefix, and fails if one is left
without. So by name nothing clashes. Whether two SDLs get along in one process (audio session, controllers, the app's
notifications) is untested. Only one plays at a time, but a game that ended leaves its SDL loaded.

**Manifest.** The app writes it itself, as it does Emissary's:

```json
{ "v": 1, "backend": "dragoon", "version": "0.0.1-ios", "core": "<the launcher's version>",
  "host": "linked", "hostAbi": 1, "library": "", "features": { "discImages": true } }
```

`core` is required and must be a version. It is Brawl Online's version, which the launcher compares before online play.
This build has no online core, so the field gets the app's version, as Emissary's does, and `features` leaves out
`core`, `readOnlyCard` and `playback`. Without the first two the launcher uses a client for no online game. Listing them
would be wrong until this engine is built with Brawl Online's core.

**In the launcher.** Dragoon is in the app only with `xcodebuild ... PPO_IOS_DRAGOON=YES` and the build script's `engine` folder copied to
`app/gen/apple/Externals/dragoon`. Its `ios.yml` does both once `ios.lock` names the pinned commit as tested on a device. In an app without
it the settings say why it can't be chosen. A new player starts with Emissary, and a start is refused while either engine plays.

**Still to do there:** the touch controls (see "Known gaps"), and hiding this engine's window after a game as the launcher does Emissary's.

**Checked:** the registry's and the store's tests, the iOS host's Rust against the crates it uses (compiled for macOS, not for iOS), and that
Xcode resolves the linker flags with and without Dragoon. **Not checked:** the app's link, and anything on a device.
