# RecFlare Quest

A native hook library that points a sideloaded **Rec Room (Meta Quest)** client at a
private RecNet server, for **game-preservation** purposes. It is the Quest counterpart
to the PC BepInEx plugin ([`recnet-plugin`](../recnet-plugin)) — same effect, but on
Android/IL2CPP there is no BepInEx, so everything is done with **inline hooks in one
injected native library** (`libvrsupport.so`).

> ⚠️ This disables client-side certificate validation. It ships **no** copyrighted Rec Room
> assets — you supply your own extracted APK/OBB. Don't redistribute game binaries.

## What it does

All patches live in `src/recflare_hook.cpp`. A `constructor` spawns a thread that waits
for `libil2cpp.so`, then installs inline hooks (via [And64InlineHook](https://github.com/Rprop/And64InlineHook))
at the RVAs listed below.

| Patch | Target | Effect |
| --- | --- | --- |
| Name-server redirect | `BestHTTP.HTTPManager.SendRequest(HTTPRequest)` | rewrite host `ns.rec.net` → `ns.recflare.net` (the nameserver response supplies every other service URL) |
| Cert-validation bypass | `Mono.Unity.UnityTlsContext.VerifyCallback` | force `UNITYTLS_X509VERIFY_SUCCESS`, so a custom cert is accepted |
| Cert-**pinning** bypass | `EKAKCHPEMEJ.KNDLCMMMHAK(HTTPRequest, X509Certificate, X509Chain)` | accept unconditionally — a separate check from the one above, see below |
| Oculus App ID | `PlatformSettings.get_AppID` / `get_MobileAppID` | return your own registered Oculus app id |
| Photon | `HPEENKELKDJ.MGKINLFMJLB()` → `AppSettings` | inject Photon App IDs / server (postfix, like the PC `PhotonPatches`) |
| Image signing | `GDHOAGNFOBD.IMKOEDHDCIB(byte[], byte[])` | accept unsigned images, so a self-hosted server's images load (narrower than the PC `ImageSigningPatch`) |
| Request/response logging | `SendRequest` + `HTTPRequest.CallCallback()` | log every URL, status, body and exception (dev aid; see **HTTP tracing**) |
| Anti-cheat / quit tracing | `IBPKDJLFBHM.FNODNAHADDD`, `SessionManager.FatalApplicationQuit` / `TryApplicationQuit` | log-only: name the detection or reason behind a quit (dev aid) |
| Platform-account bypass (conditional) | `ovr_Message_IsError`, `ovr_GetLoggedInUserID`, `ovr_User_GetID`, `ovr_Message_GetUserProof`, `ovr_UserProof_GetNonce` (exported by `libovrplatformloader.so`) | steer the client to its own username/password login — **only** when no Oculus App ID is configured, see below |

### Platform authentication — the two builds

`Oculus App Id` selects which of two builds you are making. Everything in this section is
armed or disarmed by that one key.

**App ID configured — the Meta build.** The client initialises the platform against your own
registered Meta app, and Meta's real entitlement and login flow runs end to end. None of the
hooks below are armed; a genuine entitlement or login failure stays visible.

**App ID blank — the no-Meta-account build.** For players who want to play without a Meta
account. The client falls back to *Rec Room's* app id (`2173678582678296`), which doesn't
match your package, so Meta refuses everything:

```
User is not entitled for appid 2173678582678296 (PackageNotInLibrary)
```

Left alone that is fatal twice over — the entitlement check fails closed ("You do not have
permission to play this game"), and if you only fix that, `ovr_GetLoggedInUserID` returns 0,
the client tries `graph.oculus.com/v1.20/me/sdk_accounts`, gets `190 Invalid OAuth 2.0 Access
Token`, logs "An unknown error occurred. Request failed." and then **hangs on "Connecting to
server…" forever** with no exception and no quit. So three things are needed together:

| Hook | Without it |
| --- | --- |
| entitlement message → not-an-error | "You do not have permission to play this game" |
| `GetLoggedInUserID` / `User_GetID` → `1` when the real call says 0 | silent hang on "Connecting to server…" |
| user-proof message → not-an-error, with a placeholder nonce | "GetPlatformIdProof failed: Failed to get Oculus Login" at the login screen |

Together they get the client to its own username/password screen. **None of this
authenticates anything.** The user id is the sentinel `1` and the nonce is the fixed string
`recflare-no-platform-account`; neither can be verified against Meta by anyone. The server is
expected to *reject* them — that rejection is what makes the client fall through to
credentials. A healthy no-Meta login looks like this:

```
[http<-] 400 https://auth.recflare.net/connect/token   ← platform id 1 refused
[http<-] 200 https://auth.recflare.net/connect/token   ← username/password accepted
```

> **Server-side requirement:** exclude platform id `1` from platform authentication. Every
> no-Meta client sends the same id and the same nonce, so a server that *accepts* them would
> log every one of those players into a single shared account.

A real id or a real nonce is always passed through untouched, so these hooks are inert the
moment a genuine Meta session exists. They also hook exported symbols rather than RVAs, so
they survive a game-build rebase untouched — unlike the 20230302 build's `graph.oculus.com/me`
response stub (`<LoadUser>b__60_9`, RVA `0x37BBB78` on 2168575), which is **not** used here:
it forges a specific account id rather than an unusable one, and proved unnecessary.

### Certificate validation

Build 2106701 bundled BestHTTP's own BouncyCastle TLS stack, and the bypass stubbed
`LegacyTlsAuthentication.NotifyServerCertificate` — the same target the PC plugin's
`DisableTLSPinning` uses. **2168575 removed that stack entirely** (`global-metadata.dat`
contains neither `LegacyTlsAuthentication` nor `BouncyCastle`), moving BestHTTP onto the
platform stack — `MonoTlsStream` / `UnityTlsContext`, i.e. mbedTLS via UnityTls.

The problem moved with it rather than going away. Unity 2020.3 validates against Mono's
*bundled* CA set, not Android's system store, and that bundle lacks newer roots — so a
Cloudflare-fronted host (ECDSA leaf → GTS WE1 → GTS Root R4) fails with
`UNITYTLS_X509VERIFY_FLAG_NOT_TRUSTED` (`0x8`) even though the headset itself trusts R4.
The hook therefore targets the **instance** overload of `UnityTlsContext.VerifyCallback`
— not the static `[MonoPInvokeCallback]` trampoline, and not `Debug.CheckAndThrow` (by the
time that runs the native handshake has already aborted).

**That is only half of it.** Rec Room pins certificates *on top of* the TLS trust decision,
and the two are independent — fixing trust alone gets you a working handshake and then a
silent shutdown. `EKAKCHPEMEJ` holds a `byte[][]` of pinned SPKI hashes and checks every
response (`KNDLCMMMHAK` → `FONBPFGIHGB` walks to the root → `BDBPJJCIFNE` compares →
`MEEELJJBJIP` reports). A self-hosted host never matches the pins, so it reports
`NetworkCertificateMismatch` and the client quits itself:

```
[anticheat] report reason=103 (NetworkCertificateMismatch)
            msg="recflare.net | WE1 | GTS Root R4 | BPN0c6doi2CuQ7g1xYEwe0tJ..."
```

Both hooks are required and neither substitutes for the other. On 2106701 this never came
up separately because stubbing BouncyCastle's `NotifyServerCertificate` happened to cover
both; on 2168575 they are genuinely two checks in two places.

### HTTP tracing

The port of the PC plugin's `SendRequestPatch` logging, with the same four `[Advanced]`
config keys so a PC config can be reused:

| Key | Default | Effect |
| --- | --- | --- |
| `Log HTTP` | `true` | one line per request and per response; **non-2xx bodies always shown** |
| `Debug` | `false` | full tracing — request bodies and *every* response body |
| `Log HTTP Body Max` | `10000` | per-body cap; the excess is noted, never silently dropped |
| `Log Noisy Endpoints` | `false` | include telemetry/heartbeat traffic (gamesight, heartbeat, identify, httpapi, data/event) |

```
[http]   POST https://auth.recflare.net/connect/token
[http]     body=grant_type=create_account&client_id=recroom&…
[http<-] 400 https://auth.recflare.net/connect/token
[http<-]   body={"error":"invalid_grant","error_description":"…"}
```

> ⚠️ `Debug = true` logs **auth tokens, client secrets and passwords**. Careful sharing.

Bodies are read via `GetEntityBody()` / `get_Data()` invoked *by name*, so this survives a
build rebase with no new RVAs. Text-vs-binary uses the content type **plus** a byte sniff,
because `Content-Type` isn't reliably set at `SendRequest` time (multipart bodies set it
lazily while already carrying raw image bytes); binary renders as printable characters with
`\xNN` escapes so multipart framing stays readable. A single logcat message truncates around
4 KB, so long bodies are emitted as numbered continuation lines (`body=[1] …`, `[2] …`)
rather than being cut off mid-JSON.

Config is baked in at build time, but the same file pushed to
`/sdcard/Android/data/<package>/files/recflare.cfg` toggles `Debug` without a rebuild.

### Diagnosing a silent quit

The client shuts down through `FatalApplicationQuit` → `TryApplicationQuit` →
`Application.Quit`, with **no exception and no error line** — a graceful Photon disconnect
and then it kills its own process. (The `SpeedHackDetector` `NullReferenceException` that
shows up in logcat is teardown noise a second *later*, not the cause.)

What makes it tractable: detections are reported through `IBPKDJLFBHM` (the PlayerReporting
client) with a reason enum the obfuscator left **readable** — `Obscured`, `Time`, `Inject`,
`UnknownDll`, `ImageSignature`, `NetworkCertificateMismatch`, `Memory_Hash_Mismatch`,
`Driver_Invalid_Signature`, and so on. The hook prints the name and message, so a quit
identifies itself instead of having to be re-derived.

To find the code behind an address, use [`scripts/xref.py`](scripts/xref.py) (below). Note
that `A64HookFunction` redirects with `LDR`/`BR` and never touches `x30`, so
`__builtin_return_address(0)` inside a hook is the *real* caller — subtract the logged
module base and you have an RVA to look up. Unity's `StackTraceUtility.ExtractStackTrace()`
is not an option; it returns an empty string in this player.

### Finding callers: `scripts/xref.py`

`dump.cs` lists every method's RVA but has no cross-references, and IL2CPP is AOT-compiled
— a call is just a `bl` with a PC-relative immediate. So scanning `.text` for branches to an
address gives real xrefs in about two seconds:

```sh
scripts/xref.py libil2cpp.so dump.cs 0x6912F5C          # who calls this?
scripts/xref.py --calls libil2cpp.so dump.cs 0x342AB38  # what does this call?
scripts/xref.py --whois libil2cpp.so dump.cs 0x76F787C  # which method is this address in?
```

**Check a target's length before hooking it.** `A64HookFunction` overwrites 20 bytes;
`Application.Quit()` is *8* (`mov w0, wzr; b Quit(int)`), so hooking it corrupts the next
function and kills the process at startup. The next method's RVA in `dump.cs` bounds the
one you are looking at.

Config is **baked into the APK at build time**: copy `recflare.cfg.example` to
`recflare.cfg` in the repo root, edit it, and `build-hook.sh` compiles those values
(package name, name-server host, Oculus App ID, Photon App IDs / server) into
`libvrsupport.so` via a generated `config_generated.h`. The **Package Name** (default
`net.recflare.RecFlare`) also drives the manifest rename in `prepare-project.sh`, so the
sideloaded client coexists with the store app. The Photon app ids and the Oculus App ID are
per-deployment credentials with **no built-in defaults** — supply your own or the
corresponding patch does nothing. Other keys you omit use the compiled-in
defaults. The same file can optionally be pushed to
`/sdcard/Android/data/<package>/files/recflare.cfg` to override at runtime without a
rebuild.

## The RVAs

The hooks use hardcoded RVAs from an [Il2CppDumper](https://github.com/Perfare/Il2CppDumper)
run of `libil2cpp.so` against the **matching** `global-metadata.dat` (for this build,
the 29,021,860-byte file; a mismatched metadata yields wrong RVAs). If the game updates,
re-dump and update the `k*RVA` / offset constants at the top of `recflare_hook.cpp`.

Obfuscated names are re-randomised every build, so re-resolve by *signature*, not by name
— the header comments record the rule for each (e.g. the Photon target is the only
concrete instance, 0-parameter method returning `Photon.Realtime.AppSettings`). Check
[`../recnet-plugin/Patches/*.cs`](../recnet-plugin) first: the PC plugin is usually
updated ahead of this one and its comments carry the rename chains verbatim.

Current build: versionCode `2168575` (`20230414`), `libil2cpp.so` md5
`eaa5ebbfce2dc484424f049aa37cd17e`.

RVAs for `2168575`, with the `2106701` values they replaced:

| Target | 2106701 | 2168575 |
| --- | --- | --- |
| `HTTPManager.SendRequest(HTTPRequest)` | `0x6B553D8` | `0x70440E8` |
| `HTTPRequest.CallCallback()` | `0x6B5DFA0` | `0x704C93C` |
| `PlatformSettings.get_AppID` | `0xA2FB10C` | `0x962D660` |
| `PlatformSettings.get_MobileAppID` | `0xA2FB0EC` | `0x962D808` |
| Photon `AppSettings` factory | `0x34D6828` (`GPFPFDBGCEK.AMOHMPKKGHL`) | `0x38B6854` (`HPEENKELKDJ.MGKINLFMJLB`) |
| Cert validation | `0x6D21564` (`LegacyTlsAuthentication.NotifyServerCertificate`) | `0x90AA350` (`UnityTlsContext.VerifyCallback`) |
| Cert pinning | — (covered by the above) | `0x5D8C1A8` (`EKAKCHPEMEJ.KNDLCMMMHAK`) |
| Image signing | — (not patched) | `0x6671BA0` (`GDHOAGNFOBD.IMKOEDHDCIB`) |
| Cheat report | — | `0x6912F5C` (`IBPKDJLFBHM.FNODNAHADDD`) |
| Quit funnels | — | `0x367D328` / `0x367D1D4` (`SessionManager.FatalApplicationQuit` / `TryApplicationQuit`) |

Every struct field offset used by the hooks (`HTTPRequest`, `HTTPResponse`, `AppSettings`)
is **unchanged** between the two builds.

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
  `2168575`) and the matching **OBB**. These are **not** in this repo — they're
  copyrighted game assets you extract yourself.

## Build

One command turns a pure store APK into a signed, distributable patched APK:

```sh
export ANDROID_NDK=~/x/ndk/android-ndk-r27c
cp recflare.cfg.example recflare.cfg     # then edit your server / app ids
scripts/build.sh /path/to/RecRoom-store.apk
# -> build/out.apk  (config baked in)
```

### Building for the Meta store

Meta's uploader rejects the raw sideload build three ways; `prepare-project.sh` handles all
of them:

| Rejection | Fix | Default |
| --- | --- | --- |
| "The VRAPI library is not supported for applications created after 06-19-2024" | `OPENXR=1` → [`openxr-swap.sh`](scripts/openxr-swap.sh) | on |
| "Android Target SDK version is 31, but should be 32 or greater" | `TARGET_SDK=32` | on |
| a versionCode already uploaded | `VERSION_CODE=<higher>` | keeps the APK's |

```sh
OPENXR=1 TARGET_SDK=32 VERSION_CODE=2168576 VERSION_NAME=2168575.1 \
  scripts/build.sh RecRoom-store.apk
```

`OPENXR=0` keeps the original VrApi stack (fine for sideloading, rejected by Meta).
`versionName` is free-form; `versionCode` is an **integer**, so a value like `2168575.1` can
only be the name.

> ⚠️ **Bumping `versionCode` invalidates the OBB.** Unity rebuilds
> `main.<versionCode>.<package>.obb` at runtime, so a `2168576` APK looks for a `2168576`
> OBB and boots with no assets otherwise. Rename (or copy — copying leaves the previous
> build bootable as a fallback) the OBB to match, both on-device and for the file you upload
> to Meta.

`sdkInfo` and `versionInfo` live in **`apktool.yml`**, not the decoded manifest — apktool
strips `<uses-sdk>` and the version attributes and re-emits them at build time, so that file
is the only place they can be set.

### The OpenXR swap

The game ships Unity's Oculus XR Plugin 1.12.1, whose `libOVRPlugin.so` is the **VrApi**
build of OVRPlugin 1.66.0 and links `libvrapi.so`. `com.unity.xr.oculus` 3.0.2 ships the
*same* OVRPlugin build compiled against **OpenXR**, linking `libopenxr_loader.so` instead,
and exporting a strict superset of the VrApi build's `ovrp_*` symbols (477 vs 469, none
dropped) — so `libOculusXRPlugin.so` and the game's baked-in `OVRPlugin.cs` P/Invokes keep
resolving against it. That makes it a drop-in swap rather than a port:

```
libOVRPlugin.so (vrapi) -> libOVRPlugin.so (openxr)
libvrapi.so             -> deleted
                        +  libopenxr_loader.so
manifest                +  IMMERSIVE_HMD category, <queries> for com.oculus.systemdriver
```

`libOculusXRPlugin.so` is deliberately **not** swapped: 3.0.2's copy targets Unity 2021.2+'s
XR SDK interface, and this game is 2020.3.33f1 with `Unity.XR.Oculus.dll` already compiled
into `libil2cpp.so` against the 1.12.1 API. The script pins SHA-256s for both swapped-in
binaries and refuses to run if the game's OVRPlugin version isn't the one it was verified
against.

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
VC=2168575                     # versionCode
OBB=/path/to/main.2168575.com.............obb   # your source OBB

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
| `scripts/prepare-project.sh` | apktool decode + package rename + LAUNCHER + SDK/version overrides |
| `scripts/openxr-swap.sh` | VrApi → OpenXR lib swap, so Meta's uploader accepts the binary |
| `scripts/build-hook.sh` | bake config + compile libvrsupport.so + inject into libmain.so |
| `scripts/gen-config.py` | recflare.cfg → `config_generated.h` (baked at build time) |
| `scripts/cfg-get.py` | read one recflare.cfg key (used by the shell scripts) |
| `scripts/inject.py` | LIEF DT_NEEDED injection |
| `scripts/build-sign.sh` | apktool rebuild → arsc fix → zipalign → apksigner → build/out.apk |
| `scripts/xref.py` | static caller/callee finder over `libil2cpp.so` + `dump.cs` (see above) |
| `scripts/patch_metadata.py`, `list_literals.py` | il2cpp v27 metadata helpers (the metadata-patch route is a **dead end** for the server redirect — kept for reference) |
| `recflare.cfg.example` | config template (PC-plugin key names); copy to `recflare.cfg`, baked in at build |

## Credits

- 2023 APKs and OBBs: fusion6624 on Discord
- PC ground truth: [`recnet-plugin`](../recnet-plugin).
- [And64InlineHook](https://github.com/Rprop/And64InlineHook) © Rprop (MIT).
- [Il2CppDumper](https://github.com/Perfare/Il2CppDumper), [LIEF](https://lief.re).
