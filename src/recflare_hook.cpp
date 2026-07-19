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

// Log every BestHTTP request URL (method + absolute URI) to logcat under RECFLARE.
static const bool kLogAllRequests = true;

// Photon settings, overridable at runtime from a config file (see load_config).
// GPFPFDBGCEK.AMOHMPKKGHL() builds Photon.Realtime.AppSettings; we postfix it to
// inject these, mirroring the PC plugin's PhotonPatches.
static const uintptr_t kAMOHMPKKGHLRVA = 0x34D6828;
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
#ifndef RF_OCULUS_APPID
#  define RF_OCULUS_APPID "1232175103309633"
#endif
#ifndef RF_PHOTON_REALTIME
#  define RF_PHOTON_REALTIME "8f322bdb-2b1f-4c27-a232-01436f43d14e"
#endif
#ifndef RF_PHOTON_VOICE
#  define RF_PHOTON_VOICE "6b4682e1-a1a9-4e04-b44a-6db0049a4df3"
#endif
#ifndef RF_PHOTON_CHAT
#  define RF_PHOTON_CHAT "55fae86e-0459-4f97-bf6c-39c9341da6ef"
#endif
#ifndef RF_PHOTON_SERVER
#  define RF_PHOTON_SERVER ""   // empty = Photon Cloud
#endif
#ifndef RF_PHOTON_PORT
#  define RF_PHOTON_PORT 0      // 0 = Photon default
#endif

static char g_nameserver_host[128] = RF_NAMESERVER_HOST;  // ns.rec.net -> this
static char g_oculus_appid[64]     = RF_OCULUS_APPID;
static char g_photon_realtime[64]  = RF_PHOTON_REALTIME;
static char g_photon_voice[64]     = RF_PHOTON_VOICE;
static char g_photon_chat[64]      = RF_PHOTON_CHAT;
static char g_photon_server[128]   = RF_PHOTON_SERVER;
static int  g_photon_port          = RF_PHOTON_PORT;

// HTTPRequest.CallCallback() fires when a request finishes (Response populated), so
// hooking it lets us log the response status + body -- revealing whether a 403 came
// from the origin, from Cloudflare (HTML challenge), or from no network at all.
static const uintptr_t kCallCallbackRVA = 0x6B5DFA0;
static const size_t kReqResponseOffset = 0x70;  // HTTPRequest.<Response>k__BackingField
static const size_t kReqStateOffset = 0xB4;     // HTTPRequest.<State>k__BackingField (int)

// RVA of BestHTTP.HTTPManager.SendRequest(HTTPRequest), from Il2CppDumper run
// against libil2cpp.so + the 29,773,852-byte global-metadata.dat.
static const uintptr_t kSendRequestRVA = 0x6B553D8;

// HTTPRequest.<Uri>k__BackingField
static const size_t kUriFieldOffset = 0x10;

// LegacyTlsAuthentication.NotifyServerCertificate(Certificate) -- disabling this
// (return without validating) is the PC plugin's TLS-pinning bypass, needed so the
// client accepts a custom server's certificate instead of aborting with
// user_canceled(90).
static const uintptr_t kNotifyServerCertRVA = 0x6D21564;

// Oculus entitlement bypass: ovr_Message_IsError / ovr_Message_GetType are exported
// from libovrplatformloader.so (no RVA needed). When the platform reports an error
// on the Entitlement_GetIsViewerEntitled message, we force "no error" so the client
// stops showing "You do not have permission to play this game".
static const int kEntitlementGetIsViewerEntitled = 409688241;
static const int kUserGetUserProof = 578880643;
// Fake nonce handed to the client when the real user-proof message is an error
// (no valid session). The server accepts it for the PoC.
static const char *kFakeNonce = "recflare-poc-nonce";

// Force a logged-in Oculus user id. ovr_GetLoggedInUserID (and ovr_User_GetID) are
// exported; when the platform has no real session they return 0, which makes the
// client fall back to the failing graph.oculus.com paths. Returning a fixed non-zero
// id makes the client believe a user is logged in and take the native path instead.
static const unsigned long long kFakeUserId = 1ULL;

// Oculus.Platform.PlatformSettings app id. Rec Room's original app id lives in the
// serialized ScriptableObject (in the OBB). We swap it for our own registered Oculus
// app so real platform auth works end-to-end (entitlement + a valid access token the
// server can validate). Both the desktop (get_AppID) and mobile (get_MobileAppID)
// getters are overridden.
// App id value is g_oculus_appid (configurable); these are the getter RVAs.
static const uintptr_t kGetAppIDRVA = 0xA2FB10C;
static const uintptr_t kGetMobileAppIDRVA = 0xA2FB0EC;

// SDK-accounts login stub. The client resolves the Oculus user by GET
// graph.oculus.com/me, deserialized into OculusPlatformManager.GraphApiMeResponse
// { ulong id }. Without a Meta-registered package the token is invalid (190), so we
// hook the response handler OculusPlatformManager.<>c.<LoadUser>b__60_9(HTTPResponse)
// and rewrite the incoming response to a success carrying a fake id -- letting login
// proceed past platform auth to RecNet auth (which the private server handles).
static const uintptr_t kLoadUserB60_9RVA = 0x3486DC8;
static const char *kFakeMeJson = "{\"id\":1234567890123456}";

// BestHTTP.HTTPResponse field offsets (from the dump).
static const size_t kRespStatusCodeOffset = 0x18;  // int <StatusCode>k__BackingField
static const size_t kRespDataAsTextOffset = 0x60;  // string dataAsText (cached)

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
    if (kLogAllRequests) {
        int method = *(unsigned char *)((char *)request + 0x18);
        static const char *methods[] = {"GET", "HEAD", "POST", "PUT", "DELETE",
                                        "PATCH", "MERGE", "OPTIONS", "CONNECT"};
        const char *mname = (method >= 0 && method < 9) ? methods[method] : "?";
        LOGI("[http] %s %s", mname, url);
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

// LegacyTlsAuthentication.NotifyServerCertificate(this, Certificate) -- stubbed to
// a no-op so the client skips server-cert validation (matches the PC Harmony
// Prefix that returns false). Signature is (instance, arg1) in il2cpp calling
// convention; we ignore both and return.
static void (*orig_NotifyServerCert)(void *thiz, void *cert);

static void hk_NotifyServerCert(void *thiz, void *cert) {
    // Intentionally do nothing: accept any certificate.
    (void)thiz;
    (void)cert;
}

// Entitlement bypass. ovr_Message_GetType(msg) tells us which platform message this
// is; ovr_Message_IsError(msg) reports whether it failed. We let every other message
// through untouched and only lie about the entitlement check.
typedef bool (*ovr_Message_IsError_t)(void *message);
typedef unsigned int (*ovr_Message_GetType_t)(void *message);

static ovr_Message_IsError_t orig_ovr_IsError;
static ovr_Message_GetType_t ovr_GetType;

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

// OculusPlatformManager.<>c.<LoadUser>b__60_9(this, HTTPResponse response, MethodInfo*)
// -- instance method; we forward all three args so the original's calling convention
// (which may read the MethodInfo in x2) is preserved.
static void *(*orig_b60_9)(void *thiz, void *response, void *method);

static void *hk_b60_9(void *thiz, void *response, void *method) {
    if (response) {
        *(int *)((char *)response + kRespStatusCodeOffset) = 200;
        void *json = il2cpp_string_new(kFakeMeJson);
        *(void **)((char *)response + kRespDataAsTextOffset) = json;
        static int logged = 0;
        if (logged < 2) {
            logged++;
            LOGI("SDK-accounts stub: forcing graph /me response -> %s", kFakeMeJson);
        }
    }
    return orig_b60_9(thiz, response, method);
}

// ovr_GetLoggedInUserID() -> ulong. Force non-zero so "GetLoggedInUser" succeeds.
static unsigned long long (*orig_ovr_GetLoggedInUserID)();
static unsigned long long hk_ovr_GetLoggedInUserID() {
    unsigned long long real = orig_ovr_GetLoggedInUserID ? orig_ovr_GetLoggedInUserID() : 0;
    if (real == 0) {
        static int logged = 0;
        if (logged < 2) { logged++; LOGI("ovr_GetLoggedInUserID: 0 -> %llu", kFakeUserId); }
        return kFakeUserId;
    }
    return real;
}

// ovr_User_GetID(user) -> ulong. Same idea for the message-delivered user object.
static unsigned long long (*orig_ovr_User_GetID)(void *user);
static unsigned long long hk_ovr_User_GetID(void *user) {
    unsigned long long real = orig_ovr_User_GetID ? orig_ovr_User_GetID(user) : 0;
    return real == 0 ? kFakeUserId : real;
}

static bool hk_ovr_IsError(void *message) {
    bool real = orig_ovr_IsError(message);
    if (real && ovr_GetType) {
        unsigned int type = ovr_GetType(message);
        if (type == (unsigned int)kEntitlementGetIsViewerEntitled) {
            LOGI("entitlement check: forcing IsError -> false");
            return false;
        }
        if (type == (unsigned int)kUserGetUserProof) {
            LOGI("user-proof message: forcing IsError -> false");
            return false;
        }
    }
    return real;
}

// ovr_Message_GetUserProof(msg) -> UserProof handle. On an error message the real
// call may return null; hand back a non-null dummy so the client proceeds to read
// the nonce (which our GetNonce hook supplies).
static void *(*orig_ovr_Message_GetUserProof)(void *message);
static void *hk_ovr_Message_GetUserProof(void *message) {
    void *p = orig_ovr_Message_GetUserProof ? orig_ovr_Message_GetUserProof(message) : nullptr;
    return p ? p : (void *)0x1;
}

// ovr_UserProof_GetNonce(proof) -> const char*. Return a fake nonce.
static const char *(*orig_ovr_UserProof_GetNonce)(void *proof);
static const char *hk_ovr_UserProof_GetNonce(void *proof) {
    if (proof && proof != (void *)0x1 && orig_ovr_UserProof_GetNonce) {
        const char *n = orig_ovr_UserProof_GetNonce(proof);
        if (n && n[0]) return n;
    }
    static int logged = 0;
    if (logged < 2) { logged++; LOGI("user-proof nonce -> %s", kFakeNonce); }
    return kFakeNonce;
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
    if (thiz && kLogAllRequests) {
        char url[2048];
        invoke_string_to_utf8(*(void **)((char *)thiz + kUriFieldOffset),
                              "get_AbsoluteUri", url, sizeof(url));
        int state = *(int *)((char *)thiz + kReqStateOffset);
        void *resp = *(void **)((char *)thiz + kReqResponseOffset);
        if (!resp) {
            // State 3=Finished, others = Error/Aborted/TimedOut/ConnectionTimedOut.
            LOGI("[http<-] NO-RESPONSE state=%d %s", state, url);
        } else {
            int status = *(int *)((char *)resp + kRespStatusCodeOffset);
            if (status < 200 || status >= 300) {
                char body[700];
                invoke_string_to_utf8(resp, "get_DataAsText", body, sizeof(body));
                LOGI("[http<-] %d %s | %s", status, url, body);
            } else {
                LOGI("[http<-] %d %s", status, url);
            }
        }
    }
    orig_CallCallback(thiz, method);
}

// GPFPFDBGCEK.AMOHMPKKGHL(this, MethodInfo*) -> Photon.Realtime.AppSettings. Postfix:
// overwrite the app ids / server on the returned object (matches PC PhotonPatches).
static void *(*orig_AMOHMPKKGHL)(void *thiz, void *method);
static void *hk_AMOHMPKKGHL(void *thiz, void *method) {
    void *s = orig_AMOHMPKKGHL(thiz, method);
    if (s) {
        *(void **)((char *)s + kAppIdRealtimeOff) = il2cpp_string_new(g_photon_realtime);
        *(void **)((char *)s + kAppIdChatOff) = il2cpp_string_new(g_photon_chat);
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
                 g_photon_realtime, g_photon_voice, g_photon_chat,
                 g_photon_server[0] ? g_photon_server : "(cloud)", g_photon_port);
        }
    }
    return s;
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
    }
    fclose(f);
    LOGI("config loaded from %s", path);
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
        LOGI("oculus app id override disabled (empty config)");
    }

    void *b609 = (void *)(base + kLoadUserB60_9RVA);
    A64HookFunction(b609, (void *)hk_b60_9, (void **)&orig_b60_9);
    if (!orig_b60_9)
        LOGE("A64HookFunction failed for LoadUser b__60_9 @ %p", b609);
    else
        LOGI("SDK-accounts login stub armed @ %p (rva 0x%lx)", b609,
             (unsigned long)kLoadUserB60_9RVA);

    void *cb = (void *)(base + kCallCallbackRVA);
    A64HookFunction(cb, (void *)hk_CallCallback, (void **)&orig_CallCallback);
    if (orig_CallCallback)
        LOGI("response logging armed @ CallCallback %p", cb);

    void *photon = (void *)(base + kAMOHMPKKGHLRVA);
    A64HookFunction(photon, (void *)hk_AMOHMPKKGHL, (void **)&orig_AMOHMPKKGHL);
    if (orig_AMOHMPKKGHL)
        LOGI("photon appsettings hook armed @ %p (rva 0x%lx)", photon,
             (unsigned long)kAMOHMPKKGHLRVA);
    else
        LOGE("A64HookFunction failed for AMOHMPKKGHL @ %p", photon);

    void *tls = (void *)(base + kNotifyServerCertRVA);
    A64HookFunction(tls, (void *)hk_NotifyServerCert, (void **)&orig_NotifyServerCert);
    if (!orig_NotifyServerCert)
        LOGE("A64HookFunction failed for NotifyServerCertificate @ %p", tls);
    else
        LOGI("TLS pinning disabled @ %p (rva 0x%lx)", tls,
             (unsigned long)kNotifyServerCertRVA);

    // Entitlement bypass -- hook the exported ovr symbols once the platform loader is up.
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
    if (!orig_ovr_IsError)
        LOGE("A64HookFunction failed for ovr_Message_IsError @ %p", isErr);
    else
        LOGI("entitlement bypass armed @ ovr_Message_IsError %p", isErr);

    void *getLoggedIn = dlsym(ovr, "ovr_GetLoggedInUserID");
    if (getLoggedIn) {
        A64HookFunction(getLoggedIn, (void *)hk_ovr_GetLoggedInUserID,
                        (void **)&orig_ovr_GetLoggedInUserID);
        LOGI("logged-in user id override armed @ %p -> %llu", getLoggedIn, kFakeUserId);
    } else {
        LOGE("ovr_GetLoggedInUserID not found");
    }
    void *getUserId = dlsym(ovr, "ovr_User_GetID");
    if (getUserId) {
        A64HookFunction(getUserId, (void *)hk_ovr_User_GetID, (void **)&orig_ovr_User_GetID);
        LOGI("ovr_User_GetID override armed @ %p", getUserId);
    }

    void *msgProof = dlsym(ovr, "ovr_Message_GetUserProof");
    if (msgProof) {
        A64HookFunction(msgProof, (void *)hk_ovr_Message_GetUserProof,
                        (void **)&orig_ovr_Message_GetUserProof);
        LOGI("ovr_Message_GetUserProof override armed @ %p", msgProof);
    }
    void *getNonce = dlsym(ovr, "ovr_UserProof_GetNonce");
    if (getNonce) {
        A64HookFunction(getNonce, (void *)hk_ovr_UserProof_GetNonce,
                        (void **)&orig_ovr_UserProof_GetNonce);
        LOGI("ovr_UserProof_GetNonce override armed @ %p -> %s", getNonce, kFakeNonce);
    }
    return nullptr;
}

__attribute__((constructor)) static void on_load() {
    LOGI("RECFLARE QUEST HOOKS loaded (build " __DATE__ " " __TIME__ ")");
    pthread_t t;
    pthread_create(&t, nullptr, init_thread, nullptr);
    pthread_detach(t);
}
