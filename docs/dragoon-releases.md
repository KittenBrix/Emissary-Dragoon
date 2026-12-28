# Dragoon in Brawl Online's mobile apps: how it is released

Fork-only. **No release has been made yet, the workflows below have never run, and Dragoon has not been played on a phone, iPhone or iPad.**

`dragoon.lock` pins the Dragoon repository's commit that both systems build. It has to be on GitHub under that name (branch
`mobile-interp`). A checkout of it is the build scripts' `DRAGOON_DIR`.

## Android

The launcher installs Dragoon as a pack. It reads this repository's releases:

| | |
|---|---|
| Tag | `dragoon-android-v<version>`, or `dragoon-android-v<version>-<n>` (1 to 99) for the same version built again, such as for a newer core |
| Files | exactly `ppo-engine-dragoon-v<version>-android-arm64.zip` and `SHA256SUMS` |
| Notes | a line `Core: 0.2.77`: the launcher version whose online core is in it. Without the line the release is not offered |
| Prerelease | is not offered |

Never name a file `...-Android-arm64.zip`: the older Android app takes that for EmissaryRecomp's pack. A version with a prerelease part
(`0.7.41-dev.1`) is offered as a preview, which nobody gets unasked.

**Dragoon Android** (`dragoon-android.yml`) builds the pack, checks it (`tools/ci/check_pack.py`) and, only with **Publish** on, publishes
it as a prerelease. It needs no secrets. A pushed tag builds and does not publish. **Dragoon Android promote**
(`dragoon-android-promote.yml`) checks the release's files again and clears the prerelease flag. To take a release back, mark it a
prerelease again.

To release by hand: run Dragoon Android with Publish on, install the pack on a phone (Settings > Game client > From a file) and play,
then run Dragoon Android promote with the tag.

Automatically: the launcher repository's robots start these two workflows (its `docs/maintaining-the-mobile-apps.md`, "Dragoon's own
track"). Both of their switches are off by default.

The online core in the pack is the launcher repository's own, at its release `android-v<core>`. It has the Android changes, so
`tools/android/brawl-online-core-android.patch` is not used. This engine has not been built with the core yet: the first run shows whether it
does. Without it (**online** off) only a preview can be published.

## iOS

There is no release of its own: iOS loads no downloaded code, so Dragoon is linked into the launcher's app. The launcher's `ios.yml` checks
out the commit that its `ios.lock` pins, runs `tools/ios/build-dragoon-engine.sh` and links the result, but only once `ios.lock` names that
same commit as tested on a device.

## Checks

`python3 -m unittest discover -s tools/ci -p 'test_*.py'`: the pack's name, tag, manifest and files.
