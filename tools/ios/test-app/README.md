# Dragoon test app

The Dragoon engine alone in an iOS app, to see whether it runs on an iPhone or iPad before any launcher has it. One
screen: a Play button and the engine's log. It is an app of its own (`net.brawlonline.dragoontest`), beside the
launcher, whose files it can't see and does not touch. **It has never run on a device.** The simulator can't play it: the
library is for devices only.

It needs a game controller. There are no touch controls, and no online play.

## Build

On a Mac with Xcode, CMake, Ninja, Rust (`rustup target add aarch64-apple-ios`) and
[XcodeGen](https://github.com/yonaskolb/XcodeGen):

```sh
export REPO=<this repository> OUT=<a folder for the build>
# DRAGOON_DIR: Dragoon at 3004f02 with tools/ios/dragoon-ios.patch applied
DRAGOON_DIR=<dragoon> BUILD=$OUT/engine-build VERSION=0.0.1-ios $REPO/tools/ios/build-dragoon-engine.sh
ENGINE=$OUT/engine-build/engine $REPO/tools/ios/test-app/generate.sh
```

To see that it compiles, without signing:

```sh
xcodebuild -project $REPO/tools/ios/test-app/DragoonTest.xcodeproj -scheme DragoonTest -configuration Release \
  -destination generic/platform=iOS -derivedDataPath $OUT/app CODE_SIGNING_ALLOWED=NO build
```

For a device, signed. `TEAM` is the Apple developer team's id; `-allowProvisioningUpdates` lets Xcode register the
app's id with that team and make its profile (Xcode has to be signed in to the account):

```sh
xcrun devicectl list devices            # the identifier of the iPad: "available (paired)"
export DEVICE=<that identifier> TEAM=<team id>
xcodebuild -project $REPO/tools/ios/test-app/DragoonTest.xcodeproj -scheme DragoonTest -configuration Release \
  -destination "id=$DEVICE" -derivedDataPath $OUT/app -allowProvisioningUpdates DEVELOPMENT_TEAM=$TEAM build
export APP=$OUT/app/Build/Products/Release-iphoneos/DragoonTest.app
codesign -d --entitlements - $APP       # application-identifier, team-identifier, get-task-allow
```

For each later build raise `CURRENT_PROJECT_VERSION` in `project.yml` and run `generate.sh` again: with the same
number, a device may keep the old program.

## What the person with the iPad does

1. Unlock it and keep it awake, on the same network as the Mac (or on a cable). Developer Mode must be on (Settings,
   Privacy & Security); it is if apps from this Mac ran there before.
2. Connect a game controller (Settings, Bluetooth).
3. Have a disc image of their own Super Smash Bros. Brawl (RSBE01, revision 1 or 2: iso, ciso, wbfs, gcz, wia or rvz),
   and room for it: this app has its own folder, so the launcher's copy does not count.
4. Watch the game and say what is seen and heard: the Mac only gets the log.

## Install and play

```sh
export ID=net.brawlonline.dragoontest
xcrun devicectl device install app --device $DEVICE $APP
```

"Failed to load provisioning paramter list" is printed by every `devicectl` call and means nothing. Never uninstall the
app to get a clean start: that deletes its disc image too.

Put the disc image in the app's folder, once. Either in the Files app (On My iPad, Dragoon Test), or from the Mac:

```sh
xcrun devicectl device copy to --device $DEVICE --domain-type appDataContainer --domain-identifier $ID \
  --source <image>.iso --destination Documents/brawl.iso
```

With one image there and no `Config.toml`, Play writes this one:

```toml
[paths]
dvd_root = "brawl.iso"
```

Write it by hand for an extracted disc, or with several images. The path is relative to `Config.toml`; an absolute one
stops working when iOS moves the app's folder, at any install. Environment variables go in `Documents/launch.env`, one
`NAME=value` a line, such as `BRAWL_DRAGOON_MEMORY_MB=64`.

Then press Play, or start it from the Mac, which shows the engine's output until Ctrl-C:

```sh
xcrun devicectl device process launch --console --terminate-existing --device $DEVICE $ID -- -Play
```

A second game in the same run of the app has never been tried. If it fails, close the app before the next one.

## The logs

```sh
mkdir -p $OUT/logs
# What the app's screen showed, from the last run
xcrun devicectl device copy from --device $DEVICE --domain-type appDataContainer --domain-identifier $ID \
  --source Documents/test-app.log --destination $OUT/logs/test-app.log
# The engine's own: Documents/Logs/brawl_<time>_pid<pid>/console.log, and crash_*.txt after a crash
xcrun devicectl device info files --device $DEVICE --domain-type appDataContainer --domain-identifier $ID \
  --subdirectory Documents/Logs
xcrun devicectl device copy from --device $DEVICE --domain-type appDataContainer --domain-identifier $ID \
  --source Documents/Logs/<session>/console.log --destination $OUT/logs/console.log
# iOS's own crash reports (a killed app leaves nothing else): look for DragoonTest and JetsamEvent
xcrun devicectl device info files --device $DEVICE --domain-type systemCrashLogs
```

What to look for, in order:

| Line | Meaning |
|---|---|
| `engine dragoon <version>, abi 1` | the app and the library's static initialisers got through |
| `start: 0` | the game's thread runs |
| `interpreter ready: 1024 MiB of address space ...` | the reservations worked; `refused` lines before it say which did not |
| `... MiB left before the app's memory limit` | what the device gives this app |
| `disc image: ... RSBE01 revision ...` | the disc is read |
| a picture, sound, the controller | only the person at the device can tell |

`[dragoon] interpreter refused` for all three sizes means the app needs the entitlement
`com.apple.developer.kernel.extended-virtual-addressing`, which has to be turned on for the app's id.
