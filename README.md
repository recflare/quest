# RecFlare Quest

A native hook library that points a sideloaded **Rec Room (Meta Quest)** client at a
private RecNet server, for **game-preservation** purposes. It is the Quest counterpart
to the PC BepInEx plugin ([`recnet-plugin`](../recnet-plugin)) — same effect, but on
Android/IL2CPP there is no BepInEx, so everything is done with **inline hooks in one
injected native library** (`libvrsupport.so`).

> ⚠️ This disables client-side certificate validation and platform-auth checks. It ships
> **no** copyrighted Rec Room assets — you supply your own extracted APK/OBB. Don't
> redistribute game binaries.

## What it does

All patches live in `src/recflare_hook.cpp`. A `constructor` spawns a thread that waits
for `libil2cpp.so`, then installs inline hooks (via [And64InlineHook](https://github.com/Rprop/And64InlineHook))
and hooks a handful of exported `libovrplatformloader.so` symbols by `dlsym`.

| Patch | Target | Effect |
| --- | --- | --- |
| Name-server redirect | `BestHTTP.HTTPManager.SendRequest(HTTPRequest)` | rewrite host `ns.rec.net` → `ns.recflare.net` (the nameserver response supplies every other service URL) |
| TLS pinning bypass | `LegacyTlsAuthentication.NotifyServerCertificate` | no-op, so a custom cert is accepted (else the handshake aborts `user_canceled(90)`) |
| Entitlement bypass | `ovr_Message_IsError` (type `409688241`) | force "no error" so it stops saying "You do not have permission to play this game" |
| Logged-in user | `ovr_GetLoggedInUserID`, `ovr_User_GetID` | force non-zero — collapses the failing `graph.oculus.com` fallbacks |
| User proof / nonce | `ovr_Message_IsError` (type `578880643`), `ovr_Message_GetUserProof`, `ovr_UserProof_GetNonce` | feed the client a fake nonce so it builds auth params |
| Oculus App ID | `PlatformSettings.get_AppID` / `get_MobileAppID` | return your own registered Oculus app id |
| SDK-accounts stub | `OculusPlatformManager.<>c.<LoadUser>b__60_9(HTTPResponse)` | force the graph `/me` response to `{"id":…}` |
| Photon | `GPFPFDBGCEK.AMOHMPKKGHL()` → `AppSettings` | inject Photon App IDs / server (postfix, like the PC `PhotonPatches`) |
| Request/response logging | `SendRequest` + `HTTPRequest.CallCallback()` | log every URL and its status/body (dev aid) |

Config is **baked into the APK at build time**: copy `recflare.cfg.example` to
`recflare.cfg` in the repo root, edit it, and `build-hook.sh` compiles those values
(package name, name-server host, Oculus App ID, Photon App IDs / server) into
`libvrsupport.so` via a generated `config_generated.h`. The **Package Name** (default
`net.recflare.RecFlare`) also drives the manifest rename in `prepare-project.sh`, so the
sideloaded client coexists with the store app. Keys you omit use the compiled-in
defaults. The same file can optionally be pushed to
`/sdcard/Android/data/<package>/files/recflare.cfg` to override at runtime without a
rebuild.

## The RVAs

The hooks use hardcoded RVAs from an [Il2CppDumper](https://github.com/Perfare/Il2CppDumper)
run of `libil2cpp.so` against the **matching** `global-metadata.dat` (for this build,
the 29,773,852-byte file; a mismatched metadata yields wrong RVAs). If the game updates,
re-dump and update the `k*RVA` / offset constants at the top of `recflare_hook.cpp`.
The obfuscated names (`GPFPFDBGCEK.AMOHMPKKGHL`, `HEEMOONFCAF`, …) happen to match the
PC build here, but verify per build.

Current build: versionCode `2106701`, `libil2cpp.so` md5 `41df70b764576b20186883e7bbb86d3e`.

## Prerequisites

- **Android NDK r27c** (`ANDROID_NDK`). zig can't provide bionic libc; the real NDK is needed.
- **python3 + [LIEF](https://lief.re)** (`pip install lief`) for the DT_NEEDED injection.
- **A `tools/` dir** (git-ignored; point at it with `TOOLS`, default `<repo>/tools`)
  containing `apktool.jar`, `zipalign`, `lib/apksigner.jar`, and `debug.keystore`
  (alias `recflare`, pass `android`). Signing must be **consistent**: the Oculus
  platform ties tokens to your app id + package name + signing cert, so keep the same
  key and register that package/cert with your Oculus app. **Back this keystore up** —
  it's deliberately not committed, and losing it breaks the Oculus registration.
- **Your own pristine Rec Room store APK** (`com.AgainstGravity.RecRoom`, versionCode
  `2106701`) and the matching **OBB**. These are **not** in this repo — they're
  copyrighted game assets you extract yourself.

## Build

One command turns a pure store APK into a signed, distributable patched APK:

```sh
export ANDROID_NDK=~/x/ndk/android-ndk-r27c
cp recflare.cfg.example recflare.cfg     # then edit your server / app ids
scripts/build.sh /path/to/RecRoom-store.apk
# -> build/out.apk  (config baked in)
```

`build.sh` chains three steps you can also run individually:

```sh
scripts/prepare-project.sh RecRoom-store.apk   # apktool decode + package rename + LAUNCHER
scripts/build-hook.sh                          # compile libvrsupport.so + inject into libmain.so
scripts/build-sign.sh                          # rebuild + arsc-fix + zipalign + sign -> build/out.apk
```

The intermediate project and signed APK land under `build/` (git-ignored). Because
`prepare-project.sh` decodes fresh each time, `build-hook.sh` always injects into a
**pristine** `libmain.so` — no stale-injection footguns.

`build-sign.sh` re-stores `resources.arsc` uncompressed (Android 11+ requires it stored
+ 4-byte aligned) and signs with an apksigner v2/v3 signature — both are needed or the
install fails (`Failure [-124]` / `NO_CERTIFICATES`). The package rename (manifest
package + C2D permission + Firebase authority) lets it coexist with the store app and
avoids `INSTALL_FAILED_DUPLICATE_PERMISSION`.

## Distribute / install

`build/out.apk` is the deliverable. It needs the matching **OBB** (unchanged from the
store build) placed on the device at (`<package>` = your configured Package Name):

```
/sdcard/Android/obb/<package>/main.<versionCode>.<package>.obb
```

Install the APK, then push the OBB with adb:

```sh
PKG=net.recflare.RecFlare      # your Package Name
VC=2106701                     # versionCode
OBB=/path/to/main.2106701.com.............obb   # your source OBB

adb install -r build/out.apk
adb shell mkdir -p /sdcard/Android/obb/$PKG
adb push "$OBB" /sdcard/Android/obb/$PKG/main.$VC.$PKG.obb
```

The **on-device filename must be `main.<versionCode>.<package>.obb`** — Unity rebuilds
that exact path at runtime from the app's package name + versionCode, so the source
file's own name doesn't matter, only the destination does. (SideQuest and other
sideload tools handle this same placement for you.) The optional runtime config goes at
`/sdcard/Android/data/<package>/files/recflare.cfg`.

## Server side

`recflare.net` sits behind Cloudflare. A `POST` to `auth.recflare.net/connect/token`
can be blocked at the edge with a **403 before it reaches your origin** (bot-fight/WAF)
— check Cloudflare Security events if login fails with 403 but your server logs show no
such request. The response-logging hook prints the 403 body so you can tell a Cloudflare
challenge page from your app's JSON.

## Layout

| Path | Purpose |
| --- | --- |
| `src/recflare_hook.cpp` | all the hooks + config loader |
| `src/And64InlineHook.*` | vendored arm64 inline hooker (MIT, © Rprop) |
| `scripts/build.sh` | one-shot: store APK → signed patched APK |
| `scripts/prepare-project.sh` | apktool decode + package rename + LAUNCHER category |
| `scripts/build-hook.sh` | bake config + compile libvrsupport.so + inject into libmain.so |
| `scripts/gen-config.py` | recflare.cfg → `config_generated.h` (baked at build time) |
| `scripts/cfg-get.py` | read one recflare.cfg key (used by the shell scripts) |
| `scripts/inject.py` | LIEF DT_NEEDED injection |
| `scripts/build-sign.sh` | apktool rebuild → arsc fix → zipalign → apksigner → build/out.apk |
| `scripts/patch_metadata.py`, `list_literals.py` | il2cpp v27 metadata helpers (the metadata-patch route is a **dead end** for the server redirect — kept for reference) |
| `recflare.cfg.example` | config template (PC-plugin key names); copy to `recflare.cfg`, baked in at build |

## Credits

- 2023 APKs and OBBs: fusion6624 on Discord
- PC ground truth: [`recnet-plugin`](../recnet-plugin).
- [And64InlineHook](https://github.com/Rprop/And64InlineHook) © Rprop (MIT).
- [Il2CppDumper](https://github.com/Perfare/Il2CppDumper), [LIEF](https://lief.re).
