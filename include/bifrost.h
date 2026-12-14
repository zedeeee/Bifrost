// Copyright (c) 2026 zedeeee
// SPDX-License-Identifier: Apache-2.0

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <objbase.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Required 8-byte ASCII signature ("BIFROST\0" little-endian) in BifrostTargetSpec.signature.
#define BIFROST_SPEC_SIGNATURE     0x0054534F52464942ULL

// Target singleton factory reference-counting semantics and pipe security policy.
// Use Bifrost_ProbeRefCountByPid() first if the target factory contract is unknown.
// Note: BIFROST_FLAG_NONE (0) is treated identically to BIFROST_FLAG_BORROWED_PTR.
// Both the caller thread and the target STA thread must already have COM initialized
// via CoInitializeEx (e.g. COINIT_APARTMENTTHREADED for STA threads).
#define BIFROST_FLAG_NONE          0x00000000u  // Equivalent to BIFROST_FLAG_BORROWED_PTR
#define BIFROST_FLAG_BORROWED_PTR  0x00000001u  // Factory returns borrowed pointer (do NOT Release pUnk)
#define BIFROST_FLAG_ADDREFED_PTR  0x00000002u  // Factory returns AddRef'd pointer (Release pUnk after QI)
#define BIFROST_FLAG_ALLOW_LOW_IL  0x00000004u  // Relax pipe mandatory label from Medium (ME) to Low (LW)

typedef struct BifrostTargetSpec {
    uint64_t       signature;      // Must equal BIFROST_SPEC_SIGNATURE ("BIFROST\0")
    uint32_t       structSize;     // Must be sizeof(BifrostTargetSpec) (32 bytes on x64)
    uint32_t       flags;          // BIFROST_FLAG_*
    const wchar_t* moduleName;     // Loaded module name inside target process (UTF-16, < 128 chars)
    const char*    factorySymbol;  // Exported factory symbol: HRESULT (*)(IUnknown**) (< 256 chars)
} BifrostTargetSpec;

// Marshal an IDispatch proxy from the target STA thread owning hwnd.
// Caller and target threads must already have COM initialized via CoInitializeEx.
// Returns S_OK and an AddRef'd IDispatch* in *ppDisp on success.
HRESULT __stdcall Bifrost_ConnectByHwnd(
    HWND hwnd,
    const BifrostTargetSpec* spec,
    DWORD timeoutMs,
    IDispatch** ppDisp
);

// Locate the target STA thread of pid (preferring visible main window, falling back to
// OleMainThreadWndClass for headless STA processes) and marshal an IDispatch proxy.
// Caller and target threads must already have COM initialized via CoInitializeEx.
// Returns S_OK and an AddRef'd IDispatch* in *ppDisp on success.
HRESULT __stdcall Bifrost_ConnectByPid(
    DWORD pid,
    const BifrostTargetSpec* spec,
    DWORD timeoutMs,
    IDispatch** ppDisp
);

// Non-destructive self-balancing diagnostic probe to determine whether the target factory
// AddRefs its returned pointer (r3 == r1 + 1) or returns a borrowed reference (r3 == r1).
HRESULT __stdcall Bifrost_ProbeRefCountByPid(
    DWORD pid,
    const BifrostTargetSpec* spec,
    DWORD timeoutMs,
    uint32_t* outR1,
    uint32_t* outR2,
    uint32_t* outR3,
    uint32_t* outR4
);

// Retrieve the last diagnostic error message (UTF-16, NUL-terminated).
void __stdcall Bifrost_GetLastErrorMsg(
    wchar_t* buf,
    int bufLen
);

#ifdef __cplusplus
}
#endif
