// RecFlare Quest hooks -- native port of the PC BepInEx plugin's SendRequestPatch.
//
// Loaded via an injected DT_NEEDED entry on libmain.so, so it runs before Unity.
// Waits for libil2cpp.so to appear, then inline-hooks
// BestHTTP.HTTPManager.SendRequest(HTTPRequest) and rewrites the name-server host,
// exactly like the Harmony Prefix does on PC:
//
//     if (request.Uri.Host == "ns.rec.net") request.Uri = <same uri, our host>;
//
// Only ns.rec.net is redirected -- the name-server response supplies every other
// service URL, so nothing else needs patching.

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "And64InlineHook.hpp"

// Declared by hand rather than including <android/log.h>, which is an NDK header
// and isn't part of the bionic libc headers zig ships.
extern "C" int __android_log_print(int prio, const char *tag, const char *fmt, ...);
#define LOGI(...) __android_log_print(4, "RECFLARE", __VA_ARGS__)
#define LOGE(...) __android_log_print(6, "RECFLARE", __VA_ARGS__)

// ---------------------------------------------------------------- config ----

// The official name-server host we redirect away from (never changes).
static const char *kOfficialNameServer = "ns.rec.net";

// Endpoints skipped when logging: high-frequency telemetry/heartbeat traffic that drowns
// out everything else. Same list as the PC plugin's SendRequestPatch. Set
// "Log Noisy Endpoints = true" to include them anyway.
static const char *kNoisyUrlParts[] = {
    "/api/gamesight/event", "/data/heartbeat", "/identify", "/httpapi", "/data/event",
};

// Content types treated as text; anything else is rendered as a byte preview. No
// Content-Type at all counts as text, so we err toward showing the body.
static const char *kTextContentTypes[] = {
    "text/", "application/json", "application/xml", "application/javascript",
    "application/x-www-form-urlencoded", "+json", "+xml",
};

// Il2CppArray: [Il2CppObject 0x10][bounds 0x10][length 0x18][data 0x20...] on 64-bit.
static const size_t kArrayLengthOff = 0x18;
static const size_t kArrayDataOff = 0x20;

// One logcat message truncates around 4 KB including tag and priority, so a long body is
// emitted as several continuation lines rather than being silently cut off.
static const size_t kLogChunk = 1500;

// Photon settings, overridable at runtime from a config file (see load_config).
// An obfuscated Assembly-CSharp method builds Photon.Realtime.AppSettings; we postfix
// it to inject these, mirroring the PC plugin's PhotonPatches.
//
// Its name is re-obfuscated every game build, so don't trust the name alone -- re-resolve
// by signature: it is the only *concrete* instance, 0-parameter method returning
// Photon.Realtime.AppSettings (there is also an abstract declaration on the interface;
// that one is not a hook target). 2168575: HPEENKELKDJ.MGKINLFMJLB, 2106701 had
// GPFPFDBGCEK.AMOHMPKKGHL. ../recnet-plugin/Patches/PhotonPatches.cs tracks the same
// chain and is usually updated first -- check it before searching dump.cs by hand.
static const uintptr_t kPhotonAppSettingsRVA = 0x38B6854;
// AppSettings field offsets (from the dump).
static const size_t kAppIdRealtimeOff = 0x10;
static const size_t kAppIdChatOff = 0x18;
static const size_t kAppIdVoiceOff = 0x20;
static const size_t kUseNameServerOff = 0x30;  // bool
static const size_t kFixedRegionOff = 0x38;
static const size_t kServerOff = 0x48;
static const size_t kPortOff = 0x50;    // int
static const size_t kProtocolOff = 0x60;  // int (Udp=0)

// Config. Defaults are baked in at build time: scripts/build-hook.sh generates
// config_generated.h from recflare.cfg and puts it on the include path, so the values
// ship inside the APK -- no device-side file needed. Each RF_* below falls back to a
// built-in default when the key is absent from recflare.cfg (or there's no config at
// all). The runtime file at /sdcard/Android/data/<pkg>/files/recflare.cfg still works
// as an optional override (see load_config).
#if defined(__has_include)
#  if __has_include("config_generated.h")
#    include "config_generated.h"
#  endif
#endif

#ifndef RF_PACKAGE
#  define RF_PACKAGE "net.recflare.RecFlare"
#endif
#ifndef RF_NAMESERVER_HOST
#  define RF_NAMESERVER_HOST "ns.recflare.net"
#endif
// No default app id either -- it ties a build to one Meta app, and an empty value simply
// disables the override so the client keeps its own (see the get_AppID hook).
#ifndef RF_OCULUS_APPID
#  define RF_OCULUS_APPID ""
#endif
// No defaults for the Photon app ids -- they're per-deployment credentials, so they come
// from recflare.cfg (which is git-ignored) or not at all. Empty means "leave the game's own
// value alone", which points at Rec Room's dead Photon apps, so multiplayer won't work
// until they're configured.
#ifndef RF_PHOTON_REALTIME
#  define RF_PHOTON_REALTIME ""
#endif
#ifndef RF_PHOTON_VOICE
#  define RF_PHOTON_VOICE ""
#endif
#ifndef RF_PHOTON_CHAT
#  define RF_PHOTON_CHAT ""
#endif
#ifndef RF_PHOTON_SERVER
#  define RF_PHOTON_SERVER ""   // empty = Photon Cloud
#endif
#ifndef RF_PHOTON_PORT
#  define RF_PHOTON_PORT 0      // 0 = Photon default
#endif
#ifndef RF_LOG_HTTP
#  define RF_LOG_HTTP 1         // one line per request and per response
#endif
#ifndef RF_DEBUG_HTTP
#  define RF_DEBUG_HTTP 0       // + full request/response bodies ("Debug" in the cfg)
#endif
#ifndef RF_LOG_BODY_MAX
#  define RF_LOG_BODY_MAX 10000
#endif
#ifndef RF_LOG_NOISY
#  define RF_LOG_NOISY 0        // include telemetry/heartbeat endpoints
#endif

static char g_nameserver_host[128] = RF_NAMESERVER_HOST;  // ns.rec.net -> this
static char g_oculus_appid[64]     = RF_OCULUS_APPID;
static char g_photon_realtime[64]  = RF_PHOTON_REALTIME;
static char g_photon_voice[64]     = RF_PHOTON_VOICE;
static char g_photon_chat[64]      = RF_PHOTON_CHAT;
static char g_photon_server[128]   = RF_PHOTON_SERVER;
static int  g_photon_port          = RF_PHOTON_PORT;
static bool g_log_http             = RF_LOG_HTTP;
static bool g_debug_http           = RF_DEBUG_HTTP;
static int  g_body_max             = RF_LOG_BODY_MAX;
static bool g_log_noisy            = RF_LOG_NOISY;

// HTTPRequest.CallCallback() fires when a request finishes (Response populated), so
// hooking it lets us log the response status + body -- revealing whether a 403 came
// from the origin, from Cloudflare (HTML challenge), or from no network at all.
static const uintptr_t kCallCallbackRVA = 0x704C93C;
static const size_t kReqResponseOffset = 0x70;  // HTTPRequest.<Response>k__BackingField
static const size_t kReqStateOffset = 0xB4;     // HTTPRequest.<State>k__BackingField (int)
static const size_t kReqExceptionOffset = 0x80; // HTTPRequest.<Exception>k__BackingField

// RVA of BestHTTP.HTTPManager.SendRequest(HTTPRequest), from Il2CppDumper run
// against libil2cpp.so + the 29,021,860-byte global-metadata.dat.
static const uintptr_t kSendRequestRVA = 0x70440E8;

// HTTPRequest.<Uri>k__BackingField
static const size_t kUriFieldOffset = 0x10;

// Certificate-validation bypass -- the successor to the PC plugin's DisableTLSPinning.
//
// 2106701 bundled BestHTTP's own BouncyCastle TLS stack, and the PC plugin stubs
// Org.BouncyCastle.Crypto.Tls.LegacyTlsAuthentication.NotifyServerCertificate. 2168575
// dropped that stack: global-metadata.dat contains neither "LegacyTlsAuthentication" nor
// "BouncyCastle" (2106701's contains both), so that hook has no target any more. BestHTTP
// now runs on the platform stack -- MonoTlsStream / UnityTlsContext, i.e. mbedTLS via
// UnityTls.
//
// That moved the problem rather than removing it. Unity 2020.3 validates against Mono's
// *bundled* CA set, not Android's system store, and the bundle lacks newer roots -- so a
// Cloudflare-fronted host (ECDSA leaf -> GTS WE1 -> GTS Root R4) fails with
// UNITYTLS_X509VERIFY_FLAG_NOT_TRUSTED (0x8) even though the headset itself trusts R4.
//
// The target is the *instance* overload
//   UnityTlsContext.VerifyCallback(unitytls_x509list_ref chain, unitytls_errorstate* es)
// and not the static [MonoPInvokeCallback] trampoline that forwards to it, nor
// Debug.CheckAndThrow -- by the time CheckAndThrow runs the native handshake has already
// aborted, so suppressing the throw would leave a dead session. Verified against the dump:
// unitytls_x509list_ref is a single ulong and errorState is a pointer, so the native
// signature is a plain 4-register (this, chain, errorState, MethodInfo*).
static const uintptr_t kUnityTlsVerifyRVA = 0x90AA350;
static const uint32_t kUnityTlsVerifySuccess = 0;  // UNITYTLS_X509VERIFY_SUCCESS
static const uint32_t kUnityTlsErrSuccess = 0;     // UNITYTLS_SUCCESS
static const size_t kErrorStateCodeOff = 0x4;      // unitytls_errorstate.code

// Oculus.Platform.PlatformSettings app id. Rec Room's original app id lives in the
// serialized ScriptableObject (in the OBB). We swap it for our own registered Oculus app
// so that real platform authentication runs against an app the user is actually entitled
// to -- this is configuration, not a bypass. Both the desktop (get_AppID) and mobile
// (get_MobileAppID) getters are overridden.
// App id value is g_oculus_appid (configurable); these are the getter RVAs.
static const uintptr_t kGetAppIDRVA = 0x962D660;
static const uintptr_t kGetMobileAppIDRVA = 0x962D808;

// Entitlement check, armed ONLY when no app id is configured (see init_thread).
//
// With an app id set, the client initialises the platform against an app the operator
// registered and the user owns, so the entitlement check passes on its own merits and
// this stays disarmed. With no app id the client initialises against *Rec Room's* app
// id -- a delisted title nobody can still be entitled to -- so the check can only ever
// fail, and it fails closed: "You do not have permission to play this game". Forcing it
// to pass is what makes an app-id-less sideload boot at all.
//
// ovr_Message_IsError / ovr_Message_GetType are exported from libovrplatformloader.so,
// so this needs no RVA and survives a game-build rebase untouched. GetType identifies
// the message; every message other than the entitlement reply is passed through with its
// real result.
static const int kEntitlementGetIsViewerEntitled = 409688241;

// User-proof message, handled under the same no-app-id condition as the entitlement check.
//
// Without a Meta session the proof request fails with 190 "Invalid OAuth 2.0 Access Token";
// the client logs "Oculus GetUserProof failed" then "GetPlatformIdProof failed: Failed to
// get Oculus Login" and refuses to continue. Supplying a placeholder nonce lets that step
// complete so the login flow moves on to the client's own credential entry.
//
// The nonce is deliberately a fixed, meaningless string: it cannot be verified against Meta
// by anyone, so a server that checks proofs properly will reject it. That rejection is the
// intended outcome -- it is what pushes the client to username/password. A server that
// *accepts* an unverifiable proof would be logging every no-Meta player in as the same
// account, so do not add a server-side shortcut for this value.
static const int kUserGetUserProof = 578880643;
static const char *kPlaceholderNonce = "recflare-no-platform-account";

// Placeholder platform user id, armed under the same no-app-id condition.
//
// This is NOT an identity: it is a sentinel that makes the Oculus platform path fail in a
// way the client *handles* instead of one it hangs on. With no Meta session
// ovr_GetLoggedInUserID returns 0; the client logs "GetLoggedInUser failed: User ID was
// zero", falls back to GET graph.oculus.com/v1.20/me/sdk_accounts, gets 190 "Invalid OAuth
// 2.0 Access Token", logs "An unknown error occurred. Request failed." from
// OculusPlatformManager.<>c.<LoadUser>b__60_9 -- and then simply stops, leaving the app on
// "Connecting to server..." forever with no exception and no quit.
//
// A non-zero id makes it take the native path instead, which fails against RecNet (the
// server verifies Oculus logins for real and this id verifies as nobody) and drops the
// player on the client's own username/password login -- the point of an app-id-less build,
// for players with no Meta account. Nothing here can authenticate: it is designed to fail,
// just at a step the client has a fallback for.
//
// If this alone is not enough, the next lever up is the /me response stub the 20230302
// build used: OculusPlatformManager.<>c.<LoadUser>b__60_9(HTTPResponse) -- re-resolved for
// 2168575 at RVA 0x37BBB78 (it was 0x3486DC8 on 2106701). Not armed; try the id alone
// first, because that stub forges a *specific* account id rather than an unusable one.
static const unsigned long long kNoPlatformUserId = 1ULL;

// BestHTTP.HTTPResponse field offsets (from the dump).
static const size_t kRespStatusCodeOffset = 0x18;  // int <StatusCode>k__BackingField

// Certificate PINNING -- a second, independent check on top of the TLS trust decision above.
//
// EKAKCHPEMEJ holds a byte[][] of pinned SPKI hashes and verifies each response against it:
//   KNDLCMMMHAK(HTTPRequest, X509Certificate, X509Chain) -> bool   <- the verifier (hooked)
//   FONBPFGIHGB(X509Certificate, X509Chain)                        <- walks up to the root
//   BDBPJJCIFNE(Uri, List<string>, byte[])                         <- compares against the pins
//   MEEELJJBJIP(reason, message)                                   <- reports the failure
// On a miss it reports NetworkCertificateMismatch (103) with "host | issuer | root | spki",
// and that report quits the app. Against recflare.net the device logged exactly:
//   "recflare.net | WE1 | GTS Root R4 | BPN0c6doi2CuQ7g1xYEwe0tJnfvBYc7m3ka9a9VhGDWu..."
//
// This is why the UnityTls bypass alone was not enough. That one fixes *trust* -- Unity's
// bundled CA set has no GTS Root R4, so the handshake fails before anything else. This one
// fixes *pinning* -- even a perfectly trusted chain is rejected unless it matches Rec Room's
// baked-in pins, which a self-hosted host never will. Both hooks are required; neither
// substitutes for the other. It is the direct successor to the PC plugin's DisableTLSPinning.
//
// Replace-only: returning true without calling the original means no report is ever built,
// so nothing reaches the quit path.
static const uintptr_t kCertPinVerifyRVA = 0x5D8C1A8;

// Image signing. Image URLs carry a signature the client verifies against a baked-in RSA
// public key; a self-hosted server can't produce one, so verification fails, the client
// reports ImageSignature (6), and images don't load. It does *not* quit over this -- profile
// pictures and other images are simply missing.
//
// The images class (GDHOAGNFOBD, "api/images/") parses the URL and ends at
//   IMKOEDHDCIB(byte[] data, byte[] signature) -> bool
// which news up RSACryptoServiceProvider + SHA1CryptoServiceProvider and calls
// RSACryptoServiceProvider.VerifyData. That is the same crypto the PC plugin's
// ImageSigningPatch forces true, but here it is reachable at one game-specific entry point,
// so this hook is narrower: the PC patch forces *every* mscorlib RSA verification to succeed
// (its own comment calls that a blunt instrument), while this only affects image signatures
// and leaves the TLS/certificate paths untouched.
//
// Of the three report sites in the caller, the failure seen on device is the last one -- the
// one reached after Convert.FromBase64String has already succeeded -- i.e. the signature
// parsed fine and genuinely did not verify, which is exactly what this returns true for.
// Replace-only -- never call the original.
static const uintptr_t kImageSigVerifyRVA = 0x6671BA0;

// Cheat/integrity reporting -- why a sideloaded build quits on its own.
//
// The client shuts itself down ~0.2s after the name-server response with no exception and
// no error line: a graceful Photon disconnect, then it kills its own process. (The
// SpeedHackDetector NullReferenceException in logcat is over a second *later*, on the way
// out -- teardown noise, not the cause.)
//
// scripts/xref.py traced it -- dump.cs has RVAs but no cross-references, and IL2CPP is
// AOT-compiled, so scanning .text for branches to an address gives real xrefs. The path is
//   IBPKDJLFBHM.FNODNAHADDD(reason, message, code)   <- the report
//     -> SessionManager.FatalApplicationQuit(int, string)
//       -> TryApplicationQuit(int) -> Action.Invoke -> Application.Quit(int)
// and the device confirmed every step of it by return address.
//
// IBPKDJLFBHM is the PlayerReporting client ("api/PlayerReporting/", "api/playerwarnings").
// Its reason parameter is an enum that the obfuscator left *readable*, which is what makes
// this tractable: Obscured, Time, Inject, GiftCount, Engine, UnknownDll, ImageSignature,
// AvatarHack, NetworkCertificate*, Autosave*, Photon_*, AppData_*, Config_*,
// Memory_Hash_Mismatch, Driver_Invalid_Signature. Hooking the report logs which one fired
// instead of leaving a silent quit to re-derive from scratch.
static const uintptr_t kCheatReportRVA = 0x6912F5C;

// Underneath it, the two quit funnels. FatalApplicationQuit carries a reason string that
// never otherwise reaches logcat.
static const uintptr_t kFatalQuitRVA = 0x367D328;   // FatalApplicationQuit(int, string)
static const uintptr_t kTryQuitIntRVA = 0x367D1D4;  // TryApplicationQuit(int)

// How the caller of a quit is identified, since it comes up every time this breaks:
// A64HookFunction redirects with LDR/BR and never touches x30, so at hook entry
// __builtin_return_address(0) is still the real caller's return address; subtract the module
// base and look the RVA up with scripts/xref.py --whois. UnityEngine.StackTraceUtility
// .ExtractStackTrace() is not an option -- it returns an empty string in this player, because
// managed stack traces are only materialised for logged exceptions.
//
// Do not hook UnityEngine.Application.Quit() (0x6A79F60) to do this. It is *8 bytes* --
// "mov w0, wzr; b Quit(int)" -- and A64HookFunction overwrites 20, which corrupts the
// function after it and kills the process during startup. Check a target's length against
// the next method's RVA before hooking anything small.

// ------------------------------------------------------------ il2cpp api ----

typedef void *(*il2cpp_object_get_class_t)(void *obj);
typedef void *(*il2cpp_class_get_method_from_name_t)(void *klass, const char *name, int argc);
typedef void *(*il2cpp_object_new_t)(void *klass);
typedef void *(*il2cpp_string_new_t)(const char *str);
typedef void *(*il2cpp_runtime_invoke_t)(void *method, void *obj, void **params, void **exc);
typedef void (*il2cpp_thread_attach_t)(void *domain);
typedef void *(*il2cpp_domain_get_t)();

static il2cpp_object_get_class_t il2cpp_object_get_class;
static il2cpp_class_get_method_from_name_t il2cpp_class_get_method_from_name;
static il2cpp_object_new_t il2cpp_object_new;
static il2cpp_string_new_t il2cpp_string_new;
static il2cpp_runtime_invoke_t il2cpp_runtime_invoke;
static il2cpp_thread_attach_t il2cpp_thread_attach;
static il2cpp_domain_get_t il2cpp_domain_get;

// Il2CppString: [klass][monitor][int32 length][char16 chars...]
static void il2cpp_str_to_utf8(void *s, char *out, size_t cap) {
    out[0] = '\0';
    if (!s || cap == 0) return;
    int32_t len = *(int32_t *)((char *)s + 0x10);
    if (len < 0) return;
    const uint16_t *chars = (const uint16_t *)((char *)s + 0x14);
    size_t i = 0;
    for (; i < (size_t)len && i + 1 < cap; i++)
        out[i] = chars[i] < 0x80 ? (char)chars[i] : '?';
    out[i] = '\0';
}

// --------------------------------------------------------------- logging ----

static bool url_is_noisy(const char *url) {
    if (g_log_noisy) return false;
    for (size_t i = 0; i < sizeof(kNoisyUrlParts) / sizeof(*kNoisyUrlParts); i++)
        if (strcasestr(url, kNoisyUrlParts[i])) return true;
    return false;
}

// Emit a long value across several logcat lines instead of letting it be cut off.
static void log_chunked(const char *prefix, const char *text) {
    size_t n = strlen(text);
    if (n <= kLogChunk) {
        LOGI("%s%s", prefix, text);
        return;
    }
    char buf[kLogChunk + 1];
    for (size_t off = 0, part = 1; off < n; off += kLogChunk, part++) {
        size_t take = n - off < kLogChunk ? n - off : kLogChunk;
        memcpy(buf, text + off, take);
        buf[take] = '\0';
        LOGI("%s[%zu] %s", prefix, part, buf);
    }
}

// No Content-Type -> treat as text, so we err toward showing the body.
static bool is_binary_content_type(const char *ct) {
    if (!ct || !*ct) return false;
    for (size_t i = 0; i < sizeof(kTextContentTypes) / sizeof(*kTextContentTypes); i++)
        if (strcasestr(ct, kTextContentTypes[i])) return false;
    return true;
}

// Content sniff, because Content-Type isn't reliably set at SendRequest time (multipart
// bodies set it lazily and still embed raw image bytes). A NUL, or >10% control bytes in
// the first chunk, means binary.
static bool looks_binary(const unsigned char *d, size_t n) {
    if (n == 0) return false;
    size_t sample = n < 4096 ? n : 4096, nontext = 0;
    for (size_t i = 0; i < sample; i++) {
        unsigned char b = d[i];
        if (b == 0) return true;
        if (b < 0x20 && b != 0x09 && b != 0x0A && b != 0x0D) nontext++;
    }
    return nontext * 100 / sample > 10;
}

// Render a body into out. Text is copied as-is; binary is shown as printable characters
// with \xNN escapes, so multipart framing and part headers stay readable. Truncated to the
// configured maximum, with the dropped amount noted.
static void format_body(const unsigned char *d, size_t n, const char *ct, char *out,
                        size_t cap) {
    if (!d || n == 0) { snprintf(out, cap, "<empty>"); return; }

    size_t limit = (size_t)g_body_max;
    if (limit > cap - 64) limit = cap - 64;

    if (!is_binary_content_type(ct) && !looks_binary(d, n)) {
        size_t take = n < limit ? n : limit;
        memcpy(out, d, take);
        out[take] = '\0';
        if (take < n)
            snprintf(out + take, cap - take, "... <truncated %zu bytes>", n - take);
        return;
    }

    int w = snprintf(out, cap, "<binary %zu bytes> ", n);
    size_t o = (size_t)(w < 0 ? 0 : w), i = 0;
    for (; i < n && o + 4 < limit; i++) {
        unsigned char b = d[i];
        if (b == 0x09 || b == 0x0A || b == 0x0D || (b >= 0x20 && b < 0x7F))
            out[o++] = (char)b;
        else
            o += (size_t)snprintf(out + o, cap - o, "\\x%02x", b);
    }
    out[o] = '\0';
    if (i < n) snprintf(out + o, cap - o, "... <truncated %zu bytes>", n - i);
}

// Call a 0-arg method returning byte[] and hand back the array plus its length.
static const unsigned char *invoke_bytes(void *obj, const char *methodName, size_t *outLen) {
    *outLen = 0;
    if (!obj) return nullptr;
    void *cls = il2cpp_object_get_class(obj);
    if (!cls) return nullptr;
    void *m = il2cpp_class_get_method_from_name(cls, methodName, 0);
    if (!m) return nullptr;
    void *exc = nullptr;
    void *arr = il2cpp_runtime_invoke(m, obj, nullptr, &exc);
    if (!arr || exc) return nullptr;
    *outLen = (size_t) * (uint64_t *)((char *)arr + kArrayLengthOff);
    return (const unsigned char *)((char *)arr + kArrayDataOff);
}

// GetFirstHeaderValue(name) on a request or response.
static void invoke_header(void *obj, const char *name, char *out, size_t cap) {
    out[0] = '\0';
    if (!obj) return;
    void *cls = il2cpp_object_get_class(obj);
    if (!cls) return;
    void *m = il2cpp_class_get_method_from_name(cls, "GetFirstHeaderValue", 1);
    if (!m) return;
    void *arg = il2cpp_string_new(name);
    if (!arg) return;
    void *args[1] = {arg};
    void *exc = nullptr;
    void *s = il2cpp_runtime_invoke(m, obj, args, &exc);
    if (s && !exc) il2cpp_str_to_utf8(s, out, cap);
}

// ---------------------------------------------------------------- hooks -----

static void *(*orig_SendRequest)(void *request);

static void *hk_SendRequest(void *request) {
    if (!request) return orig_SendRequest(request);

    void *uri = *(void **)((char *)request + kUriFieldOffset);
    if (!uri) return orig_SendRequest(request);

    void *uri_class = il2cpp_object_get_class(uri);
    if (!uri_class) return orig_SendRequest(request);

    // Read the absolute URI so we can match the host and rebuild it.
    void *m_abs = il2cpp_class_get_method_from_name(uri_class, "get_AbsoluteUri", 0);
    if (!m_abs) return orig_SendRequest(request);

    void *exc = nullptr;
    void *s = il2cpp_runtime_invoke(m_abs, uri, nullptr, &exc);
    if (!s || exc) return orig_SendRequest(request);

    char url[2048];
    il2cpp_str_to_utf8(s, url, sizeof(url));

    // Log every outbound request so we can see the full traffic (which host/endpoint
    // returns what). MethodType is HTTPRequest.<MethodType>k__BackingField at 0x18.
    if (g_log_http && !url_is_noisy(url)) {
        int method = *(unsigned char *)((char *)request + 0x18);
        static const char *methods[] = {"GET", "HEAD", "POST", "PUT", "DELETE",
                                        "PATCH", "MERGE", "OPTIONS", "CONNECT"};
        const char *mname = (method >= 0 && method < 9) ? methods[method] : "?";
        LOGI("[http] %s %s", mname, url);

        if (g_debug_http) {
            size_t blen = 0;
            const unsigned char *body = invoke_bytes(request, "GetEntityBody", &blen);
            if (body && blen) {
                char ct[128];
                invoke_header(request, "content-type", ct, sizeof(ct));
                size_t cap = (size_t)g_body_max + 128;
                char *text = (char *)malloc(cap);
                if (text) {
                    format_body(body, blen, ct, text, cap);
                    log_chunked("[http]   body=", text);
                    free(text);
                }
            }
        }
    }

    // Match the host specifically ("//host/") so a path or query mentioning the
    // name server can't trigger a rewrite.
    char needle[128];
    snprintf(needle, sizeof(needle), "//%s", kOfficialNameServer);
    const char *hit = strstr(url, needle);
    const char *after = hit ? hit + strlen(needle) : nullptr;
    if (!hit || (*after != '\0' && *after != '/' && *after != ':' && *after != '?')) {
        return orig_SendRequest(request);
    }

    // Swap only the host, preserving scheme, path and query.
    char newurl[1024];
    size_t prefix = (size_t)(hit - url) + 2;  // keep "https://"
    if (prefix >= sizeof(newurl)) return orig_SendRequest(request);
    memcpy(newurl, url, prefix);
    newurl[prefix] = '\0';
    strncat(newurl, g_nameserver_host, sizeof(newurl) - strlen(newurl) - 1);
    strncat(newurl, after, sizeof(newurl) - strlen(newurl) - 1);

    void *new_str = il2cpp_string_new(newurl);
    void *new_uri = il2cpp_object_new(uri_class);
    void *ctor = il2cpp_class_get_method_from_name(uri_class, ".ctor", 1);
    if (!new_str || !new_uri || !ctor) {
        LOGE("swap failed: str=%p uri=%p ctor=%p", new_str, new_uri, ctor);
        return orig_SendRequest(request);
    }

    void *args[1] = {new_str};
    exc = nullptr;
    il2cpp_runtime_invoke(ctor, new_uri, args, &exc);
    if (exc) {
        LOGE("Uri ctor threw for %s", newurl);
        return orig_SendRequest(request);
    }

    *(void **)((char *)request + kUriFieldOffset) = new_uri;
    LOGI("intercepted %s -> %s", url, newurl);

    return orig_SendRequest(request);
}

// PlatformSettings.get_AppID / get_MobileAppID -- static il2cpp getters. Their only
// argument is the hidden MethodInfo*, which we ignore. Return a fresh managed string
// of our app id each call (avoids caching a pointer the GC could move/collect).
static void *hk_get_AppID(void *method) {
    (void)method;
    static int logged = 0;
    if (logged < 4) {
        logged++;
        LOGI("get_AppID -> %s", g_oculus_appid);
    }
    return il2cpp_string_new(g_oculus_appid);
}

// Entitlement check. ovr_Message_GetType(msg) says which platform message this is and
// ovr_Message_IsError(msg) whether it failed; we only ever downgrade an error on the
// entitlement reply. Everything else -- including anything identity-related -- keeps its
// real result. See kEntitlementGetIsViewerEntitled.
typedef bool (*ovr_Message_IsError_t)(void *message);
typedef unsigned int (*ovr_Message_GetType_t)(void *message);

static ovr_Message_IsError_t orig_ovr_IsError;
static ovr_Message_GetType_t ovr_GetType;

static bool hk_ovr_IsError(void *message) {
    bool real = orig_ovr_IsError(message);
    if (!real || !ovr_GetType) return real;
    unsigned int type = ovr_GetType(message);
    if (type == (unsigned int)kEntitlementGetIsViewerEntitled) {
        static int logged = 0;
        if (logged < 3) { logged++; LOGI("entitlement check: forcing IsError -> false"); }
        return false;
    }
    if (type == (unsigned int)kUserGetUserProof) {
        static int logged = 0;
        if (logged < 3) { logged++; LOGI("user-proof message: forcing IsError -> false"); }
        return false;
    }
    return real;
}

// ovr_Message_GetUserProof(msg) -> UserProof handle. On an error message the real call
// returns null; hand back a non-null sentinel so the client goes on to read the nonce,
// which the hook below supplies. The sentinel is never dereferenced by us.
static void *(*orig_ovr_Message_GetUserProof)(void *message);
static void *hk_ovr_Message_GetUserProof(void *message) {
    void *p = orig_ovr_Message_GetUserProof ? orig_ovr_Message_GetUserProof(message) : nullptr;
    return p ? p : (void *)0x1;
}

// ovr_UserProof_GetNonce(proof) -> const char*. A real proof is always passed through; only
// the sentinel above yields the placeholder. See kPlaceholderNonce.
static const char *(*orig_ovr_UserProof_GetNonce)(void *proof);
static const char *hk_ovr_UserProof_GetNonce(void *proof) {
    if (proof && proof != (void *)0x1 && orig_ovr_UserProof_GetNonce) {
        const char *n = orig_ovr_UserProof_GetNonce(proof);
        if (n && n[0]) return n;
    }
    static int logged = 0;
    if (logged < 2) { logged++; LOGI("user proof -> placeholder nonce (unverifiable)"); }
    return kPlaceholderNonce;
}

// ovr_GetLoggedInUserID() -> ulong. Only substitutes when the real call says 0 (no
// session); a genuine id is always passed through. See kNoPlatformUserId.
static unsigned long long (*orig_ovr_GetLoggedInUserID)();
static unsigned long long hk_ovr_GetLoggedInUserID() {
    unsigned long long real = orig_ovr_GetLoggedInUserID ? orig_ovr_GetLoggedInUserID() : 0;
    if (real) return real;
    static int logged = 0;
    if (logged < 2) {
        logged++;
        LOGI("no platform session: user id 0 -> %llu (falls through to credential login)",
             kNoPlatformUserId);
    }
    return kNoPlatformUserId;
}

// ovr_User_GetID(user) -> ulong. Same substitution for the message-delivered user object.
static unsigned long long (*orig_ovr_User_GetID)(void *user);
static unsigned long long hk_ovr_User_GetID(void *user) {
    unsigned long long real = orig_ovr_User_GetID ? orig_ovr_User_GetID(user) : 0;
    return real ? real : kNoPlatformUserId;
}

// Read an il2cpp object's string-returning nullary method into a utf8 buffer.
static void invoke_string_to_utf8(void *obj, const char *methodName, char *out, size_t cap) {
    out[0] = '\0';
    if (!obj) return;
    void *cls = il2cpp_object_get_class(obj);
    if (!cls) return;
    void *m = il2cpp_class_get_method_from_name(cls, methodName, 0);
    if (!m) return;
    void *exc = nullptr;
    void *s = il2cpp_runtime_invoke(m, obj, nullptr, &exc);
    if (s && !exc) il2cpp_str_to_utf8(s, out, cap);
}

// HTTPRequest.CallCallback(this, MethodInfo*) -- log the completed request's outcome.
static void (*orig_CallCallback)(void *thiz, void *method);
static void hk_CallCallback(void *thiz, void *method) {
    if (!thiz || !g_log_http) {
        orig_CallCallback(thiz, method);
        return;
    }

    char url[2048];
    invoke_string_to_utf8(*(void **)((char *)thiz + kUriFieldOffset), "get_AbsoluteUri", url,
                          sizeof(url));
    if (url_is_noisy(url)) {
        orig_CallCallback(thiz, method);
        return;
    }

    int state = *(int *)((char *)thiz + kReqStateOffset);
    void *resp = *(void **)((char *)thiz + kReqResponseOffset);
    if (!resp) {
        // State 3=Finished, others = Error/Aborted/TimedOut/ConnectionTimedOut.
        // The Exception field is the only thing that says *why* -- without it a DNS
        // failure, a refused connect and a TLS verify error all look identical here,
        // and the TLS one is the whole reason the UnityTls hook below exists.
        // ToString() rather than get_Message so the exception type comes along.
        void *ex = *(void **)((char *)thiz + kReqExceptionOffset);
        if (ex) {
            char msg[900];
            invoke_string_to_utf8(ex, "ToString", msg, sizeof(msg));
            LOGI("[http<-] NO-RESPONSE state=%d %s | %s", state, url, msg);
        } else {
            LOGI("[http<-] NO-RESPONSE state=%d %s | (no exception)", state, url);
        }
    } else {
        int status = *(int *)((char *)resp + kRespStatusCodeOffset);
        LOGI("[http<-] %d %s", status, url);

        // A non-2xx body is always worth seeing (it's how a Cloudflare challenge page is
        // told apart from the app's own JSON); with Debug on, every body is.
        bool wantBody = g_debug_http || status < 200 || status >= 300;
        if (wantBody) {
            size_t blen = 0;
            const unsigned char *data = invoke_bytes(resp, "get_Data", &blen);
            char ct[128];
            invoke_header(resp, "content-type", ct, sizeof(ct));
            size_t cap = (size_t)g_body_max + 128;
            char *text = (char *)malloc(cap);
            if (text) {
                format_body(data, blen, ct, text, cap);
                log_chunked("[http<-]   body=", text);
                free(text);
            }
        }
    }
    orig_CallCallback(thiz, method);
}

// UnityTlsContext.VerifyCallback(this, chain{ulong}, errorState*, MethodInfo*) ->
// unitytls_x509verify_result. Let the original run (it walks the chain and may populate
// errorState), then force a clean result so the native handshake proceeds regardless of
// which CA signed the leaf. errorState->code is cleared too, since ProcessHandshake feeds
// it into CheckAndThrow afterwards.
static uint32_t (*orig_UnityTlsVerify)(void *thiz, uint64_t chain, void *errorState,
                                       void *method);
static uint32_t hk_UnityTlsVerify(void *thiz, uint64_t chain, void *errorState,
                                  void *method) {
    uint32_t r = orig_UnityTlsVerify(thiz, chain, errorState, method);
    if (r != kUnityTlsVerifySuccess) {
        static int logged = 0;
        if (logged < 3) { logged++; LOGI("unitytls verify: forcing 0x%x -> SUCCESS", r); }
        if (errorState)
            *(uint32_t *)((char *)errorState + kErrorStateCodeOff) = kUnityTlsErrSuccess;
    }
    return kUnityTlsVerifySuccess;
}

// <obfuscated>(this, MethodInfo*) -> Photon.Realtime.AppSettings. Postfix: overwrite the
// app ids / server on the returned object (matches PC PhotonPatches).
static void *(*orig_PhotonAppSettings)(void *thiz, void *method);
static void *hk_PhotonAppSettings(void *thiz, void *method) {
    void *s = orig_PhotonAppSettings(thiz, method);
    if (s) {
        // An unset id leaves the game's own value in place rather than blanking it.
        if (g_photon_realtime[0])
            *(void **)((char *)s + kAppIdRealtimeOff) = il2cpp_string_new(g_photon_realtime);
        if (g_photon_chat[0])
            *(void **)((char *)s + kAppIdChatOff) = il2cpp_string_new(g_photon_chat);
        if (g_photon_voice[0])
            *(void **)((char *)s + kAppIdVoiceOff) = il2cpp_string_new(g_photon_voice);
        *(unsigned char *)((char *)s + kUseNameServerOff) = 1;
        *(void **)((char *)s + kFixedRegionOff) = il2cpp_string_new("us");
        *(int *)((char *)s + kProtocolOff) = 0;  // ConnectionProtocol.Udp
        if (g_photon_server[0]) {
            *(void **)((char *)s + kServerOff) = il2cpp_string_new(g_photon_server);
            *(int *)((char *)s + kPortOff) = g_photon_port ? g_photon_port : 4533;
        }
        static int logged = 0;
        if (logged < 2) {
            logged++;
            LOGI("photon appsettings: RT=%s Voice=%s Chat=%s server=%s port=%d",
                 g_photon_realtime[0] ? g_photon_realtime : "(unset)",
                 g_photon_voice[0] ? g_photon_voice : "(unset)",
                 g_photon_chat[0] ? g_photon_chat : "(unset)",
                 g_photon_server[0] ? g_photon_server : "(cloud)", g_photon_port);
            if (!g_photon_realtime[0])
                LOGE("photon app ids are not configured -- set them in recflare.cfg, or "
                     "multiplayer will try Rec Room's own (dead) Photon apps");
        }
    }
    return s;
}

static uintptr_t g_il2cpp_base;

static void log_call_site(const char *what, void *ret) {
    uintptr_t a = (uintptr_t)ret;
    if (g_il2cpp_base && a > g_il2cpp_base)
        LOGI("[exit] %s <- libil2cpp rva 0x%lx", what, (unsigned long)(a - g_il2cpp_base));
    else
        LOGI("[exit] %s <- %p (outside libil2cpp)", what, ret);
}

// EKAKCHPEMEJ.KNDLCMMMHAK(HTTPRequest, X509Certificate, X509Chain, MethodInfo*) -> bool.
// Accept unconditionally. See kCertPinVerifyRVA.
static bool hk_CertPinVerify(void *request, void *cert, void *chain, void *method) {
    (void)request;
    (void)cert;
    (void)chain;
    (void)method;
    static int logged = 0;
    if (logged < 3) {
        logged++;
        LOGI("cert pinning: accepting chain");
    }
    return true;
}

// GDHOAGNFOBD.IMKOEDHDCIB(byte[] data, byte[] sig, MethodInfo*) -> bool. See
// kImageSigVerifyRVA.
static bool hk_ImageSigVerify(void *data, void *sig, void *method) {
    (void)data;
    (void)sig;
    (void)method;
    static int logged = 0;
    if (logged < 3) {
        logged++;
        LOGI("image signature: accepting");
    }
    return true;
}

// IBPKDJLFBHM.MCFHHMMIEHP -- the detection reason, straight from the dump.
static const char *cheat_reason_name(int r) {
    switch (r) {
        case 0:   return "Obscured";
        case 1:   return "Time";
        case 2:   return "Inject";
        case 3:   return "GiftCount";
        case 4:   return "Engine";
        case 5:   return "UnknownDll";
        case 6:   return "ImageSignature";
        case 7:   return "AvatarHack";
        case 102: return "NetworkCertificateMissing";
        case 103: return "NetworkCertificateMismatch";
        case 150: return "AutosaveChecksumMismatch";
        case 151: return "AutosaveSubRoomIdMismatch";
        case 152: return "AutosaveChecksumException";
        case 200: return "Photon_MissingHash";
        case 201: return "Photon_CorruptHash";
        case 203: return "Photon_DifferentHash";
        case 300: return "AppData_Runtime_LengthMismatch";
        case 301: return "AppData_Runtime_LastWriteTimeMismatch";
        case 302: return "AppData_Runtime_FileModified";
        case 310: return "AppData_Boot_InvalidSignature";
        case 311: return "AppData_Boot_UnableToVerifySignatures";
        case 320: return "Config_MissingHash";
        case 321: return "Config_DifferentHash";
        case 400: return "Photon_InstantiateTool";
        case 500: return "Memory_Hash_Mismatch";
        case 600: return "Driver_Invalid_Signature";
        default:  return "?";
    }
}

// IBPKDJLFBHM.FNODNAHADDD(reason, string message, Nullable<int> code, MethodInfo*).
// Nullable<int> is 8 bytes so it rides in one register; the return is a promise we pass
// straight through. See kCheatReportRVA.
static void *(*orig_CheatReport)(int reason, void *msg, uint64_t code, void *method);
static void *hk_CheatReport(int reason, void *msg, uint64_t code, void *method) {
    char text[512];
    il2cpp_str_to_utf8(msg, text, sizeof(text));
    LOGI("[anticheat] report reason=%d (%s) msg=\"%s\"", reason, cheat_reason_name(reason), text);
    log_call_site("  ...reported by", __builtin_return_address(0));
    return orig_CheatReport(reason, msg, code, method);
}

static void (*orig_FatalQuit)(int code, void *reason, void *method);
static void hk_FatalQuit(int code, void *reason, void *method) {
    char msg[512];
    il2cpp_str_to_utf8(reason, msg, sizeof(msg));
    LOGI("[exit] FatalApplicationQuit(%d, \"%s\")", code, msg);
    log_call_site("  ...called from", __builtin_return_address(0));
    orig_FatalQuit(code, reason, method);
}

// TryApplicationQuit() (no args) tail-calls this one, so x30 still points at the original
// caller either way.
static void (*orig_TryQuitInt)(int code, void *method);
static void hk_TryQuitInt(int code, void *method) {
    LOGI("[exit] TryApplicationQuit(%d)", code);
    log_call_site("  ...called from", __builtin_return_address(0));
    orig_TryQuitInt(code, method);
}

// Accepts the BepInEx spellings ("true"/"false") plus 1/0, yes/no, on/off.
static bool cfg_bool(const char *v, bool dflt) {
    if (!v || !*v) return dflt;
    if (!strcasecmp(v, "true") || !strcasecmp(v, "1") || !strcasecmp(v, "yes") ||
        !strcasecmp(v, "on"))
        return true;
    if (!strcasecmp(v, "false") || !strcasecmp(v, "0") || !strcasecmp(v, "no") ||
        !strcasecmp(v, "off"))
        return false;
    return dflt;
}

static void str_trim(char *s) {
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

// Read overrides from /sdcard/Android/data/<pkg>/files/recflare.cfg. Format is the
// BepInEx-style "Key = Value" (so the PC config's keys work verbatim); '#' comments
// and section headers are ignored. Missing file -> compiled-in defaults are used.
static void load_config() {
    char path[256];
    snprintf(path, sizeof(path),
             "/sdcard/Android/data/%s/files/recflare.cfg", RF_PACKAGE);
    FILE *f = fopen(path, "r");
    if (!f) {
        LOGI("no config at %s -- using built-in defaults", path);
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line, *val = eq + 1;
        str_trim(key);
        str_trim(val);
        if (!strcasecmp(key, "RecNet NameServer Host") && *val) {
            // Accept a bare host or a full URL; the hook rewrites just the host.
            const char *scheme = strstr(val, "://");
            char *host = scheme ? (char *)scheme + 3 : val;
            char *slash = strchr(host, '/');
            if (slash) *slash = '\0';
            strncpy(g_nameserver_host, host, sizeof(g_nameserver_host) - 1);
        }
        else if (!strcasecmp(key, "Oculus App Id")) {
            // Empty value is meaningful: it disables the app-id override.
            g_oculus_appid[0] = '\0';
            strncpy(g_oculus_appid, val, sizeof(g_oculus_appid) - 1);
        }
        else if (!strcasecmp(key, "App Id Realtime") && *val)
            strncpy(g_photon_realtime, val, sizeof(g_photon_realtime) - 1);
        else if (!strcasecmp(key, "App Id Voice") && *val)
            strncpy(g_photon_voice, val, sizeof(g_photon_voice) - 1);
        else if (!strcasecmp(key, "App Id Chat") && *val)
            strncpy(g_photon_chat, val, sizeof(g_photon_chat) - 1);
        else if (!strcasecmp(key, "Photon NameServer"))
            strncpy(g_photon_server, val, sizeof(g_photon_server) - 1);
        else if (!strcasecmp(key, "Photon NameServer Port"))
            g_photon_port = atoi(val);
        else if (!strcasecmp(key, "Log HTTP"))
            g_log_http = cfg_bool(val, g_log_http);
        else if (!strcasecmp(key, "Debug"))
            g_debug_http = cfg_bool(val, g_debug_http);
        else if (!strcasecmp(key, "Log HTTP Body Max") && *val)
            g_body_max = atoi(val);
        else if (!strcasecmp(key, "Log Noisy Endpoints"))
            g_log_noisy = cfg_bool(val, g_log_noisy);
    }
    fclose(f);
    LOGI("config loaded from %s", path);
    LOGI("http logging: enabled=%d bodies=%d max=%d noisy=%d", g_log_http, g_debug_http,
         g_body_max, g_log_noisy);
}

// ----------------------------------------------------------------- init -----

static uintptr_t module_base(const char *name) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uintptr_t base = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, name)) {
            base = (uintptr_t)strtoull(line, nullptr, 16);
            break;  // first mapping is the ELF header
        }
    }
    fclose(f);
    return base;
}

static bool resolve_il2cpp(void *h) {
#define SYM(n)                                                     \
    n = (n##_t)dlsym(h, #n);                                       \
    if (!n) {                                                      \
        LOGE("dlsym(" #n ") failed: %s", dlerror());               \
        return false;                                              \
    }
    SYM(il2cpp_object_get_class)
    SYM(il2cpp_class_get_method_from_name)
    SYM(il2cpp_object_new)
    SYM(il2cpp_string_new)
    SYM(il2cpp_runtime_invoke)
    SYM(il2cpp_thread_attach)
    SYM(il2cpp_domain_get)
#undef SYM
    return true;
}

static void *init_thread(void *) {
    void *h = nullptr;
    for (int i = 0; i < 600; i++) {  // up to ~60s
        h = dlopen("libil2cpp.so", RTLD_NOLOAD | RTLD_NOW);
        if (h) break;
        usleep(100 * 1000);
    }
    if (!h) {
        LOGE("libil2cpp.so never appeared; aborting");
        return nullptr;
    }

    uintptr_t base = module_base("libil2cpp.so");
    if (!base) {
        LOGE("could not find libil2cpp.so base");
        return nullptr;
    }
    LOGI("libil2cpp.so @ %p", (void *)base);
    g_il2cpp_base = base;  // so log_call_site can report RVAs

    if (!resolve_il2cpp(h)) return nullptr;

    // Load config first so the values below (and the startup logs) reflect overrides.
    load_config();

    void *target = (void *)(base + kSendRequestRVA);
    A64HookFunction(target, (void *)hk_SendRequest, (void **)&orig_SendRequest);
    if (!orig_SendRequest) {
        LOGE("A64HookFunction failed for SendRequest @ %p", target);
        return nullptr;
    }
    LOGI("hooked SendRequest @ %p (rva 0x%lx), orig=%p", target,
         (unsigned long)kSendRequestRVA, (void *)orig_SendRequest);
    LOGI("redirect armed: %s -> %s", kOfficialNameServer, g_nameserver_host);

    // Oculus app id swap -- both getters return our id. Skipped when the config
    // clears the id, so the client keeps its own.
    if (g_oculus_appid[0]) {
        void *getAppId = (void *)(base + kGetAppIDRVA);
        void *getMobileAppId = (void *)(base + kGetMobileAppIDRVA);
        void *dummy = nullptr;
        A64HookFunction(getAppId, (void *)hk_get_AppID, &dummy);
        A64HookFunction(getMobileAppId, (void *)hk_get_AppID, &dummy);
        LOGI("oculus app id override armed: %s", g_oculus_appid);
    } else {
        // The client keeps its own (Rec Room's) app id, which nobody is entitled to any
        // more -- so the entitlement bypass at the end of this function gets armed too.
        LOGI("oculus app id override disabled (empty config)");
    }

    void *cb = (void *)(base + kCallCallbackRVA);
    A64HookFunction(cb, (void *)hk_CallCallback, (void **)&orig_CallCallback);
    if (orig_CallCallback)
        LOGI("response logging armed @ CallCallback %p", cb);

    void *photon = (void *)(base + kPhotonAppSettingsRVA);
    A64HookFunction(photon, (void *)hk_PhotonAppSettings, (void **)&orig_PhotonAppSettings);
    if (orig_PhotonAppSettings)
        LOGI("photon appsettings hook armed @ %p (rva 0x%lx)", photon,
             (unsigned long)kPhotonAppSettingsRVA);
    else
        LOGE("A64HookFunction failed for photon appsettings @ %p", photon);

    // Certificate-validation bypass on the UnityTLS stack (replaces the BouncyCastle
    // NotifyServerCertificate stub, whose target 2168575 removed). See kUnityTlsVerifyRVA.
    void *tlsv = (void *)(base + kUnityTlsVerifyRVA);
    A64HookFunction(tlsv, (void *)hk_UnityTlsVerify, (void **)&orig_UnityTlsVerify);
    if (orig_UnityTlsVerify)
        LOGI("unitytls cert-validation bypass armed @ %p (rva 0x%lx)", tlsv,
             (unsigned long)kUnityTlsVerifyRVA);
    else
        LOGE("A64HookFunction failed for UnityTls VerifyCallback @ %p", tlsv);

    // Certificate pinning -- replace-only, so no mismatch report is ever built.
    void *pin = (void *)(base + kCertPinVerifyRVA);
    void *dummy2 = nullptr;
    A64HookFunction(pin, (void *)hk_CertPinVerify, &dummy2);
    LOGI("cert-pinning bypass armed @ %p (rva 0x%lx)", pin,
         (unsigned long)kCertPinVerifyRVA);

    // Image signature verification -- replace-only, so unsigned images load.
    void *imgsig = (void *)(base + kImageSigVerifyRVA);
    void *dummy3 = nullptr;
    A64HookFunction(imgsig, (void *)hk_ImageSigVerify, &dummy3);
    LOGI("image-signing bypass armed @ %p (rva 0x%lx)", imgsig,
         (unsigned long)kImageSigVerifyRVA);

    // Anti-cheat report -- names the detection that quits us. See kCheatReportRVA.
    void *rep = (void *)(base + kCheatReportRVA);
    A64HookFunction(rep, (void *)hk_CheatReport, (void **)&orig_CheatReport);
    if (orig_CheatReport)
        LOGI("anticheat report tracing armed @ %p (rva 0x%lx)", rep,
             (unsigned long)kCheatReportRVA);
    else
        LOGE("A64HookFunction failed for anticheat report @ %p", rep);

    // Name any *other* quit rather than leaving a silent shutdown to re-diagnose.
    void *fq = (void *)(base + kFatalQuitRVA);
    A64HookFunction(fq, (void *)hk_FatalQuit, (void **)&orig_FatalQuit);
    void *tq = (void *)(base + kTryQuitIntRVA);
    A64HookFunction(tq, (void *)hk_TryQuitInt, (void **)&orig_TryQuitInt);
    if (orig_FatalQuit && orig_TryQuitInt)
        LOGI("quit tracing armed (fatal=%p try=%p)", fq, tq);
    else
        LOGE("A64HookFunction failed for quit tracing (fatal=%p try=%p)", fq, tq);

    // Entitlement check -- only when no app id is configured. With one set, the platform
    // is initialised against the operator's own registered app and the check is expected
    // to pass for real, so leave it alone. See kEntitlementGetIsViewerEntitled.
    //
    // Deliberately last: libovrplatformloader.so is loaded by the game itself, so this
    // polls, and every il2cpp hook above must be armed before we block on that.
    if (g_oculus_appid[0]) {
        LOGI("entitlement bypass not armed (app id is configured; real check applies)");
        return nullptr;
    }
    void *ovr = nullptr;
    for (int i = 0; i < 600; i++) {  // up to ~60s
        ovr = dlopen("libovrplatformloader.so", RTLD_NOLOAD | RTLD_NOW);
        if (ovr) break;
        usleep(100 * 1000);
    }
    if (!ovr) {
        LOGE("libovrplatformloader.so never appeared; entitlement not bypassed");
        return nullptr;
    }
    ovr_GetType = (ovr_Message_GetType_t)dlsym(ovr, "ovr_Message_GetType");
    void *isErr = dlsym(ovr, "ovr_Message_IsError");
    if (!ovr_GetType || !isErr) {
        LOGE("ovr symbols missing: GetType=%p IsError=%p", (void *)ovr_GetType, isErr);
        return nullptr;
    }
    A64HookFunction(isErr, (void *)hk_ovr_IsError, (void **)&orig_ovr_IsError);
    if (orig_ovr_IsError)
        LOGI("entitlement bypass armed @ ovr_Message_IsError %p (no app id configured)", isErr);
    else
        LOGE("A64HookFunction failed for ovr_Message_IsError @ %p", isErr);

    // Placeholder user id, so a missing session lands on the credential login instead of
    // the "Connecting to server..." hang. See kNoPlatformUserId.
    void *getLoggedIn = dlsym(ovr, "ovr_GetLoggedInUserID");
    if (getLoggedIn) {
        A64HookFunction(getLoggedIn, (void *)hk_ovr_GetLoggedInUserID,
                        (void **)&orig_ovr_GetLoggedInUserID);
        LOGI("placeholder user id armed @ ovr_GetLoggedInUserID %p -> %llu", getLoggedIn,
             kNoPlatformUserId);
    } else {
        LOGE("ovr_GetLoggedInUserID not found");
    }
    void *getUserId = dlsym(ovr, "ovr_User_GetID");
    if (getUserId) {
        A64HookFunction(getUserId, (void *)hk_ovr_User_GetID, (void **)&orig_ovr_User_GetID);
        LOGI("placeholder user id armed @ ovr_User_GetID %p", getUserId);
    }

    // Placeholder user proof, so "Failed to get Oculus Login" doesn't block the login flow
    // before the credential screen is reachable. See kPlaceholderNonce.
    void *msgProof = dlsym(ovr, "ovr_Message_GetUserProof");
    if (msgProof) {
        A64HookFunction(msgProof, (void *)hk_ovr_Message_GetUserProof,
                        (void **)&orig_ovr_Message_GetUserProof);
        LOGI("user-proof handle override armed @ %p", msgProof);
    }
    void *getNonce = dlsym(ovr, "ovr_UserProof_GetNonce");
    if (getNonce) {
        A64HookFunction(getNonce, (void *)hk_ovr_UserProof_GetNonce,
                        (void **)&orig_ovr_UserProof_GetNonce);
        LOGI("user-proof nonce override armed @ %p -> %s", getNonce, kPlaceholderNonce);
    }

    return nullptr;
}

__attribute__((constructor)) static void on_load() {
    LOGI("RECFLARE QUEST HOOKS loaded (build " __DATE__ " " __TIME__ ")");
    pthread_t t;
    pthread_create(&t, nullptr, init_thread, nullptr);
    pthread_detach(t);
}
