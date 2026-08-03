# CLAUDE.md

Guidance for working in this repo. `README.md` is the user-facing overview; this file is the
stuff you only learn by getting burned. **Read this before rebasing onto a new game build.**

This is the Quest half of RecFlare — a native hook library (`libvrsupport.so`) injected into a
sideloaded Rec Room APK via a `DT_NEEDED` entry on `libmain.so`, pointing the client at a
self-hosted RecNet server. The PC half is the sibling BepInEx plugin at `../recnet-plugin`.
Everything lives in one file, `src/recflare_hook.cpp`.

## Ground rules

- **Work on `working-20230302`.** `master`'s commits past `4f0c7e7` are an abandoned line of
  work. Its `recflare_hook.cpp` *looks* like a finished rebase and its RVAs happen to be
  right, but the surrounding approach was rejected. Treat it as reference-only — though read
  it before dismissing it: `openxr-swap.sh` came from there and was believed broken only
  because the cert-pinning quit (gotcha 3) made a silent shutdown look like an XR failure.
  Port deliberately; don't cherry-pick the branch.
- **Do not patch Oculus platform authentication.** No entitlement bypass, no fake logged-in
  user id or user-proof nonce, no `graph.oculus.com/me` stub. Real Meta auth is used. The only
  Oculus-side hook that stays is the `get_AppID` / `get_MobileAppID` override, which is
  *configuration* — it points the client at the operator's own registered app.
- **Il2CppDumper output goes in `~/x/`, never `/tmp`.** A dump is ~650 MB and filling tmpfs
  silently wedges the shell.
- **The metadata-patch route is a dead end** for the server redirect. `patch_metadata.py` /
  `list_literals.py` are kept for reference only; hook, don't rewrite `global-metadata.dat`.

## Build

```sh
export ANDROID_NDK=~/x/ndk/android-ndk-r27c
scripts/build.sh <pristine-store.apk>      # -> build/out.apk, ~30s
adb install -r build/out.apk
```

For a Meta store upload the three rejections are handled by `prepare-project.sh` env vars —
`OPENXR=1` (default; drops `libvrapi.so`), `TARGET_SDK=32` (default), and
`VERSION_CODE=<higher than the last upload>`. **`sdkInfo` and `versionInfo` live in
`apktool.yml`, not the decoded manifest** — apktool strips and re-emits them, so that file is
the only place they can be set. Bumping `versionCode` invalidates the OBB, whose name Unity
rebuilds at runtime as `main.<versionCode>.<package>.obb`; copy the OBB to the new name
rather than renaming, so the previous build stays bootable. See README → Building for the
Meta store.

`build.sh` chains `prepare-project.sh` (apktool decode + package rename + LAUNCHER),
`build-hook.sh` (bake `recflare.cfg` → `config_generated.h`, compile, LIEF-inject `DT_NEEDED`)
and `build-sign.sh` (rebuild → `resources.arsc` stored uncompressed → zipalign → apksigner
v2+v3). Because `prepare-project.sh` decodes fresh each time, injection always starts from a
pristine `libmain.so`. Keep `tools/debug.keystore` — Oculus ties tokens to app id + package +
signing cert, so the key must stay consistent.

## Testing on device

**The headset must be worn.** Off-head it sleeps within seconds and the app never gets past
init, which looks exactly like a startup crash. Don't work around this by disabling the
proximity sensor without asking — it's the user's device, and they generally prefer to drive
it themselves.

```sh
adb logcat -c && adb shell am start -n net.recflare.RecFlare/com.unity3d.player.UnityPlayerActivity
adb logcat -d -s RECFLARE
```

A healthy boot logs: every hook `armed`, then `intercepted https://ns.rec.net/ -> …`,
`unitytls verify: forcing 0x8 -> SUCCESS`, `cert pinning: accepting chain`, `[http<-] 200`,
and `photon appsettings: RT=… Voice=… Chat=…`. The logcat buffer holds days of history, so
`-d` after the fact is fine — no need to keep a capture running.

For request/response bodies set `Debug = true` in `recflare.cfg` (see README → HTTP
tracing). It can also be toggled without a rebuild by pushing the cfg to
`/sdcard/Android/data/<package>/files/recflare.cfg`. Those logs contain auth tokens and
client secrets, so don't paste them around wholesale.

## Rebasing onto a new game build

Targets are hardcoded `k*RVA` constants at the top of `recflare_hook.cpp`. Obfuscated
Assembly-CSharp names are re-randomised **every build**, so never trust a name — re-resolve by
*signature*.

1. **Check `../recnet-plugin/Patches/*.cs` first.** The PC plugin is usually updated ahead of
   this one and its comments record rename chains verbatim (e.g. `PhotonPatches.cs` carried
   `GPFPFDBGCEK.AMOHMPKKGHL` → `LEALBOODIEE.GBNKOFMAJPA` → `HPEENKELKDJ.MGKINLFMJLB`). This
   turns a blind search of a 100 MB `dump.cs` into one grep — and it reveals when a target has
   been *removed* rather than renamed.
2. **Dump:** `DOTNET_ROLL_FORWARD=Major dotnet Il2CppDumper.dll libil2cpp.so global-metadata.dat ~/x/rfdump<build>`.
   The metadata must match the `.so` or every RVA is wrong.
3. **Re-resolve each target** by the signature in its header comment (table below).
4. **Verify the prologue** before building — `llvm-objdump -d --start-address=0x… libil2cpp.so`
   (NDK's copy; there's no system `llvm-objdump`). In this ELF `Offset == VA == RVA`, so the
   file disassembles directly. You want a real frame setup (`sub sp` / `stp x29, x30`).
5. **Re-check field offsets** but expect them not to move — none did across 2106701 → 2168575.

### How to re-find each target

| Target | Signature to search for |
| --- | --- |
| `HTTPManager.SendRequest` | unobfuscated; BestHTTP names are stable |
| `HTTPRequest.CallCallback` | unobfuscated |
| `PlatformSettings.get_AppID` / `get_MobileAppID` | unobfuscated |
| Photon `AppSettings` factory | the only **concrete** instance, 0-param method returning `Photon.Realtime.AppSettings` (an abstract interface declaration also exists — not a target) |
| `UnityTlsContext.VerifyCallback` | the **instance** overload, *not* the static `[MonoPInvokeCallback]` trampoline and not `Debug.CheckAndThrow` |
| Cert pinning verifier | the static method taking `(HTTPRequest, X509Certificate, X509Chain)` returning `bool`, on the class holding a `byte[][]` of pinned hashes |
| Image signature verify | the static `(byte[], byte[]) -> bool` on the images class (`"api/images/"`) that constructs `RSACryptoServiceProvider` + `SHA1CryptoServiceProvider` and calls `VerifyData` |
| Cheat report | the static method taking `(<readable reason enum>, string, Nullable<int>)`, on the class with `"api/PlayerReporting/"` |
| `SessionManager.FatalApplicationQuit` / `TryApplicationQuit` | unobfuscated |

## Hard-won gotchas

1. **Certificates are two independent checks.** Fixing either alone looks like failure.
   *Trust*: Unity 2020.3 validates against Mono's **bundled** CA set, not Android's system
   store, and that bundle lacks newer roots — a Cloudflare-fronted host (ECDSA leaf → GTS WE1
   → GTS Root R4) fails `NOT_TRUSTED` (`0x8`) even though the headset itself trusts R4.
   *Pinning*: Rec Room separately compares the chain against baked-in SPKI hashes, which a
   self-hosted host never matches; it reports `NetworkCertificateMismatch` and **quits**. On
   2106701 one BouncyCastle stub covered both, so this reads as one problem in old code and
   isn't. Both hooks are required.

2. **`A64HookFunction` overwrites 20 bytes — check the target's length first.** Bound a method
   with the next RVA in `dump.cs`. `Application.Quit()` is *8* bytes
   (`mov w0, wzr; b Quit(int)`); hooking it corrupts the following function and kills the
   process during startup. Tail calls help: `Quit()` `b`s to `Quit(int)`, so hooking only the
   larger one covers both overloads *and* preserves the original caller in `x30`.

3. **Diagnose a silent quit, don't guess at it.** The client shuts down through
   `FatalApplicationQuit` → `TryApplicationQuit` → `Action.Invoke` → `Application.Quit` with
   **no exception and no error line** — graceful Photon disconnect, then it kills its own
   process. The lever is that detections are reported through the PlayerReporting class with a
   reason enum the obfuscator left **readable** (`Obscured`, `Time`, `Inject`, `UnknownDll`,
   `ImageSignature`, `NetworkCertificateMismatch`, `Memory_Hash_Mismatch`,
   `Driver_Invalid_Signature`, …). Hook that one method and the cause names itself. An early
   guess in this session that the culprit was `CheatManager.<OnUnknownDLLDetected>b__0` was
   wrong — the stub never even fired — and cost two build cycles.
   **Ignore the `SpeedHackDetector` `NullReferenceException`** in logcat: it fires ~1.2 s
   *after* the quit decision, during teardown. It is never the cause.

4. **Getting a caller from inside a hook.** `A64HookFunction` redirects with `LDR`/`BR` and
   never touches `x30`, so `__builtin_return_address(0)` is the real caller — subtract the
   logged libil2cpp base for an RVA. Unity's `StackTraceUtility.ExtractStackTrace()` returns
   an **empty string** in this player (managed traces are only materialised for logged
   exceptions), so don't reach for it.

5. **`scripts/xref.py` for cross-references.** `dump.cs` has RVAs but no xrefs; IL2CPP is
   AOT-compiled, so a call is a `bl` with a PC-relative immediate and scanning `.text` gives
   real xrefs in ~2 s.
   ```sh
   scripts/xref.py libil2cpp.so dump.cs 0xRVA           # who calls this
   scripts/xref.py --calls libil2cpp.so dump.cs 0xRVA   # what this calls
   scripts/xref.py --whois libil2cpp.so dump.cs 0xRVA   # which method contains this address
   ```
   `--calls` is the fast way to characterise an obfuscated method: its callees are mostly
   unobfuscated framework names, which usually give away what it does.

6. **`il2cpp_domain_get()` creates a domain, it doesn't just read one.** Calling it before
   runtime init aborts inside `il2cpp_init`. The hook thread instead polls
   `dlopen("libil2cpp.so", RTLD_NOLOAD)`.

7. **Packaging.** `resources.arsc` must be stored uncompressed and 4-byte aligned (Android
   11+) and the APK needs an apksigner v2/v3 signature, or install fails with `-124` /
   `NO_CERTIFICATES`. The OBB's on-device name must be
   `main.<versionCode>.<package>.obb` — Unity rebuilds that path at runtime, so the source
   file's own name is irrelevant.

8. **Cloudflare 403s are an edge problem, not a client bug.** An `"Attention Required!"` HTML
   body in the response log means fix it in the Cloudflare dashboard.

## Anti-cheat detections

Only two of the reason enum's values have actually been seen on a self-hosted server, and
both are patched: `NetworkCertificateMismatch` (103, quits) and `ImageSignature` (6, doesn't
quit — images just fail to load). The report hook stays armed precisely so a new one names
itself rather than showing up as another silent shutdown or a missing feature.

If `ImageSignature` reappears, note *which* of the caller's three report branches fired: the
last one (after `Convert.FromBase64String` has succeeded) means the signature parsed and
genuinely didn't verify, which the RSA-verify hook covers. An earlier branch means a
malformed or absent `sig` parameter, and the hook has to move up into the URL parser instead.
