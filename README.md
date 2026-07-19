# RecFlare Quest

A native hook library that points a sideloaded **Rec Room (Meta Quest)** client at a
private RecNet server, for **game-preservation** purposes. It is the Quest counterpart
to the PC BepInEx plugin ([`recnet-plugin`](../recnet-plugin)) — same effect, but on
Android/IL2CPP there is no BepInEx, so everything is done with **inline hooks in one
injected native library** (`libvrsupport.so`), the same approach the `meownet` mod uses.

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

Runtime config (no rebuild): `recflare.cfg` on the device — see `recflare.cfg.example`.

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
- **apktool**, **zipalign**, **apksigner**, and a debug keystore — in a `tools/` dir (see
  `scripts/build-sign-install.sh`). Signing must be **consistent**: the Oculus platform
  ties tokens to your app id + package name + signing cert, so keep the same key and
  register that package/cert with your Oculus app.
- **A decoded apktool project** of your own Rec Room APK (`RECFLARE_PROJECT`, default
  `~/x/recflare-pure`), package-renamed to `net.recflare.RecFlare`, plus the matching
  **OBB**. These are **not** in this repo — they're copyrighted game assets you extract.

## Build & install

```sh
# 1. compile libvrsupport.so and inject it into the project's libmain.so
ANDROID_NDK=~/x/ndk/android-ndk-r27c RECFLARE_PROJECT=~/x/recflare-pure \
  scripts/build-hook.sh

# 2. rebuild + sign + install the APK, and push the OBB (first time)
scripts/build-sign-install.sh install
scripts/build-sign-install.sh obb        # edit OBB_SRC / VC in the script first

# 3. (optional) push your runtime config
adb push recflare.cfg /sdcard/Android/data/net.recflare.RecFlare/files/recflare.cfg
```

`scripts/build-sign-install.sh` re-stores `resources.arsc` uncompressed (Android 11+
requires it stored + 4-byte aligned) and signs with an apksigner v2/v3 signature —
both are needed or the install fails (`Failure [-124]` / `NO_CERTIFICATES`).

Note on `build-hook.sh`: it injects into a *pristine* `libmain.so`. On first run it
stashes the project's current one as `libmain.orig.so`; make sure that stash is a
genuinely unmodified `libmain.so` (extract a fresh one from the original store APK if
in doubt), otherwise you'll stack injections.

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
| `scripts/build-hook.sh` | compile + inject |
| `scripts/inject.py` | LIEF DT_NEEDED injection |
| `scripts/build-sign-install.sh` | apktool rebuild → arsc fix → zipalign → apksigner → install/OBB |
| `scripts/patch_metadata.py`, `list_literals.py` | il2cpp v27 metadata helpers (the metadata-patch route is a **dead end** for the server redirect — kept for reference) |
| `recflare.cfg.example` | runtime config template (PC-plugin key names) |

## Credits

- PC ground truth: [`recnet-plugin`](../recnet-plugin) (based on CannedNet.Client).
- Injection/hook design mirrors the `meownet` Quest mod.
- [And64InlineHook](https://github.com/Rprop/And64InlineHook) © Rprop (MIT).
- [Il2CppDumper](https://github.com/Perfare/Il2CppDumper), [LIEF](https://lief.re).
