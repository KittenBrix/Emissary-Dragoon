# For Emissary-Dragoon and Dragoon: building for iOS

A summary of a local branch that follows `docs/ios.md` (Emissary-Dragoon 8a470a9, Dragoon 3004f02), written to be
offered upstream. Nothing was pushed. Everything below was cross-compiled on an Intel Mac with Xcode 26.4. **Nothing has
run on an iPhone or iPad yet**, so there is nothing to say about speed or compatibility there.

## The documented cargo command fails

At Dragoon 3004f02, the command in `docs/ios.md`

```sh
cargo build --release --package dragoon-capi --target aarch64-apple-ios
```

stops with 9 errors in `dragoon-x64`. `dragoon-capi` always depends on that crate, and it uses
`is_x86_feature_detected!` and `extern "sysv64"`, which an arm64 target does not have.

`cargo test -p dragoon-capi` on x86-64 macOS does not compile either, for another reason: `faults::catch` has no version for it.

## The Dragoon patch

`tools/ios/dragoon-ios.patch`, one commit on 3004f02:

1. `dragoon-x64` is a dependency on x86-64 only. On other processors the JIT's constructors return NULL; the
   interpreter's work.
2. `faults::catch` has a fallback for systems without one.
3. `dragoon_interp_options` has two new fields at its end, `link_start` and `link_count`: the part of the code
   `dragoon_table` covers. All zero is all 4 GiB, as before. The whole table reserves 8 GiB in one piece, more than an
   iOS app without `com.apple.developer.kernel.extended-virtual-addressing` is believed to get. At a pc outside the
   range `dragoon_run` returns `DRAGOON_INTERPRET`, also where there is a hook. **Callers must be compiled again**, and
   one that does not zero the struct must set the fields.
4. The interpreter's constructors return NULL when the table or the code's memory can't be reserved. Before, that was a
   panic, which ends the process at the C boundary.

Tests: `dragoon-capi`'s interpreter against JIT test also runs with a small range, and `tests/address_space.rs` takes
nearly all address space and checks for NULL. On x86-64 macOS all but two of the crate's tests pass. `an_arm_program_runs`
fails, apparently because it wants a low address that macOS has in use, and the `guarded` one was skipped: it aborts
there. Neither can be compared with 3004f02, whose tests do not compile there. Linux and Windows were not tried.

## The Emissary-Dragoon branch

- CMake builds the runtime, Aurora and SDL3 for iOS arm64, with Dragoon built by cargo for the same target.
- iOS always uses the interpreter. The table covers 0x80000000-0x9FFFFFFF (1 GiB of address space), with smaller ones
  tried if that is refused.
- The lean window's views are made with `vm_remap`, as iOS apps have no `memfd` or usable `shm_open`. The window's tests
  pass with this code on macOS.
- `tools/ios/build-dragoon-engine.sh` makes one static library with two exported functions, and
  `tools/ios/test-app` is a small app around it.

`docs/ios-port-status.md` has the details and the gaps: a second game in one run is untried, no touch controls in the test app, no online
play, an untuned size for the code's memory.

## Questions

- Are the two fields in `dragoon_interp_options` acceptable, or should the range go elsewhere?
- Does the interpreter on other systems need all 4 GiB, or could the smaller range be the default there too?
- Is anything needed at 0xC0000000 and up fast enough to matter? It is interpreted one instruction at a time now.
