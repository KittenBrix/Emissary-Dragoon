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

The engine is separate from the launcher: its own library, version and files. What follows is a proposal. **Nothing of
it is applied**, and no app with both engines has been linked or run.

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

**What the diff does.**

- `SystemCheck.interprets_on`: the systems where a client that otherwise makes code while it runs doesn't. Dragoon's is
  iOS, and it gets an iOS arm64 build, iOS 15 or newer. Dolphin stays refused there for JIT.
- On other arm64 systems Dragoon is refused for another reason than before, since there now is an arm64 build: JIT where
  that isn't allowed, else "isn't available for Android".
- `EnginesOptions.linked` becomes a list. With one client built in, the settings say so as before. With two, the page
  gets `linked: false` and offers the choice. A new player starts with Emissary, and a choice is kept.
- The iOS host takes the engine from the manifest's `backend`, gives Dragoon its files' folder, and refuses a start while
  either plays.
- Dragoon is in the app only with `xcodebuild ... PPO_IOS_DRAGOON=YES` and the build script's `engine` folder copied to
  `app/gen/apple/Externals/dragoon`. Without that, the app is the one of today.

**Checked** on a copy of the launcher's working tree of 27 December 2026 (branch HEAD 7a93f390a plus uncommitted and
untracked files, which this diff needs): it applies there; the tests of `ppo-engines` and `ppo-engine-seam` pass;
`cargo check` of the app for `aarch64-apple-ios` passes with and without `ios-dragoon`; Xcode resolves the linker flags
as meant. **Not checked:** the Android app, the app's link, and anything on a device. Those files were being edited at
the time, so small conflicts are likely.

After applying it, run `xcodegen generate` in `app/gen/apple`, since the Xcode project is committed. Still to do in the
launcher: a note at the choice that Dragoon needs a controller, plays offline and plays once per start of the app.

To apply it: `sed -n '/^```diff$/,/^```$/p' docs/ios-port-status.md | sed '1d;$d' | git -C <launcher checkout> apply`

```diff
diff --git a/launcher/src-tauri/app/Cargo.toml b/launcher/src-tauri/app/Cargo.toml
index 5b4168e..a11b2e7 100644
--- a/launcher/src-tauri/app/Cargo.toml
+++ b/launcher/src-tauri/app/Cargo.toml
@@ -17,6 +17,10 @@ name = "brawl_online_launcher_lib"
 path = "src/main.rs"
 crate-type = ["staticlib", "rlib"]
 
+[features]
+# iOS: Dragoon built into the app beside Emissary (gen/apple: PPO_IOS_DRAGOON=YES).
+ios-dragoon = []
+
 [build-dependencies]
 tauri-build = { version = "2.5", features = [] }
 
diff --git a/launcher/src-tauri/app/gen/apple/project.yml b/launcher/src-tauri/app/gen/apple/project.yml
index 786e694..e3485f0 100644
--- a/launcher/src-tauri/app/gen/apple/project.yml
+++ b/launcher/src-tauri/app/gen/apple/project.yml
@@ -41,7 +41,7 @@ targets:
       # build-rust.sh and engine-assets copied by "Copy Launcher Page"; as resources, its files
       # landed flat at the bundle's top and collided (two Readme.txt).
       - path: Externals
-        excludes: ["**/*.a", "emissary/**"]
+        excludes: ["**/*.a", "emissary/**", "dragoon/**"]
       - path: brawl-online-launcher_iOS
       - path: assets
         buildPhase: resources
@@ -108,6 +108,10 @@ targets:
         # reached by their static initializers. -U: symbols the recompiled code names but never
         # calls on iOS.
         EMISSARY_LIB: $(SRCROOT)/Externals/emissary/libEmissaryRecomp.a
+        # Dragoon beside it: `xcodebuild ... PPO_IOS_DRAGOON=YES`, with the engine folder that Emissary-Dragoon's
+        # tools/ios/build-dragoon-engine.sh makes copied to Externals/dragoon. (MetalFX is iOS 16's.)
+        PPO_IOS_DRAGOON: ""
+        DRAGOON_LDFLAGS_YES: $(SRCROOT)/Externals/dragoon/libppo_engine_dragoon.a @$(SRCROOT)/Externals/dragoon/link-flags.txt -weak_framework MetalFX -framework OpenGLES -framework CoreAudio -framework IOKit -framework UniformTypeIdentifiers
         OTHER_LDFLAGS[sdk=iphoneos*]:
           - $(inherited)
           - -Wl,-U,___executable_start
@@ -121,6 +125,7 @@ targets:
           - -Wl,-U,_func_80285A6C_eabi
           - -Wl,-U,_func_803F6150_eabi
           - -Wl,-force_load,$(EMISSARY_LIB)
+          - $(DRAGOON_LDFLAGS_$(PPO_IOS_DRAGOON))
       groups: [app]
     dependencies:
       - framework: libapp.a
@@ -183,6 +188,12 @@ targets:
           cp "$ASSETS/dsp_coef.bin" "$OUT/dsp_coef.bin"
           rsync -a --delete "$ASSETS/wii_bootstrap/" "$OUT/wii_bootstrap/"
           rsync -a "$ASSETS/Sys/" "$OUT/bundled/Sys/"
+          # Dragoon's own files, its runtime_dir (app/src/mobile/ios/engine_host.rs).
+          rm -rf "$OUT/bundled/engines"
+          if [ "${PPO_IOS_DRAGOON:-}" = YES ]; then
+            mkdir -p "$OUT/bundled/engines/dragoon"
+            rsync -a "$SRCROOT/Externals/dragoon/engine-assets/" "$OUT/bundled/engines/dragoon/"
+          fi
         name: Copy Launcher Page
         basedOnDependencyAnalysis: false
   # Not product tests: a harness that taps the app on a device and records screenshots
diff --git a/launcher/src-tauri/app/gen/apple/scripts/build-rust.sh b/launcher/src-tauri/app/gen/apple/scripts/build-rust.sh
index 6a2e3b9..9d7fbaa 100755
--- a/launcher/src-tauri/app/gen/apple/scripts/build-rust.sh
+++ b/launcher/src-tauri/app/gen/apple/scripts/build-rust.sh
@@ -25,6 +25,12 @@ ENGINE_JSON="$SRCROOT/Externals/emissary/libEmissaryRecomp.json"
 if [ -f "$ENGINE_JSON" ]; then
   export PPO_IOS_EMISSARY_VERSION=$(/usr/bin/python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$ENGINE_JSON")
 fi
+# Dragoon as well (project.yml's PPO_IOS_DRAGOON): the engine folder has its version. Not in the simulator.
+FEATURES=
+if [ "${PPO_IOS_DRAGOON:-}" = YES ] && [ "$PLATFORM_NAME" = iphoneos ]; then
+  export PPO_IOS_DRAGOON_VERSION=$(cat "$SRCROOT/Externals/dragoon/version")
+  FEATURES="--features ios-dragoon"
+fi
 PROFILE=debug; FLAG=
 if [ "$CONFIGURATION" = release ]; then PROFILE=release; FLAG=--release; fi
 for arch in $ARCHS; do
@@ -36,7 +42,7 @@ for arch in $ARCHS; do
   esac
   # Xcode's environment is for the app, not for build scripts run on this Mac.
   env -u SDKROOT -u IPHONEOS_DEPLOYMENT_TARGET -u MACOSX_DEPLOYMENT_TARGET \
-    cargo build --manifest-path "$WORKSPACE/Cargo.toml" -p brawl-online-launcher --lib --target "$target" $FLAG
+    cargo build --manifest-path "$WORKSPACE/Cargo.toml" -p brawl-online-launcher --lib --target "$target" $FLAG $FEATURES
   mkdir -p "$SRCROOT/Externals/$arch/$CONFIGURATION"
   cp "$WORKSPACE/target/$target/$PROFILE/libbrawl_online_launcher_lib.a" "$SRCROOT/Externals/$arch/$CONFIGURATION/libapp.a"
 done
diff --git a/launcher/src-tauri/app/src/mobile/android/emissary.rs b/launcher/src-tauri/app/src/mobile/android/emissary.rs
index c6557d4..8c8e8ea 100644
--- a/launcher/src-tauri/app/src/mobile/android/emissary.rs
+++ b/launcher/src-tauri/app/src/mobile/android/emissary.rs
@@ -25,7 +25,7 @@ pub fn register(user_data: &str) {
         system: system(),
         hosts: HOSTS.map(|(kind, abi)| (kind.to_owned(), abi)).into(),
         host: Arc::new(ProcessHost),
-        linked: None,
+        linked: Vec::new(),
     };
     #[cfg(debug_assertions)]
     super::fake_engine::add(&mut options);
diff --git a/launcher/src-tauri/app/src/mobile/android/fake_engine.rs b/launcher/src-tauri/app/src/mobile/android/fake_engine.rs
index 44f8b3b..9560462 100644
--- a/launcher/src-tauri/app/src/mobile/android/fake_engine.rs
+++ b/launcher/src-tauri/app/src/mobile/android/fake_engine.rs
@@ -25,7 +25,7 @@ static GAME: Mutex<Option<DolphinInstance>> = Mutex::new(None);
 pub fn add(options: &mut EnginesOptions) {
     const BUILDS: &[Build] =
         &[Build { os: Os::Android, arch: Arch::Arm64, min_os: None }, Build { os: Os::Android, arch: Arch::X86_64, min_os: None }];
-    let check = SystemCheck { builds: BUILDS, x86_64_v3: false, jit: false };
+    let check = SystemCheck { builds: BUILDS, x86_64_v3: false, jit: false, interprets_on: &[] };
     let fake = DataBackend { id: ID, name: "Fake engine", min_version: Version::new(0, 0, 0), check };
     options.registry.register(Arc::new(fake)).expect("no other client has its id");
 }
diff --git a/launcher/src-tauri/app/src/mobile/ios/emissary.rs b/launcher/src-tauri/app/src/mobile/ios/emissary.rs
index 32a0cf5..0ca1659 100644
--- a/launcher/src-tauri/app/src/mobile/ios/emissary.rs
+++ b/launcher/src-tauri/app/src/mobile/ios/emissary.rs
@@ -5,7 +5,7 @@
 //! There is no Dolphin either: PPO_DOLPHIN_PATH names a marker, so Play gets past the netplay Dolphin's
 //! checks and on to EmissaryRecomp.
 
-use super::engine_host::{engine, LinkedHost, HOST};
+use super::engine_host::{engine, LinkedHost, EMISSARY, HOST};
 use crate::mobile::engines;
 use ppo_core::Scope;
 use ppo_emissary::emissary::{EmissaryRecomp, Probed};
@@ -33,14 +33,23 @@ pub fn set_up_process() {
 /// The game clients, for the Dolphin manager's starts: here the one built into the app. Its record is
 /// kept in `user_data`.
 pub fn register(user_data: &str) {
-    let linked = linked_manifest().inspect_err(|err| LOG.error(format!("EmissaryRecomp: the built-in engine's version: {err}")));
+    let mut linked = Vec::new();
+    match linked_manifest() {
+        Ok(manifest) => linked.push(manifest),
+        Err(err) => LOG.error(format!("EmissaryRecomp: the built-in engine's version: {err}")),
+    }
+    #[cfg(feature = "ios-dragoon")]
+    match dragoon_manifest() {
+        Ok(manifest) => linked.push(manifest),
+        Err(err) => LOG.error(format!("Dragoon: the built-in engine's version: {err}")),
+    }
     engines::register(EnginesOptions {
         engines: Path::new(user_data).join("engines"),
         registry: default_registry(),
         system: system(),
         hosts: vec![(HOST.0.into(), HOST.1)],
         host: Arc::new(LinkedHost),
-        linked: linked.ok(),
+        linked,
     });
 }
 
@@ -80,6 +89,24 @@ fn linked_manifest() -> Result<EngineManifest, VersionError> {
     })
 }
 
+/// Dragoon, when the app is built with it. It has no online core ("core") and none of what the launcher
+/// asks of a client for a match or a replay, so it plays alone. Its `core` is what the launcher
+/// compares with the others' for online play, which it never gets to: the app's version.
+#[cfg(feature = "ios-dragoon")]
+fn dragoon_manifest() -> Result<EngineManifest, VersionError> {
+    let release = option_env!("PPO_IOS_DRAGOON_VERSION").unwrap_or("0.0.0-ios");
+    Ok(EngineManifest {
+        backend: "dragoon".into(),
+        version: parse_tag(release)?.0,
+        core: parse_version(ppo_common::constants::app_version())?,
+        host: HOST.0.into(),
+        host_abi: HOST.1,
+        library: String::new(),
+        features: [("discImages".to_owned(), true)].into(),
+        sha256: Default::default(),
+    })
+}
+
 /// `em`'s install of the built-in engine, made once per folder (the netplay folder can move), and its
 /// disc probe, which every EmissaryRecomp needs: the set-up makes a new one when the folder changes,
 /// also for a folder it had before.
@@ -89,7 +116,7 @@ pub fn prepare(em: &EmissaryRecomp) {
     }
     em.set_probe(Arc::new(|_program: String, image: String, _signal| {
         Box::pin(async move {
-            let probe = move || engine().ok()?.probe_disc(Path::new(&image));
+            let probe = move || engine(EMISSARY).ok()?.probe_disc(Path::new(&image));
             let code = tokio::task::spawn_blocking(probe).await.ok().flatten().unwrap_or(-1);
             Probed { code: Some(code), line: format!("disc-probe: {}", if code == 0 { "reads it" } else { "can't read it" }) }
         })
diff --git a/launcher/src-tauri/app/src/mobile/ios/engine_host.rs b/launcher/src-tauri/app/src/mobile/ios/engine_host.rs
index 03a7101..f626224 100644
--- a/launcher/src-tauri/app/src/mobile/ios/engine_host.rs
+++ b/launcher/src-tauri/app/src/mobile/ios/engine_host.rs
@@ -19,19 +19,53 @@ const ENGINE_DATA: &str = "Library/Application Support/WiiCompiled";
 extern "C" {
     /// EmissaryEngineAbi.c: the linked engine's table.
     fn ppo_engine_emissary() -> *const raw::Api;
+    /// libppo_engine_dragoon.a (Emissary-Dragoon's tools/ios/build-dragoon-engine.sh).
+    #[cfg(feature = "ios-dragoon")]
+    fn ppo_engine_dragoon() -> *const raw::Api;
 }
 
-/// The linked engine. (An Err: the app was put together from parts that don't match.)
-pub fn engine() -> Result<Engine, String> {
-    // SAFETY: a static table of the app's own, which follows the header.
-    unsafe { Engine::from_table(ppo_engine_emissary()) }.map_err(|err| err.to_string())
+pub const EMISSARY: &str = "emissary";
+
+/// The clients linked into this app.
+const LINKED: &[&str] = &[
+    EMISSARY,
+    #[cfg(feature = "ios-dragoon")]
+    "dragoon",
+];
+
+/// The linked engine of `backend`. (An Err: the app was put together from parts that don't match.)
+pub fn engine(backend: &str) -> Result<Engine, String> {
+    // SAFETY: the app's own functions, each of which returns a static table.
+    let table = match backend {
+        EMISSARY => unsafe { ppo_engine_emissary() },
+        #[cfg(feature = "ios-dragoon")]
+        "dragoon" => unsafe { ppo_engine_dragoon() },
+        _ => return Err(format!("{backend} isn't built into this app.")),
+    };
+    // SAFETY: it follows the header.
+    unsafe { Engine::from_table(table) }.map_err(|err| err.to_string())
+}
+
+fn linked() -> impl Iterator<Item = Engine> {
+    LINKED.iter().filter_map(|backend| engine(backend).ok())
+}
+
+/// The folder in the app with an engine's own files. None: they lie beside the program (Emissary's).
+fn runtime_dir(backend: &str) -> Option<PathBuf> {
+    (backend != EMISSARY).then(|| Some(std::env::current_exe().ok()?.parent()?.join("bundled/engines").join(backend))).flatten()
 }
 
 pub struct LinkedHost;
 
 impl EngineHost for LinkedHost {
     fn start(&self, launch: Launch, on_exit: OnExit) -> Result<(), String> {
-        let engine = engine()?;
+        let backend = launch.manifest.backend.clone();
+        let name = if backend == EMISSARY { "EmissaryRecomp" } else { "Dragoon" };
+        let engine = engine(&backend)?;
+        // One's game may still be closing when the other is asked: they share the screen and the sound.
+        if linked().any(|other| other.running()) {
+            return Err(format!("{name} could not start: a game is already running."));
+        }
         point_engine_data(&launch.data_dir).map_err(|e| format!("the engine's data folder: {e}"))?;
         // The engine reports on the main thread, which is no thread of the async runtime's, and what the
         // launcher does then starts async work (Emissary's set_running spawns): a call from there panicked
@@ -42,18 +76,22 @@ impl EngineHost for LinkedHost {
         });
         match start_on_main_thread(engine, launch, report)? {
             Ok(()) => Ok(()),
-            Err(StartError::Unavailable) => Err("EmissaryRecomp runs on an iPhone or iPad, not in the simulator.".into()),
-            Err(StartError::Busy) => Err("EmissaryRecomp could not start: a game is already running.".into()),
-            Err(StartError::Failed(_)) => Err("EmissaryRecomp could not start in this window.".into()),
+            Err(StartError::Unavailable) => Err(if backend == EMISSARY {
+                "EmissaryRecomp runs on an iPhone or iPad, not in the simulator.".into()
+            } else {
+                format!("{name} plays one game each time the app is opened. Close the app and open it again.")
+            }),
+            Err(StartError::Busy) => Err(format!("{name} could not start: a game is already running.")),
+            Err(StartError::Failed(_)) => Err(format!("{name} could not start in this window.")),
         }
     }
 
     fn stop(&self) -> bool {
-        engine().is_ok_and(|engine| engine.stop())
+        linked().fold(false, |stopped, engine| engine.stop() || stopped)
     }
 
     fn running(&self) -> bool {
-        engine().is_ok_and(|engine| engine.running())
+        linked().any(|engine| engine.running())
     }
 
     /// Dolphin's Sys folder (the rollback data, the online menus' fonts and art), which the core finds
@@ -94,7 +132,8 @@ fn start_on_main_thread(engine: Engine, launch: Launch, on_exit: OnExit) -> Resu
                 let window: *mut AnyObject = if view.is_null() { std::ptr::null_mut() } else { msg_send![view, window] };
                 if window.is_null() { std::ptr::null_mut() } else { msg_send![window, windowScene] }
             };
-            let start = Start { surface: scene.cast(), data_dir: &launch.data_dir, runtime_dir: None, touch: launch.touch };
+            let runtime_dir = runtime_dir(&launch.manifest.backend);
+            let start = Start { surface: scene.cast(), data_dir: &launch.data_dir, runtime_dir: runtime_dir.as_deref(), touch: launch.touch };
             // SAFETY: a UIWindowScene (or null, which the engine refuses), on the main thread.
             *state = Attempt::Done(unsafe { engine.start(start, on_exit) });
             done.notify_all();
@@ -112,7 +151,7 @@ fn start_on_main_thread(engine: Engine, launch: Launch, on_exit: OnExit) -> Resu
     };
     match std::mem::replace(&mut *state, Attempt::Abandoned) {
         Attempt::Done(answer) => Ok(answer),
-        _ => Err("EmissaryRecomp could not start: the app was busy. Try again.".into()),
+        _ => Err("The game could not start: the app was busy. Try again.".into()),
     }
 }
 
diff --git a/launcher/src-tauri/crates/engine_seam/src/engines.rs b/launcher/src-tauri/crates/engine_seam/src/engines.rs
index c012cc5..8dd2c1e 100644
--- a/launcher/src-tauri/crates/engine_seam/src/engines.rs
+++ b/launcher/src-tauri/crates/engine_seam/src/engines.rs
@@ -23,9 +23,9 @@ pub struct EnginesOptions {
     /// The kinds of host `host` is (a manifest's `host` and `hostAbi`).
     pub hosts: Vec<(String, u32)>,
     pub host: Arc<dyn EngineHost>,
-    /// The version built into the app (iOS). It is then the only one of its client: another one's
-    /// manifest, an earlier build's, would start this one under a wrong name.
-    pub linked: Option<EngineManifest>,
+    /// The versions built into the app (iOS), one of a client. Each is then the only one of its client:
+    /// another one's manifest, an earlier build's, would start this one under a wrong name.
+    pub linked: Vec<EngineManifest>,
 }
 
 pub struct Engines {
@@ -33,7 +33,7 @@ pub struct Engines {
     registry: Registry,
     system: SystemInfo,
     hosts: Vec<(String, u32)>,
-    linked: Option<EngineManifest>,
+    linked: Vec<EngineManifest>,
     dispatcher: Arc<Dispatcher>,
     /// The folder made ready last, and its store.
     current: Mutex<Option<(PathBuf, Arc<Store>)>>,
@@ -73,7 +73,7 @@ impl Engines {
 
     /// One version is built into the app (iOS): there is nothing to choose between.
     pub fn is_linked(&self) -> bool {
-        self.linked.is_some()
+        self.linked.len() == 1
     }
 
     /// The versions, once a folder was made ready.
@@ -105,7 +105,7 @@ impl Engines {
 
     fn make_ready(&self, root: &Path, store: &Store) -> Result<StartUp, StoreError> {
         portable_root(root).map_err(|e| StoreError::Io(format!("{}: {e}", root.display())))?;
-        if let Some(linked) = &self.linked {
+        for linked in &self.linked {
             self.install_linked(store, linked)?;
         }
         store.start_up()
diff --git a/launcher/src-tauri/crates/engine_seam/tests/contract.rs b/launcher/src-tauri/crates/engine_seam/tests/contract.rs
index 56b5ef3..09a99b8 100644
--- a/launcher/src-tauri/crates/engine_seam/tests/contract.rs
+++ b/launcher/src-tauri/crates/engine_seam/tests/contract.rs
@@ -104,7 +104,7 @@ impl Bench {
             system: SystemInfo { os: Os::Ios, os_version: Version::new(18, 1, 0), arch: Arch::Arm64, cpu_missing: Vec::new(), jit: false },
             hosts: vec![("linked".into(), 1)],
             host: self.host.clone(),
-            linked,
+            linked: linked.into_iter().collect(),
         })
     }
 
diff --git a/launcher/src-tauri/crates/engine_seam/tests/packs.rs b/launcher/src-tauri/crates/engine_seam/tests/packs.rs
index 64f8c04..aafa842 100644
--- a/launcher/src-tauri/crates/engine_seam/tests/packs.rs
+++ b/launcher/src-tauri/crates/engine_seam/tests/packs.rs
@@ -43,7 +43,7 @@ impl EngineHost for Host {
 fn engines(dir: &Path) -> Engines {
     const BUILDS: &[Build] = &[Build { os: Os::Android, arch: Arch::Arm64, min_os: None }];
     let mut registry = default_registry();
-    let check = SystemCheck { builds: BUILDS, x86_64_v3: false, jit: false };
+    let check = SystemCheck { builds: BUILDS, x86_64_v3: false, jit: false, interprets_on: &[] };
     registry.register(Arc::new(DataBackend { id: "extra", name: "Extra", min_version: Version::new(1, 0, 0), check })).unwrap();
     let engines = Engines::new(EnginesOptions {
         engines: dir.join("engines"),
@@ -51,7 +51,7 @@ fn engines(dir: &Path) -> Engines {
         system: SystemInfo { os: Os::Android, os_version: Version::new(16, 0, 0), arch: Arch::Arm64, cpu_missing: Vec::new(), jit: true },
         hosts: vec![("android-sdl".into(), 1), ("abi".into(), 1)],
         host: Arc::new(Host),
-        linked: None,
+        linked: Vec::new(),
     });
     engines.prepare(&dir.join("emissary-recomp")).unwrap().unwrap();
     engines
@@ -458,7 +458,7 @@ fn what_is_no_client_for_this_launcher_or_device_is_refused_with_the_reason() {
     };
     let hash = |of: &'static str| move |m: &mut EngineManifest| drop(m.sha256.insert(of.into(), "00".repeat(32)));
     tried(&own_pack("future", "1.0.0", |_| {}), "This version of the launcher doesn't know the game client \"future\".");
-    tried(&own_pack("dragoon", "1.0.0", |_| {}), "Dragoon doesn't run on this device's processor (arm64).");
+    tried(&own_pack("dragoon", "1.0.0", |_| {}), "Dragoon isn't available for Android.");
     tried(&own_pack("extra", "0.9.0", |_| {}), "Extra 0.9.0 is too old: this launcher needs 1.0.0 or newer.");
     tried(&own_pack("extra", "1.0.0", |m| m.host = "spawn".into()), "(host spawn 1)");
     tried(&own_pack("extra", "1.0.0", |m| m.host_abi = 9), "(host abi 9)");
diff --git a/launcher/src-tauri/crates/engine_seam/tests/seam.rs b/launcher/src-tauri/crates/engine_seam/tests/seam.rs
index 0e8b723..65d4228 100644
--- a/launcher/src-tauri/crates/engine_seam/tests/seam.rs
+++ b/launcher/src-tauri/crates/engine_seam/tests/seam.rs
@@ -84,9 +84,9 @@ async fn an_instance_starts_and_stops_the_dispatchers_game() {
     assert_eq!(*closes.lock().unwrap(), [(None, Some("SIGTERM".to_owned()))]);
 
     // Why a client can't be used is the start's error.
-    std::fs::write(folder.join(MANIFEST_FILE), manifest("dragoon")).unwrap();
+    std::fs::write(folder.join(MANIFEST_FILE), manifest("dolphin")).unwrap();
     let (game, closes) = instance(&program);
     let error = game.start(None).await.unwrap_err();
-    assert!(format!("{error:?}").contains("Dragoon doesn't run on this device's processor (arm64)."), "{error:?}");
+    assert!(format!("{error:?}").contains("Dolphin needs JIT, which iOS doesn't allow."), "{error:?}");
     assert!(closes.lock().unwrap().is_empty());
 }
diff --git a/launcher/src-tauri/crates/engine_seam/tests/settings.rs b/launcher/src-tauri/crates/engine_seam/tests/settings.rs
index ecf65b8..5687851 100644
--- a/launcher/src-tauri/crates/engine_seam/tests/settings.rs
+++ b/launcher/src-tauri/crates/engine_seam/tests/settings.rs
@@ -79,7 +79,7 @@ fn pick(version: &str) -> Pick {
     Pick { backend: "emissary".into(), version: Some(version.into()), replace: false }
 }
 
-fn engines(dir: &Path, os: Os, arch: Arch, linked: Option<EngineManifest>) -> Engines {
+fn engines(dir: &Path, os: Os, arch: Arch, linked: Vec<EngineManifest>) -> Engines {
     let hosts = vec![("android-sdl".to_owned(), 1), ("linked".to_owned(), 1)];
     let system = SystemInfo { os, os_version: Version::new(if os == Os::Ios { 18 } else { 14 }, 0, 0), arch, cpu_missing: Vec::new(), jit: false };
     let engines = Engines::new(EnginesOptions {
@@ -96,7 +96,7 @@ fn engines(dir: &Path, os: Os, arch: Arch, linked: Option<EngineManifest>) -> En
 
 fn android() -> (tempfile::TempDir, Engines, Fake) {
     let dir = tempfile::tempdir().unwrap();
-    let engines = engines(dir.path(), Os::Android, Arch::Arm64, None);
+    let engines = engines(dir.path(), Os::Android, Arch::Arm64, Vec::new());
     let fake = Fake {
         dir: dir.path().join("packs"),
         offers: vec![
@@ -133,10 +133,10 @@ fn lists_clients_with_their_reasons_and_the_installed_versions() {
     assert_eq!(ids, ["emissary", "dragoon", "dolphin"]);
     let emissary = &state.clients[0];
     assert!(emissary.usable && emissary.selected && emissary.installed == 1 && emissary.reason.is_none());
-    // Dragoon doesn't run on an arm64 phone, and says so.
+    // Dragoon has no build for Android, and says so.
     let dragoon = &state.clients[1];
     assert!(!dragoon.usable && !dragoon.selected);
-    assert_eq!(dragoon.reason.as_deref(), Some("Dragoon doesn't run on this device's processor (arm64)."));
+    assert_eq!(dragoon.reason.as_deref(), Some("Dragoon needs JIT, which Android doesn't allow."));
     assert_eq!(state.versions.len(), 1);
     assert!(state.versions[0].selected && !state.versions[0].offline_only && !state.versions[0].preview);
     // Not installed, so offered: the older one is offline only, the beta is a preview.
@@ -185,7 +185,7 @@ fn select_a_client_or_a_version_and_a_refused_choice() {
     with_release(&engines, &fake);
     // Greyed client: its reason, nothing changed.
     let dragoon = settings::select(&engines, &fake, &Pick { backend: "dragoon".into(), version: None, replace: false });
-    assert_eq!(refused(&dragoon), "Dragoon doesn't run on this device's processor (arm64).");
+    assert_eq!(refused(&dragoon), "Dragoon needs JIT, which Android doesn't allow.");
     assert!(dragoon.state.versions.iter().find(|v| v.selected).unwrap().backend == "emissary");
     // A usable client with nothing installed.
     let dolphin = settings::select(&engines, &fake, &Pick { backend: "dolphin".into(), version: None, replace: false });
@@ -204,7 +204,7 @@ fn select_a_client_or_a_version_and_a_refused_choice() {
 #[test]
 fn a_download_that_fails_says_why() {
     let dir = tempfile::tempdir().unwrap();
-    let engines = engines(dir.path(), Os::Android, Arch::Arm64, None);
+    let engines = engines(dir.path(), Os::Android, Arch::Arm64, Vec::new());
     let outcome = settings::revert(&engines, &NoPacks, &pick("1.0.0"));
     assert_eq!(refused(&outcome), "Game clients can't be downloaded in this version of the app.");
     assert!(outcome.state.versions.is_empty() && outcome.state.offers.is_empty());
@@ -214,13 +214,29 @@ fn a_download_that_fails_says_why() {
 fn the_ios_app_has_one_version() {
     let dir = tempfile::tempdir().unwrap();
     let linked = manifest("emissary", "1.1.0", "0.2.77", "linked");
-    let engines = engines(dir.path(), Os::Ios, Arch::Arm64, Some(linked));
+    let engines = engines(dir.path(), Os::Ios, Arch::Arm64, vec![linked]);
     let state = settings::list(&engines, &NoPacks);
     assert!(state.linked && state.ready);
     assert_eq!(state.versions.len(), 1);
     assert!(state.versions[0].selected && state.versions[0].usable);
     assert!(state.offers.is_empty());
-    assert!(state.clients.iter().filter(|c| c.usable).map(|c| c.id.as_str()).eq(["emissary"]));
+    assert!(state.clients.iter().filter(|c| c.installed > 0).map(|c| c.id.as_str()).eq(["emissary"]));
+}
+
+#[test]
+fn an_ios_app_with_two_clients_starts_with_emissary_and_can_change() {
+    let dir = tempfile::tempdir().unwrap();
+    let both = vec![manifest("dragoon", "0.1.0", "0.2.77", "linked"), manifest("emissary", "1.1.0", "0.2.77", "linked")];
+    let app = || engines(dir.path(), Os::Ios, Arch::Arm64, both.clone());
+    let chosen = |state: &settings::State| state.versions.iter().find(|v| v.selected).unwrap().backend.clone();
+    let first = app();
+    let state = settings::list(&first, &NoPacks);
+    assert!(!state.linked && state.versions.len() == 2);
+    assert_eq!(chosen(&state), "emissary");
+    let outcome = settings::select(&first, &NoPacks, &Pick { backend: "dragoon".into(), version: None, replace: false });
+    assert!(outcome.ok, "{outcome:?}");
+    // The next run of the app keeps the choice.
+    assert_eq!(chosen(&settings::list(&app(), &NoPacks)), "dragoon");
 }
 
 #[test]
@@ -232,7 +248,7 @@ fn before_the_app_is_ready() {
         system: SystemInfo { os: Os::Android, os_version: Version::new(14, 0, 0), arch: Arch::Arm64, cpu_missing: Vec::new(), jit: false },
         hosts: Vec::new(),
         host: Arc::new(Host),
-        linked: None,
+        linked: Vec::new(),
     });
     let state = settings::list(&engines, &NoPacks);
     assert!(!state.ready && state.versions.is_empty() && state.clients.len() == 3);
@@ -257,7 +273,7 @@ fn install_puts_an_update_in_use_and_only_that() {
     let offered: Vec<_> = first.state.offers.iter().map(|o| format!("{} {}", o.backend, o.version)).collect();
     assert_eq!(offered, ["emissary 1.1.0", "emissary 1.2.0-beta.1"]);
     let before = fake.fetched.lock().unwrap().len();
-    assert_eq!(refused(&install(&fake, "dragoon", "1.0.0")), "Dragoon doesn't run on this device's processor (arm64).");
+    assert_eq!(refused(&install(&fake, "dragoon", "1.0.0")), "Dragoon needs JIT, which Android doesn't allow.");
     assert!(refused(&install(&fake, "dolphin", "5.0.0")).contains("JIT"));
     assert!(refused(&install(&fake, "future", "1.0.0")).contains("doesn't know the game client \"future\""));
     assert_eq!(fake.fetched.lock().unwrap().len(), before);
diff --git a/launcher/src-tauri/crates/engines/src/backend.rs b/launcher/src-tauri/crates/engines/src/backend.rs
index 6c8c9a3..9df290c 100644
--- a/launcher/src-tauri/crates/engines/src/backend.rs
+++ b/launcher/src-tauri/crates/engines/src/backend.rs
@@ -64,6 +64,8 @@ pub struct SystemCheck {
     pub x86_64_v3: bool,
     /// It makes code while it runs.
     pub jit: bool,
+    /// Where it doesn't, for all that: its build there interprets the game's code.
+    pub interprets_on: &'static [Os],
 }
 
 impl SystemCheck {
@@ -74,7 +76,7 @@ impl SystemCheck {
         if !self.builds.iter().any(|b| b.arch == *arch) {
             return Usable::No(format!("{name} doesn't run on this device's processor ({arch})."));
         }
-        if self.jit && !system.jit {
+        if self.jit && !system.jit && !self.interprets_on.contains(os) {
             return Usable::No(format!("{name} needs JIT, which {os} doesn't allow."));
         }
         if !self.builds.iter().any(|b| b.os == *os) {
diff --git a/launcher/src-tauri/crates/engines/src/backends/dolphin.rs b/launcher/src-tauri/crates/engines/src/backends/dolphin.rs
index cc72ee9..b91a209 100644
--- a/launcher/src-tauri/crates/engines/src/backends/dolphin.rs
+++ b/launcher/src-tauri/crates/engines/src/backends/dolphin.rs
@@ -20,5 +20,5 @@ pub fn dolphin() -> DataBackend {
 /// Another Dolphin build (a variant with its own id and the systems it was built for), checked the
 /// same way: JIT is needed, x86-64-v3 is not.
 pub fn dolphin_variant(id: &'static str, name: &'static str, builds: &'static [Build]) -> DataBackend {
-    DataBackend { id, name, min_version: Version::new(0, 0, 0), check: SystemCheck { builds, x86_64_v3: false, jit: true } }
+    DataBackend { id, name, min_version: Version::new(0, 0, 0), check: SystemCheck { builds, x86_64_v3: false, jit: true, interprets_on: &[] } }
 }
diff --git a/launcher/src-tauri/crates/engines/src/backends/dragoon.rs b/launcher/src-tauri/crates/engines/src/backends/dragoon.rs
index 47ba941..36aef20 100644
--- a/launcher/src-tauri/crates/engines/src/backends/dragoon.rs
+++ b/launcher/src-tauri/crates/engines/src/backends/dragoon.rs
@@ -1,17 +1,18 @@
 use super::DataBackend;
 use crate::{Arch, Build, Os, SystemCheck, Version};
 
-/// Emissary-Dragoon: a JIT for x86-64 Linux and Windows only. Its AArch64 backend isn't started, so
-/// it is unusable on every arm64 device, which is what every device the fork ships for is.
+/// Emissary-Dragoon: a JIT for x86-64 Linux and Windows. Its AArch64 backend isn't started; the build for
+/// iOS interprets instead, in signed code of its own, and needs no JIT. It has no arm64 build for others.
 pub fn dragoon() -> DataBackend {
     const BUILDS: &[Build] = &[
         Build { os: Os::Linux, arch: Arch::X86_64, min_os: None },
         Build { os: Os::Windows, arch: Arch::X86_64, min_os: None },
+        Build { os: Os::Ios, arch: Arch::Arm64, min_os: Some((15, 0)) },
     ];
     DataBackend {
         id: "dragoon",
         name: "Dragoon",
         min_version: Version::new(0, 0, 0),
-        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: true },
+        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: true, interprets_on: &[Os::Ios] },
     }
 }
diff --git a/launcher/src-tauri/crates/engines/src/backends/emissary.rs b/launcher/src-tauri/crates/engines/src/backends/emissary.rs
index 718dd6c..cd26b89 100644
--- a/launcher/src-tauri/crates/engines/src/backends/emissary.rs
+++ b/launcher/src-tauri/crates/engines/src/backends/emissary.rs
@@ -18,6 +18,6 @@ pub fn emissary() -> DataBackend {
         id: "emissary",
         name: "Emissary",
         min_version: Version::new(0, 0, 0),
-        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: false },
+        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: false, interprets_on: &[] },
     }
 }
diff --git a/launcher/src-tauri/crates/engines/tests/backends.rs b/launcher/src-tauri/crates/engines/tests/backends.rs
index a0b44c8..e7111ce 100644
--- a/launcher/src-tauri/crates/engines/tests/backends.rs
+++ b/launcher/src-tauri/crates/engines/tests/backends.rs
@@ -15,20 +15,28 @@ fn answers(system: &SystemInfo) -> Vec<String> {
 
 #[test]
 fn the_whole_table() {
-    let arch = |name: &str| format!("{name} doesn't run on this device's processor (arm64).");
-    assert_eq!(answers(&ios()), ["yes".to_owned(), arch("Dragoon"), "Dolphin needs JIT, which iOS doesn't allow.".to_owned()]);
-    assert_eq!(answers(&android()), ["yes".to_owned(), arch("Dragoon"), "yes".to_owned()]);
+    assert_eq!(answers(&ios()), ["yes", "yes", "Dolphin needs JIT, which iOS doesn't allow."]);
+    assert_eq!(answers(&android()), ["yes", "Dragoon isn't available for Android.", "yes"]);
     assert_eq!(answers(&linux()), ["yes", "yes", "yes"]);
     assert_eq!(answers(&windows()), ["yes", "yes", "yes"]);
-    assert_eq!(answers(&macos()), ["yes".to_owned(), arch("Dragoon"), "yes".to_owned()]);
+    assert_eq!(answers(&macos()), ["yes", "Dragoon isn't available for macOS.", "yes"]);
 }
 
 #[test]
-fn dragoon_is_unusable_on_every_arm64_system_and_names_the_processor() {
-    for os in [Os::Ios, Os::Android, Os::Linux, Os::Windows, Os::MacOs] {
-        let usable = default_registry().get("dragoon").unwrap().check(&system(os, "14", Arch::Arm64));
-        assert_eq!(usable.reason(), Some("Dragoon doesn't run on this device's processor (arm64)."), "{os}");
+fn dragoon_runs_on_no_arm64_system_but_ios_where_it_needs_no_jit() {
+    let dragoon = default_registry().get("dragoon").unwrap().clone();
+    for (os, why) in [
+        (Os::Android, "Dragoon isn't available for Android."),
+        (Os::MacOs, "Dragoon isn't available for macOS."),
+        (Os::Linux, "Dragoon isn't available for Linux on arm64 processors."),
+        (Os::Windows, "Dragoon isn't available for Windows on arm64 processors."),
+    ] {
+        let system = SystemInfo { jit: true, ..system(os, "14", Arch::Arm64) };
+        assert_eq!(dragoon.check(&system).reason(), Some(why), "{os}");
     }
+    let ios = |version| SystemInfo { jit: false, ..system(Os::Ios, version, Arch::Arm64) };
+    assert!(dragoon.check(&ios("15.0")).is_yes());
+    assert_eq!(dragoon.check(&ios("14.8")).reason(), Some("Dragoon needs iOS 15 or newer."));
 }
 
 #[test]
@@ -82,6 +90,6 @@ fn versions_are_checked_against_the_registry() {
     assert!(registry.check_version(&installed("emissary", "0.2.77"), &android()).is_yes());
     assert_eq!(
         registry.check_version(&installed("dragoon", "0.1.0"), &android()).reason(),
-        Some("Dragoon doesn't run on this device's processor (arm64).")
+        Some("Dragoon isn't available for Android.")
     );
 }
diff --git a/launcher/src-tauri/crates/engines/tests/support/mod.rs b/launcher/src-tauri/crates/engines/tests/support/mod.rs
index b5c754b..ebc26f5 100644
--- a/launcher/src-tauri/crates/engines/tests/support/mod.rs
+++ b/launcher/src-tauri/crates/engines/tests/support/mod.rs
@@ -101,7 +101,7 @@ pub fn native() -> FakeBackend {
         id: "native",
         name: "Native",
         min_version: Version::new(1, 2, 0),
-        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: false },
+        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: false, interprets_on: &[] },
         android_14_since: Some(Version::new(2, 0, 0)),
     }
 }
@@ -113,7 +113,7 @@ pub fn desktop() -> FakeBackend {
         id: "desktop",
         name: "Desktop",
         min_version: Version::new(0, 1, 0),
-        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: true },
+        check: SystemCheck { builds: BUILDS, x86_64_v3: true, jit: true, interprets_on: &[] },
         android_14_since: None,
     }
 }
@@ -126,7 +126,7 @@ pub fn emulator() -> FakeBackend {
         id: "emulator",
         name: "Emulator",
         min_version: Version::new(5, 0, 0),
-        check: SystemCheck { builds: BUILDS, x86_64_v3: false, jit: true },
+        check: SystemCheck { builds: BUILDS, x86_64_v3: false, jit: true, interprets_on: &[] },
         android_14_since: None,
     }
 }
```
