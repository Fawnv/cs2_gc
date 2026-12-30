#ifndef CSFORGE_NATIVE_MOD_API_H
#define CSFORGE_NATIVE_MOD_API_H

// CSForge native mod ABI v1.
//
// A native mod is a Windows x64 DLL in <data>/native_mods. When "native_mods" is enabled,
// the host loads DLLs trusted by the GitHub list or permitted by "allow_untrusted_native_mods".
// It looks up CsForgeNativeMod_GetApiV1 and, if present,
// validates the returned table before calling init and registering the mod. DLLs without
// the symbol keep the old behavior: they are loaded and left alone, with no lifecycle calls.
//
// This header is the complete C/C++ ABI contract. Keep it independent of cs2_gc headers.
// All callbacks use the C calling convention and must not let C++ exceptions cross the ABI
// boundary.

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define CSFORGE_NATIVE_CALL __cdecl
#define CSFORGE_NATIVE_MOD_EXPORT __declspec(dllexport)
#else
#define CSFORGE_NATIVE_CALL
#if defined(__GNUC__) || defined(__clang__)
#define CSFORGE_NATIVE_MOD_EXPORT __attribute__((visibility("default")))
#else
#define CSFORGE_NATIVE_MOD_EXPORT
#endif
#endif

#ifdef __cplusplus
#define CSFORGE_NATIVE_EXTERN_C extern "C"
#else
#define CSFORGE_NATIVE_EXTERN_C
#endif

#define CSFORGE_NATIVE_HOST_ABI_V1 1u
#define CSFORGE_NATIVE_MOD_ABI_V1 1u
#define CSFORGE_NATIVE_MOD_GET_API_V1 "CsForgeNativeMod_GetApiV1"

// Bridge limits in ABI v1. Method and params sizes do not include the terminating NUL.
// Result and error capacities include the terminating NUL.
#define CSFORGE_NATIVE_V1_METHOD_MAX 256u
#define CSFORGE_NATIVE_V1_PARAMS_MAX (1024u * 1024u)
#define CSFORGE_NATIVE_V1_RESULT_CAPACITY (1024u * 1024u)
#define CSFORGE_NATIVE_V1_ERROR_CAPACITY 4096u
#define CSFORGE_NATIVE_V1_QUEUE_CAPACITY 256u

typedef struct CsforgeNativeHostV1
{
    // sizeof(CsforgeNativeHostV1), CSFORGE_NATIVE_HOST_ABI_V1. The table is owned by the host
    // and stays valid for the lifetime of the mod.
    uint32_t struct_size;
    uint32_t abi_version;

    // Opaque host pointer passed back to every host callback. May be NULL.
    void *context;

    // Logs a UTF-8 message through the host log. The host copies the text during the call.
    // level is included in the log line and has no reserved values in ABI v1.
    void (CSFORGE_NATIVE_CALL *log)(void *context, uint32_t level, const char *message);

    // Returns the required buffer size in bytes, including the terminating NUL. If buffer is
    // non-NULL and capacity is non-zero, writes a NUL-terminated UTF-8 path truncated to fit.
    // Call with buffer == NULL and capacity == 0 to query the required size.
    // The path is the absolute data directory / game directory, without a trailing directory
    // separator (except for a drive root).
    size_t (CSFORGE_NATIVE_CALL *get_data_path)(void *context, char *buffer, size_t capacity);
    size_t (CSFORGE_NATIVE_CALL *get_game_path)(void *context, char *buffer, size_t capacity);
} CsforgeNativeHostV1;

typedef struct CsforgeNativeModV1
{
    // On entry to GetApiV1 the host sets struct_size to sizeof(CsforgeNativeModV1). The mod
    // may return a larger struct_size (v1 fields stay a prefix), but must not write past the
    // size the host supplied. The host requires struct_size >= sizeof(CsforgeNativeModV1).
    uint32_t struct_size;
    uint32_t abi_version; // CSFORGE_NATIVE_MOD_ABI_V1

    // Non-empty, NUL-terminated UTF-8 identifier with static lifetime. Used in host log lines.
    const char *id;

    // Opaque mod pointer passed back to init, tick, can_handle, on_bridge and shutdown.
    void *context;

    // Called once during host startup (NativeMods::Install), before Steam hooks are installed.
    // Return non-zero on success, 0 on failure. If init fails the host rejects the mod and
    // does not call shutdown or any other callback.
    int32_t (CSFORGE_NATIVE_CALL *init)(void *context, const CsforgeNativeHostV1 *host);

    // Called on the game thread from the Steam callback hook, once per host frame, after that
    // frame's queued bridge requests. Keep it short; it may run on client or dedicated server.
    void (CSFORGE_NATIVE_CALL *tick)(void *context);

    // Called on the ClientGC worker thread when a bridge request arrives. It must only inspect
    // the method name (no game/entity APIs and no blocking). Return non-zero to claim the method.
    // The event-bus fallback is used only when no native mod claims the method.
    int32_t (CSFORGE_NATIVE_CALL *can_handle)(void *context, const char *method);

    // Called on the game thread during tick for a request claimed by can_handle. If several
    // mods claim the method they are tried in load order until one returns non-zero.
    //   > 0 : handled; write a NUL-terminated JSON value to result_json and return 1 (or > 0)
    //   < 0 : handled with an error; write a NUL-terminated UTF-8 message to error (optional)
    //   == 0: not handled; the next claimant is tried, and the bridge fails if none handles it
    // Buffers are owned by the host and valid only for the duration of the call. Do not write
    // past result_capacity/error_capacity. JSON response is returned to JS as result.native.
    int32_t (CSFORGE_NATIVE_CALL *on_bridge)(void *context, uint64_t request_id,
        const char *method, const char *params_json,
        char *result_json, size_t result_capacity,
        char *error, size_t error_capacity);

    // Called once during normal host shutdown, after the game loop returns, for every mod whose
    // init succeeded. No tick, can_handle or on_bridge calls follow it. Not called on crash or
    // forced process termination.
    void (CSFORGE_NATIVE_CALL *shutdown)(void *context);
} CsforgeNativeModV1;

// Exported by the DLL:
//
//   CSFORGE_NATIVE_EXTERN_C CSFORGE_NATIVE_MOD_EXPORT int32_t CSFORGE_NATIVE_CALL
//   CsForgeNativeMod_GetApiV1(uint32_t host_abi, CsforgeNativeModV1 *mod_api);
//
// host_abi is CSFORGE_NATIVE_HOST_ABI_V1 and mod_api is zero-initialized except that the host
// has set mod_api->struct_size. The mod fills the table and returns non-zero, or returns 0 if
// it does not support this host ABI. A mod must not call host callbacks before init.
typedef int32_t (CSFORGE_NATIVE_CALL *CsforgeNativeModGetApiV1)(
    uint32_t host_abi, CsforgeNativeModV1 *mod_api);

#endif // CSFORGE_NATIVE_MOD_API_H
