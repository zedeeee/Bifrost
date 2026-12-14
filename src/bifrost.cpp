// Copyright (c) 2026 zedeeee
// SPDX-License-Identifier: Apache-2.0
//
// bifrost.cpp
// Bifrost64.dll - Minimal Win64 STA COM apartment crossing bridge.
// Single-binary Host + Agent communicating over a bounded Overlapped Duplex Named Pipe.
// Zero non-system runtime dependencies (no libstdc++, no libwinpthread, no exceptions/RTTI).

#if !defined(_WIN32_WINNT) || (_WIN32_WINNT < 0x0601)
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include "../include/bifrost.h"
#include <sddl.h>
#include <bcrypt.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008u
#endif

#ifndef SECURITY_SQOS_PRESENT
#define SECURITY_SQOS_PRESENT 0x00100000u
#endif

#ifndef SECURITY_IDENTIFICATION
#define SECURITY_IDENTIFICATION 0x00010000u
#endif

#ifndef PROCESS_QUERY_LIMITED_INFORMATION
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000u
#endif

#ifndef ERROR_EXE_MACHINE_TYPE_MISMATCH
#define ERROR_EXE_MACHINE_TYPE_MISMATCH 216L
#endif

#ifndef ERROR_INVALID_STATE
#define ERROR_INVALID_STATE 5023L
#endif

#ifndef ERROR_INVALID_FUNCTION
#define ERROR_INVALID_FUNCTION 1L
#endif

#ifndef HRESULT_FROM_NT
#define HRESULT_FROM_NT(x) ((HRESULT)((x) | FACILITY_NT_BIT))
#endif

namespace {

static const uint32_t  kReqMagic           = 0x51524642u; // 'BFRQ'
static const uint32_t  kRespMagic          = 0x53524642u; // 'BFRS'
static const uint8_t   kDeliveryAckByte    = 0xACu;
static const uint32_t  kMaxObjRefBytes     = 65536u;
static const DWORD     kDefaultTimeoutMs   = 1500u;
static const DWORD     kMaxTimeoutMs       = 60000u;
static const ULONGLONG kAgentIoTimeoutMs   = 2000ULL;
static const size_t    kMaxModuleChars     = 128u;
static const size_t    kMaxSymbolChars     = 256u;
static const size_t    kErrSlotCount       = 64u;
static const size_t    kNonceHistorySize   = 8u;
static const size_t    kMaxStaThreads      = 64u;
static const uint32_t  kMaxRequeueHops     = 3u;
static const uint32_t  kValidFlagsMask     =
    BIFROST_FLAG_BORROWED_PTR | BIFROST_FLAG_ADDREFED_PTR | BIFROST_FLAG_ALLOW_LOW_IL;

enum RequestMode : uint32_t {
    kModeMarshal     = 1u,
    kModeProbeRefCnt = 2u,
};

struct BifrostRequestPacket {
    uint32_t magic;
    uint32_t mode;
    uint32_t flags;
    uint32_t reserved;
    wchar_t  moduleName[kMaxModuleChars];
    char     factorySymbol[kMaxSymbolChars];
};

struct BifrostResponseHeader {
    uint32_t magic;
    int32_t  hr;
    uint32_t dataSize;
    uint32_t stage;
    uint32_t diag1;
    uint32_t diag2;
    uint32_t diag3;
    uint32_t diag4;
};

#pragma pack(push, 1)
struct ObjRefStandardPrefix {
    uint32_t signature;       // 0x574F454D ('MEOW')
    uint32_t flags;           // 0x00000001 (OBJREF_STANDARD)
    GUID     iid;             // IID_IDispatch
    uint32_t stdFlags;
    uint32_t cPublicRefs;
    uint64_t oxid;
    uint64_t oid;
    GUID     ipid;
    uint16_t wNumEntries;
    uint16_t wSecurityOffset;
};
#pragma pack(pop)
static_assert(sizeof(ObjRefStandardPrefix) == 68, "ObjRefStandardPrefix must be 68 bytes");

struct ErrSlot {
    DWORD     tid;
    ULONGLONG seq;
    wchar_t   msg[512];
};

typedef HRESULT (__stdcall *PFN_SingletonFactory)(IUnknown** ppUnk);

static HMODULE       g_hModule                            = nullptr;
static bool          g_moduleVerified                     = false;
static SRWLOCK       g_errLock                            = SRWLOCK_INIT;
static ErrSlot       g_errSlots[kErrSlotCount]            = {};
static ULONGLONG     g_errSeq                             = 0;
static volatile LONG g_nonceSeq                           = 0;
static volatile LONG g_inFlight                           = 0;
static volatile LONG g_triggerMsg                         = 0;
static SRWLOCK       g_nonceLock                          = SRWLOCK_INIT;
static uint32_t      g_recentNonces[kNonceHistorySize]    = {};
static size_t        g_recentNonceIdx                     = 0;

static bool VerifySelfModuleName(HMODULE hMod) {
    if (!hMod) {
        return false;
    }
    wchar_t path[1024];
    DWORD len = GetModuleFileNameW(hMod, path, 1024);
    if (len == 0 || len >= 1024) {
        return false;
    }
    path[len] = L'\0';

    const wchar_t* slash1 = wcsrchr(path, L'\\');
    const wchar_t* slash2 = wcsrchr(path, L'/');
    const wchar_t* base = path;
    if (slash1 && slash1 + 1 > base) base = slash1 + 1;
    if (slash2 && slash2 + 1 > base) base = slash2 + 1;
    return _wcsicmp(base, L"Bifrost64.dll") == 0;
}

static UINT GetTriggerMessage() {
    LONG msg = InterlockedCompareExchange(&g_triggerMsg, 0, 0);
    if (msg == 0) {
        UINT reg = RegisterWindowMessageW(L"BIFROST_STA_MARSHAL_V1");
        if (reg != 0) {
            InterlockedCompareExchange(&g_triggerMsg, static_cast<LONG>(reg), 0);
            msg = static_cast<LONG>(reg);
        }
    }
    return static_cast<UINT>(msg);
}

static ErrSlot* FindOrAllocErrSlotLocked(DWORD tid) {
    ErrSlot* evict = &g_errSlots[0];
    for (size_t i = 0; i < kErrSlotCount; ++i) {
        if (g_errSlots[i].tid == tid) {
            return &g_errSlots[i];
        }
        if (g_errSlots[i].seq < evict->seq) {
            evict = &g_errSlots[i];
        }
    }
    return evict;
}

static void SetLastErrorMsg(const wchar_t* fmt, ...) {
    wchar_t tmp[512];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf(tmp, 511, fmt, args);
    va_end(args);
    tmp[511] = L'\0';

    DWORD tid = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_errLock);
    ErrSlot* slot = FindOrAllocErrSlotLocked(tid);
    slot->tid = tid;
    slot->seq = ++g_errSeq;
    wcsncpy(slot->msg, tmp, 511);
    slot->msg[511] = L'\0';
    ReleaseSRWLockExclusive(&g_errLock);
}

static void ClearLastErrorMsg() {
    DWORD tid = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_errLock);
    ErrSlot* slot = FindOrAllocErrSlotLocked(tid);
    slot->tid = tid;
    slot->seq = ++g_errSeq;
    slot->msg[0] = L'\0';
    ReleaseSRWLockExclusive(&g_errLock);
}

static DWORD ClampTimeoutMs(DWORD timeoutMs) {
    if (timeoutMs == 0) {
        return kDefaultTimeoutMs;
    }
    return (timeoutMs > kMaxTimeoutMs) ? kMaxTimeoutMs : timeoutMs;
}

static uint32_t GenerateNonce() {
    uint32_t nonce = 0;
    NTSTATUS status = BCryptGenRandom(
        nullptr,
        reinterpret_cast<PUCHAR>(&nonce),
        sizeof(nonce),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG
    );
    if (static_cast<LONG>(status) < 0) {
        LONG seq = InterlockedIncrement(&g_nonceSeq);
        ULONGLONG tick = GetTickCount64();
        nonce = static_cast<uint32_t>(tick ^ (tick >> 32)) ^
                (static_cast<uint32_t>(seq) * 2654435761u) ^
                (GetCurrentProcessId() * 2246822519u);
    }
    if (nonce == 0) {
        nonce |= 1u;
    }
    return nonce;
}

static void BuildPipeName(wchar_t* buf, size_t cch, DWORD pid, uint32_t nonce) {
    _snwprintf(buf, cch - 1, L"\\\\.\\pipe\\BifrostSta_%lu_%08lX",
               static_cast<unsigned long>(pid), static_cast<unsigned long>(nonce));
    buf[cch - 1] = L'\0';
}

static LPARAM PackTriggerLParam(DWORD hostPid, uint32_t hop) {
    uint32_t packed = (static_cast<uint32_t>(hostPid) & 0x3FFFFFFFu) | ((hop & 0x3u) << 30);
    return static_cast<LPARAM>(static_cast<uintptr_t>(packed));
}

static void UnpackTriggerLParam(LPARAM lp, DWORD* outHostPid, uint32_t* outHop) {
    uint32_t packed = static_cast<uint32_t>(static_cast<uintptr_t>(lp) & 0xFFFFFFFFu);
    if (outHostPid) *outHostPid = static_cast<DWORD>(packed & 0x3FFFFFFFu);
    if (outHop)     *outHop     = (packed >> 30) & 0x3u;
}

static bool AreFlagsValid(uint32_t flags) {
    if ((flags & ~kValidFlagsMask) != 0) {
        return false;
    }
    if ((flags & BIFROST_FLAG_BORROWED_PTR) != 0 &&
        (flags & BIFROST_FLAG_ADDREFED_PTR) != 0) {
        return false;
    }
    return true;
}

static bool IsNonceDuplicateAndRecord(uint32_t nonce) {
    AcquireSRWLockExclusive(&g_nonceLock);
    for (size_t i = 0; i < kNonceHistorySize; ++i) {
        if (g_recentNonces[i] == nonce) {
            ReleaseSRWLockExclusive(&g_nonceLock);
            return true;
        }
    }
    g_recentNonces[g_recentNonceIdx] = nonce;
    g_recentNonceIdx = (g_recentNonceIdx + 1u) % kNonceHistorySize;
    ReleaseSRWLockExclusive(&g_nonceLock);
    return false;
}

static bool FinishOverlappedIo(
    HANDLE hPipe,
    OVERLAPPED* ov,
    HANDLE hEvent,
    DWORD waitMs,
    BOOL ioStartedOk,
    DWORD syncChunk,
    DWORD* outChunk,
    DWORD* outWinErr
) {
    DWORD chunk = syncChunk;
    if (!ioStartedOk) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            if (outWinErr) *outWinErr = err;
            return false;
        }
        DWORD waitRes = WaitForSingleObject(hEvent, waitMs);
        if (waitRes != WAIT_OBJECT_0) {
            CancelIoEx(hPipe, ov);
            DWORD dummy = 0;
            GetOverlappedResult(hPipe, ov, &dummy, TRUE);
            if (outWinErr) *outWinErr = ERROR_TIMEOUT;
            return false;
        }
        if (!GetOverlappedResult(hPipe, ov, &chunk, FALSE)) {
            if (outWinErr) *outWinErr = GetLastError();
            return false;
        }
    }
    if (chunk == 0) {
        if (outWinErr) *outWinErr = ERROR_BROKEN_PIPE;
        return false;
    }
    *outChunk = chunk;
    return true;
}

static bool WriteExactOverlapped(
    HANDLE hPipe,
    const void* buf,
    DWORD len,
    HANDLE hEvent,
    ULONGLONG deadlineTick,
    DWORD* outWinErr
) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadlineTick) {
            if (outWinErr) *outWinErr = ERROR_TIMEOUT;
            return false;
        }
        ULONGLONG rem64 = deadlineTick - now;
        DWORD rem = (rem64 > 0xFFFFFFFEULL) ? 0xFFFFFFFEu : static_cast<DWORD>(rem64);

        ResetEvent(hEvent);
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof(ov));
        ov.hEvent = hEvent;

        DWORD chunk = 0;
        BOOL ok = WriteFile(hPipe, p + total, len - total, &chunk, &ov);
        if (!FinishOverlappedIo(hPipe, &ov, hEvent, rem, ok, chunk, &chunk, outWinErr)) {
            return false;
        }
        total += chunk;
    }
    return true;
}

static bool ReadExactOverlapped(
    HANDLE hPipe,
    void* buf,
    DWORD len,
    HANDLE hEvent,
    ULONGLONG deadlineTick,
    DWORD* outWinErr
) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadlineTick) {
            if (outWinErr) *outWinErr = ERROR_TIMEOUT;
            return false;
        }
        ULONGLONG rem64 = deadlineTick - now;
        DWORD rem = (rem64 > 0xFFFFFFFEULL) ? 0xFFFFFFFEu : static_cast<DWORD>(rem64);

        ResetEvent(hEvent);
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof(ov));
        ov.hEvent = hEvent;

        DWORD chunk = 0;
        BOOL ok = ReadFile(hPipe, p + total, len - total, &chunk, &ov);
        if (!FinishOverlappedIo(hPipe, &ov, hEvent, rem, ok, chunk, &chunk, outWinErr)) {
            return false;
        }
        total += chunk;
    }
    return true;
}

static bool IsExecutableCodeAddress(const void* addr) {
    if (!addr) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi;
    ZeroMemory(&mbi, sizeof(mbi));
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) != sizeof(mbi)) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    const DWORD kExecMask = PAGE_EXECUTE | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & kExecMask) != 0;
}

static bool IsReadableMemoryRange(const void* addr, size_t size) {
    if (!addr || size == 0) {
        return false;
    }
    uintptr_t cur = reinterpret_cast<uintptr_t>(addr);
    uintptr_t end = cur + size;
    if (end < cur) {
        return false;
    }
    const DWORD kReadMask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                            PAGE_EXECUTE_WRITECOPY;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi;
        ZeroMemory(&mbi, sizeof(mbi));
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) {
            return false;
        }
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        if ((mbi.Protect & kReadMask) == 0) {
            return false;
        }
        uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regionEnd <= cur) {
            return false;
        }
        cur = regionEnd;
    }
    return true;
}

static bool IsValidComInterfacePtr(const void* objPtr) {
    if (!objPtr || reinterpret_cast<uintptr_t>(objPtr) < 0x10000u) {
        return false;
    }
    if (!IsReadableMemoryRange(objPtr, sizeof(void*))) {
        return false;
    }
    const void* const* vtable = *reinterpret_cast<const void* const* const*>(objPtr);
    if (!vtable || reinterpret_cast<uintptr_t>(vtable) < 0x10000u) {
        return false;
    }
    if (!IsReadableMemoryRange(vtable, 3u * sizeof(void*))) {
        return false;
    }
    for (size_t i = 0; i < 3u; ++i) {
        if (!IsExecutableCodeAddress(vtable[i])) {
            return false;
        }
    }
    return true;
}

static HRESULT SafeInvokeFactory(PFN_SingletonFactory fn, IUnknown** ppUnk) {
    if (!fn || !ppUnk) {
        return E_POINTER;
    }
    *ppUnk = nullptr;
#ifdef _MSC_VER
    __try {
        return fn(ppUnk);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *ppUnk = nullptr;
        return HRESULT_FROM_NT(GetExceptionCode());
    }
#else
    return fn(ppUnk);
#endif
}

static HRESULT SafeComQueryInterface(IUnknown* pUnk, REFIID riid, void** ppv) {
    if (!pUnk || !ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
#ifdef _MSC_VER
    __try {
        return pUnk->QueryInterface(riid, ppv);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *ppv = nullptr;
        return HRESULT_FROM_NT(GetExceptionCode());
    }
#else
    return pUnk->QueryInterface(riid, ppv);
#endif
}

static HRESULT SafeComAddRef(IUnknown* pUnk, ULONG* outRef) {
    if (!pUnk) {
        return E_POINTER;
    }
#ifdef _MSC_VER
    __try {
        ULONG r = pUnk->AddRef();
        if (outRef) *outRef = r;
        return S_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (outRef) *outRef = 0;
        return HRESULT_FROM_NT(GetExceptionCode());
    }
#else
    ULONG r = pUnk->AddRef();
    if (outRef) *outRef = r;
    return S_OK;
#endif
}

static HRESULT SafeComRelease(IUnknown* pUnk, ULONG* outRef) {
    if (!pUnk) {
        return E_POINTER;
    }
#ifdef _MSC_VER
    __try {
        ULONG r = pUnk->Release();
        if (outRef) *outRef = r;
        return S_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (outRef) *outRef = 0;
        return HRESULT_FROM_NT(GetExceptionCode());
    }
#else
    ULONG r = pUnk->Release();
    if (outRef) *outRef = r;
    return S_OK;
#endif
}

static PFN_SingletonFactory ResolveTargetFactory(
    const wchar_t* moduleName,
    const char* factorySymbol,
    HRESULT* outHr
) {
    HMODULE hMod = GetModuleHandleW(moduleName);
    if (!hMod) {
        if (outHr) *outHr = HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        return nullptr;
    }
    FARPROC proc = GetProcAddress(hMod, factorySymbol);
    if (!proc) {
        if (outHr) *outHr = HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    const void* fnAddr = reinterpret_cast<const void*>(proc);
    if (!IsExecutableCodeAddress(fnAddr)) {
        if (outHr) *outHr = HRESULT_FROM_WIN32(ERROR_INVALID_FUNCTION);
        return nullptr;
    }
    if (outHr) *outHr = S_OK;
    return reinterpret_cast<PFN_SingletonFactory>(const_cast<void*>(fnAddr));
}

static bool SendResponseOnPipe(
    HANDLE hPipe,
    HANDLE hEvent,
    ULONGLONG deadlineTick,
    const BifrostResponseHeader& resp,
    const void* payload,
    DWORD payloadLen
) {
    bool ok = WriteExactOverlapped(hPipe, &resp, sizeof(resp), hEvent, deadlineTick, nullptr);
    if (ok && payload && payloadLen > 0) {
        ok = WriteExactOverlapped(hPipe, payload, payloadLen, hEvent, deadlineTick, nullptr);
    }
    return ok;
}

static void SendErrorResponse(
    HANDLE hPipe,
    HANDLE hEvent,
    HRESULT hr,
    uint32_t stage,
    uint32_t diag1 = 0,
    uint32_t diag2 = 0
) {
    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    resp.magic = kRespMagic;
    resp.hr    = hr;
    resp.stage = stage;
    resp.diag1 = diag1;
    resp.diag2 = diag2;
    ULONGLONG deadline = GetTickCount64() + kAgentIoTimeoutMs;
    SendResponseOnPipe(hPipe, hEvent, deadline, resp, nullptr, 0);
}

static void AgentHandleProbe(HANDLE hPipe, HANDLE hEvent, const BifrostRequestPacket& req) {
    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    resp.magic = kRespMagic;
    resp.stage = 1;

    HRESULT hr = S_OK;
    PFN_SingletonFactory fn = ResolveTargetFactory(req.moduleName, req.factorySymbol, &hr);
    if (!fn) {
        SendErrorResponse(hPipe, hEvent, hr, 1);
        return;
    }

    IUnknown* pUnk1 = nullptr;
    hr = SafeInvokeFactory(fn, &pUnk1);
    if (FAILED(hr) || !pUnk1) {
        SendErrorResponse(hPipe, hEvent, FAILED(hr) ? hr : E_POINTER, 2);
        return;
    }
    if (!IsValidComInterfacePtr(pUnk1)) {
        SendErrorResponse(hPipe, hEvent, E_POINTER, 2);
        return;
    }

    ULONG r1 = 0, r2 = 0;
    HRESULT refHr = SafeComAddRef(pUnk1, &r1);
    if (SUCCEEDED(refHr)) {
        refHr = SafeComRelease(pUnk1, &r2);
    }
    if (FAILED(refHr)) {
        SendErrorResponse(hPipe, hEvent, refHr, 2);
        return;
    }

    IUnknown* pUnk2 = nullptr;
    hr = SafeInvokeFactory(fn, &pUnk2);
    if (FAILED(hr) || !pUnk2) {
        SendErrorResponse(hPipe, hEvent, FAILED(hr) ? hr : E_POINTER, 3, r1, r2);
        return;
    }
    if (!IsValidComInterfacePtr(pUnk2)) {
        SendErrorResponse(hPipe, hEvent, E_POINTER, 3, r1, r2);
        return;
    }

    ULONG r3 = 0, r4 = 0;
    refHr = SafeComAddRef(pUnk2, &r3);
    if (SUCCEEDED(refHr)) {
        refHr = SafeComRelease(pUnk2, &r4);
    }
    if (FAILED(refHr)) {
        SendErrorResponse(hPipe, hEvent, refHr, 3, r1, r2);
        return;
    }

    bool sameIdentity = (pUnk1 == pUnk2);
    if (!sameIdentity) {
        IUnknown* pCanon1 = nullptr;
        IUnknown* pCanon2 = nullptr;
        HRESULT qi1 = SafeComQueryInterface(pUnk1, IID_IUnknown, reinterpret_cast<void**>(&pCanon1));
        HRESULT qi2 = SafeComQueryInterface(pUnk2, IID_IUnknown, reinterpret_cast<void**>(&pCanon2));
        if (SUCCEEDED(qi1) && SUCCEEDED(qi2) && pCanon1 && pCanon2) {
            sameIdentity = (pCanon1 == pCanon2);
        }
        if (pCanon2) SafeComRelease(pCanon2, nullptr);
        if (pCanon1) SafeComRelease(pCanon1, nullptr);
    }

    if (!sameIdentity) {
        // Non-singleton factory returned distinct COM instances; release both new references.
        SafeComRelease(pUnk2, nullptr);
        SafeComRelease(pUnk1, nullptr);
        resp.hr    = HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
        resp.stage = 4;
        resp.diag1 = r1;
        resp.diag2 = r2;
        resp.diag3 = r3;
        resp.diag4 = r4;
        ULONGLONG deadline = GetTickCount64() + kAgentIoTimeoutMs;
        SendResponseOnPipe(hPipe, hEvent, deadline, resp, nullptr, 0);
        return;
    }

    // Self-balance if singleton factory increments refcount on each invocation.
    if (r3 == r1 + 1) {
        SafeComRelease(pUnk2, nullptr);
        SafeComRelease(pUnk1, nullptr);
    }

    resp.hr    = S_OK;
    resp.stage = 4;
    resp.diag1 = r1;
    resp.diag2 = r2;
    resp.diag3 = r3;
    resp.diag4 = r4;
    ULONGLONG deadline = GetTickCount64() + kAgentIoTimeoutMs;
    SendResponseOnPipe(hPipe, hEvent, deadline, resp, nullptr, 0);
}

static void AgentHandleMarshal(HANDLE hPipe, HANDLE hEvent, const BifrostRequestPacket& req) {
    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    resp.magic = kRespMagic;
    resp.stage = 1;

    HRESULT hr = S_OK;
    PFN_SingletonFactory fn = ResolveTargetFactory(req.moduleName, req.factorySymbol, &hr);
    if (!fn) {
        SendErrorResponse(hPipe, hEvent, hr, 1);
        return;
    }

    IUnknown* pUnk = nullptr;
    hr = SafeInvokeFactory(fn, &pUnk);
    if (FAILED(hr) || !pUnk) {
        SendErrorResponse(hPipe, hEvent, FAILED(hr) ? hr : E_POINTER, 2);
        return;
    }
    if (!IsValidComInterfacePtr(pUnk)) {
        SendErrorResponse(hPipe, hEvent, E_POINTER, 2);
        return;
    }

    IDispatch* pDisp = nullptr;
    hr = SafeComQueryInterface(pUnk, IID_IDispatch, reinterpret_cast<void**>(&pDisp));
    if ((req.flags & BIFROST_FLAG_ADDREFED_PTR) != 0) {
        SafeComRelease(pUnk, nullptr);
    }
    pUnk = nullptr;

    if (FAILED(hr) || !pDisp) {
        SendErrorResponse(hPipe, hEvent, FAILED(hr) ? hr : E_NOINTERFACE, 3);
        return;
    }
    if (!IsValidComInterfacePtr(pDisp)) {
        SendErrorResponse(hPipe, hEvent, E_POINTER, 3);
        return;
    }

    IStream* pStream = nullptr;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &pStream);
    if (FAILED(hr) || !pStream) {
        SafeComRelease(pDisp, nullptr);
        SendErrorResponse(hPipe, hEvent, FAILED(hr) ? hr : E_OUTOFMEMORY, 4);
        return;
    }

    hr = CoMarshalInterface(
        pStream,
        IID_IDispatch,
        pDisp,
        MSHCTX_LOCAL,
        nullptr,
        MSHLFLAGS_NORMAL
    );
    SafeComRelease(pDisp, nullptr);
    pDisp = nullptr;

    if (FAILED(hr)) {
        pStream->Release();
        SendErrorResponse(hPipe, hEvent, hr, 5);
        return;
    }

    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    ULARGE_INTEGER curPos;
    curPos.QuadPart = 0;
    hr = pStream->Seek(zero, STREAM_SEEK_CUR, &curPos);

    HGLOBAL hMem = nullptr;
    if (SUCCEEDED(hr)) {
        hr = GetHGlobalFromStream(pStream, &hMem);
    }

    bool acked = false;
    ULONGLONG sendDeadline = GetTickCount64() + kAgentIoTimeoutMs;
    if (SUCCEEDED(hr) && hMem && curPos.QuadPart > 0 && curPos.QuadPart <= kMaxObjRefBytes) {
        void* pData = GlobalLock(hMem);
        if (pData) {
            resp.hr       = S_OK;
            resp.dataSize = static_cast<uint32_t>(curPos.LowPart);
            resp.stage    = 7;
            bool sentOk = SendResponseOnPipe(hPipe, hEvent, sendDeadline, resp, pData, resp.dataSize);
            GlobalUnlock(hMem);
            if (sentOk) {
                uint8_t ack = 0;
                if (ReadExactOverlapped(hPipe, &ack, 1, hEvent, sendDeadline, nullptr) &&
                    ack == kDeliveryAckByte) {
                    acked = true;
                }
            }
        } else {
            SendErrorResponse(hPipe, hEvent, HRESULT_FROM_WIN32(GetLastError()), 6);
        }
    } else {
        SendErrorResponse(hPipe, hEvent, FAILED(hr) ? hr : E_UNEXPECTED, 6);
    }

    // Roll back COM stub strong reference unless Host confirmed receipt with 0xAC ACK.
    if (!acked) {
        pStream->Seek(zero, STREAM_SEEK_SET, nullptr);
        CoReleaseMarshalData(pStream);
    }

    pStream->Release();
}

static bool VerifyPipeServerIdentity(HANDLE hPipe, DWORD expectedHostPid) {
    ULONG srvPid = 0;
    if (!GetNamedPipeServerProcessId(hPipe, &srvPid) || srvPid == 0) {
        return false;
    }
    if (expectedHostPid != 0 && srvPid != expectedHostPid) {
        return false;
    }

    HANDLE hSelfTok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hSelfTok)) {
        return false;
    }
    uint8_t selfBuf[512];
    DWORD selfNeed = 0;
    BOOL selfOk = GetTokenInformation(hSelfTok, TokenUser, selfBuf, sizeof(selfBuf), &selfNeed);
    CloseHandle(hSelfTok);
    if (!selfOk) {
        return false;
    }
    PSID pSelfSid = reinterpret_cast<const TOKEN_USER*>(selfBuf)->User.Sid;

    HANDLE hSrvProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, srvPid);
    if (!hSrvProc) {
        DWORD err = GetLastError();
        // Medium Agent opening Elevated Host gets ERROR_ACCESS_DENIED;
        // allow when expectedHostPid matches (UIPI prevents low-IL forged messages).
        return (err == ERROR_ACCESS_DENIED && expectedHostPid != 0 && srvPid == expectedHostPid);
    }

    HANDLE hSrvTok = nullptr;
    BOOL tokOk = OpenProcessToken(hSrvProc, TOKEN_QUERY, &hSrvTok);
    DWORD tokErr = tokOk ? 0 : GetLastError();
    CloseHandle(hSrvProc);
    if (!tokOk) {
        return (tokErr == ERROR_ACCESS_DENIED && expectedHostPid != 0 && srvPid == expectedHostPid);
    }

    uint8_t srvBuf[512];
    DWORD srvNeed = 0;
    BOOL infoOk = GetTokenInformation(hSrvTok, TokenUser, srvBuf, sizeof(srvBuf), &srvNeed);
    CloseHandle(hSrvTok);
    if (!infoOk) {
        return false;
    }
    PSID pSrvSid = reinterpret_cast<const TOKEN_USER*>(srvBuf)->User.Sid;
    return EqualSid(pSelfSid, pSrvSid) != FALSE;
}

static void ExecuteAgentTransaction(uint32_t nonce, DWORD expectedHostPid) {
    wchar_t pipeName[128];
    BuildPipeName(pipeName, 128, GetCurrentProcessId(), nonce);

    HANDLE hPipe = CreateFileW(
        pipeName,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr
    );
    if (hPipe == INVALID_HANDLE_VALUE) {
        return;
    }

    if (!VerifyPipeServerIdentity(hPipe, expectedHostPid)) {
        CloseHandle(hPipe);
        return;
    }

    HANDLE hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hEvent) {
        CloseHandle(hPipe);
        return;
    }

    BifrostRequestPacket req;
    ZeroMemory(&req, sizeof(req));
    ULONGLONG readDeadline = GetTickCount64() + kAgentIoTimeoutMs;
    if (ReadExactOverlapped(hPipe, &req, sizeof(req), hEvent, readDeadline, nullptr) &&
        req.magic == kReqMagic) {
        req.moduleName[kMaxModuleChars - 1]    = L'\0';
        req.factorySymbol[kMaxSymbolChars - 1] = '\0';

        if (!AreFlagsValid(req.flags)) {
            SendErrorResponse(hPipe, hEvent, E_INVALIDARG, 0);
        } else if (req.mode == kModeProbeRefCnt) {
            AgentHandleProbe(hPipe, hEvent, req);
        } else if (req.mode == kModeMarshal) {
            AgentHandleMarshal(hPipe, hEvent, req);
        } else {
            SendErrorResponse(hPipe, hEvent, E_INVALIDARG, 0);
        }
    }

    CloseHandle(hEvent);
    CloseHandle(hPipe);
}

static void RunAgentTransactionGuarded(uint32_t nonce, DWORD hostPid) {
#ifdef _MSC_VER
    __try {
        if (!IsNonceDuplicateAndRecord(nonce)) {
            ExecuteAgentTransaction(nonce, hostPid);
        }
    } __finally {
        InterlockedExchange(&g_inFlight, 0);
    }
#else
    struct InFlightGuard {
        ~InFlightGuard() { InterlockedExchange(&g_inFlight, 0); }
    } guard;
    if (!IsNonceDuplicateAndRecord(nonce)) {
        ExecuteAgentTransaction(nonce, hostPid);
    }
#endif
}

static LRESULT CALLBACK GetMsgProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && (wParam & PM_REMOVE) && lParam != 0) {
        MSG* pMsg = reinterpret_cast<MSG*>(lParam);
        UINT triggerMsg = GetTriggerMessage();
        if (triggerMsg != 0 && pMsg->message == triggerMsg) {
            HWND origHwnd = pMsg->hwnd;
            WPARAM origWp = pMsg->wParam;
            LPARAM origLp = pMsg->lParam;

            // Consume synthetic message before dispatching to target WndProc.
            pMsg->message = WM_NULL;
            pMsg->wParam  = 0;
            pMsg->lParam  = 0;

            uint32_t nonce = static_cast<uint32_t>(origWp);
            DWORD hostPid = 0;
            uint32_t hop = 0;
            UnpackTriggerLParam(origLp, &hostPid, &hop);

            if (g_moduleVerified && nonce != 0) {
                if (InterlockedCompareExchange(&g_inFlight, 1, 0) == 0) {
                    RunAgentTransactionGuarded(nonce, hostPid);
                } else if (hop < kMaxRequeueHops && origHwnd != nullptr && IsWindow(origHwnd)) {
                    // Re-queue without polluting nonce history when nested message pump re-enters.
                    PostMessageW(origHwnd, triggerMsg, origWp, PackTriggerLParam(hostPid, hop + 1u));
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

struct StaThreadInfo {
    DWORD tid;
    HWND  oleHwnd;
};

struct FindWndCtx {
    DWORD         targetPid;
    HWND          bestHwnd;
    int           bestScore;
    StaThreadInfo staThreads[kMaxStaThreads];
    size_t        staCount;
};

static bool IsStaThread(const FindWndCtx* ctx, DWORD tid) {
    for (size_t i = 0; i < ctx->staCount; ++i) {
        if (ctx->staThreads[i].tid == tid) {
            return true;
        }
    }
    return false;
}

static void CollectStaThreadsForPid(DWORD pid, FindWndCtx* ctx) {
    ctx->staCount = 0;
    HWND ole = nullptr;
    for (size_t iter = 0; iter < 4096u; ++iter) {
        ole = FindWindowExW(HWND_MESSAGE, ole, L"OleMainThreadWndClass", nullptr);
        if (!ole) {
            break;
        }
        DWORD wndPid = 0;
        DWORD wndTid = GetWindowThreadProcessId(ole, &wndPid);
        if (wndPid == pid && wndTid != 0 && !IsStaThread(ctx, wndTid)) {
            if (ctx->staCount < kMaxStaThreads) {
                ctx->staThreads[ctx->staCount].tid = wndTid;
                ctx->staThreads[ctx->staCount].oleHwnd = ole;
                ctx->staCount++;
            }
        }
    }
}

static BOOL CALLBACK EnumMainWindowsProc(HWND hwnd, LPARAM lParam) {
    FindWndCtx* ctx = reinterpret_cast<FindWndCtx*>(lParam);
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->targetPid || tid == 0) {
        return TRUE;
    }
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }

    int score = 10;
    if (IsStaThread(ctx, tid)) {
        score += 100;
    }
    if (GetWindow(hwnd, GW_OWNER) == nullptr) {
        score += 30;
    }
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) == 0) {
        score += 15;
    }
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CAPTION) != 0) {
        score += 10;
    }
    if ((style & WS_SYSMENU) != 0) {
        score += 5;
    }
    if (GetWindowTextLengthW(hwnd) > 0) {
        score += 10;
    }

    RECT rc;
    if (GetWindowRect(hwnd, &rc)) {
        if ((rc.right - rc.left) > 100 && (rc.bottom - rc.top) > 100) {
            score += 10;
        }
    }

    if (score > ctx->bestScore) {
        ctx->bestScore = score;
        ctx->bestHwnd  = hwnd;
    }
    return TRUE;
}

static HWND FindMainHwndByPid(DWORD pid) {
    FindWndCtx ctx;
    ZeroMemory(&ctx, sizeof(ctx));
    ctx.targetPid = pid;
    CollectStaThreadsForPid(pid, &ctx);
    EnumWindows(EnumMainWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.bestHwnd) {
        return ctx.bestHwnd;
    }
    for (size_t i = 0; i < ctx.staCount; ++i) {
        if (IsWindow(ctx.staThreads[i].oleHwnd)) {
            return ctx.staThreads[i].oleHwnd;
        }
    }
    return nullptr;
}

static HRESULT BuildCurrentUserPipeSecurityDescriptor(bool allowLowIl, PSECURITY_DESCRIPTOR* outSd) {
    *outSd = nullptr;

    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        DWORD err = GetLastError();
        SetLastErrorMsg(L"OpenProcessToken failed for pipe SD (err=%lu)", static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    uint8_t tokenBuf[512];
    DWORD needed = 0;
    if (!GetTokenInformation(hToken, TokenUser, tokenBuf, sizeof(tokenBuf), &needed)) {
        DWORD err = GetLastError();
        CloseHandle(hToken);
        SetLastErrorMsg(L"GetTokenInformation(TokenUser) failed (err=%lu)", static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }
    CloseHandle(hToken);

    PSID pUserSid = reinterpret_cast<const TOKEN_USER*>(tokenBuf)->User.Sid;
    LPWSTR sidStr = nullptr;
    if (!ConvertSidToStringSidW(pUserSid, &sidStr) || !sidStr) {
        DWORD err = GetLastError();
        if (sidStr) LocalFree(sidStr);
        SetLastErrorMsg(L"ConvertSidToStringSidW failed (err=%lu)", static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    const wchar_t* ilLabel = allowLowIl ? L"LW" : L"ME";
    wchar_t sddl[512];
    int fmtLen = _snwprintf(
        sddl,
        511,
        L"D:P(A;;GA;;;SY)(A;;GRGW;;;%ls)S:(ML;;NW;;;%ls)",
        sidStr,
        ilLabel
    );
    LocalFree(sidStr);
    if (fmtLen <= 0 || fmtLen >= 511) {
        SetLastErrorMsg(L"SDDL formatting overflow for pipe security descriptor");
        return E_UNEXPECTED;
    }
    sddl[511] = L'\0';

    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl, SDDL_REVISION_1, outSd, nullptr) || !*outSd) {
        DWORD err = GetLastError();
        *outSd = nullptr;
        SetLastErrorMsg(L"ConvertStringSecurityDescriptorToSecurityDescriptorW failed (err=%lu)",
                        static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }
    return S_OK;
}

static bool ValidateStandardDispatchObjRef(const uint8_t* buf, uint32_t len) {
    if (!buf || len < sizeof(ObjRefStandardPrefix)) {
        return false;
    }
    ObjRefStandardPrefix hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    return hdr.signature == 0x574F454Du &&
           hdr.flags == 0x00000001u &&
           IsEqualIID(hdr.iid, IID_IDispatch) &&
           hdr.cPublicRefs > 0;
}

static HRESULT ValidateAndBuildRequest(
    const BifrostTargetSpec* spec,
    RequestMode mode,
    BifrostRequestPacket* outReq
) {
    if (!g_moduleVerified) {
        SetLastErrorMsg(L"Module filename integrity check failed (must be Bifrost64.dll)");
        return E_ACCESSDENIED;
    }
    if (!spec) {
        SetLastErrorMsg(L"spec pointer is null");
        return E_INVALIDARG;
    }
    if (spec->signature != BIFROST_SPEC_SIGNATURE) {
        SetLastErrorMsg(L"Invalid BifrostTargetSpec signature (expected BIFROST)");
        return E_ACCESSDENIED;
    }
    if (spec->structSize != sizeof(BifrostTargetSpec)) {
        SetLastErrorMsg(L"spec->structSize mismatch (got %lu, expected %lu)",
                        static_cast<unsigned long>(spec->structSize),
                        static_cast<unsigned long>(sizeof(BifrostTargetSpec)));
        return E_INVALIDARG;
    }
    if ((spec->flags & ~kValidFlagsMask) != 0) {
        SetLastErrorMsg(L"Unsupported BifrostTargetSpec flags: 0x%08lX",
                        static_cast<unsigned long>(spec->flags));
        return E_INVALIDARG;
    }
    if ((spec->flags & BIFROST_FLAG_BORROWED_PTR) != 0 &&
        (spec->flags & BIFROST_FLAG_ADDREFED_PTR) != 0) {
        SetLastErrorMsg(L"Conflicting flags: BORROWED_PTR and ADDREFED_PTR cannot both be set");
        return E_INVALIDARG;
    }
    if (!spec->moduleName || spec->moduleName[0] == L'\0') {
        SetLastErrorMsg(L"spec->moduleName is null or empty");
        return E_INVALIDARG;
    }
    if (!spec->factorySymbol || spec->factorySymbol[0] == '\0') {
        SetLastErrorMsg(L"spec->factorySymbol is null or empty");
        return E_INVALIDARG;
    }

    size_t modLen = wcsnlen(spec->moduleName, kMaxModuleChars);
    if (modLen == 0 || modLen >= kMaxModuleChars) {
        SetLastErrorMsg(L"spec->moduleName length out of bounds (max %lu)",
                        static_cast<unsigned long>(kMaxModuleChars - 1));
        return E_INVALIDARG;
    }
    size_t symLen = strnlen(spec->factorySymbol, kMaxSymbolChars);
    if (symLen == 0 || symLen >= kMaxSymbolChars) {
        SetLastErrorMsg(L"spec->factorySymbol length out of bounds (max %lu)",
                        static_cast<unsigned long>(kMaxSymbolChars - 1));
        return E_INVALIDARG;
    }

    ZeroMemory(outReq, sizeof(*outReq));
    outReq->magic = kReqMagic;
    outReq->mode  = static_cast<uint32_t>(mode);
    outReq->flags = spec->flags;
    wmemcpy(outReq->moduleName, spec->moduleName, modLen);
    memcpy(outReq->factorySymbol, spec->factorySymbol, symLen);
    return S_OK;
}

static HRESULT RunHostExchange(
    HWND targetHwnd,
    DWORD pid,
    DWORD tid,
    const BifrostRequestPacket& req,
    DWORD timeoutMs,
    BifrostResponseHeader* outResp,
    uint8_t* outPayloadBuf,
    uint32_t payloadBufCap
) {
    timeoutMs = ClampTimeoutMs(timeoutMs);

    // Pre-check 32-bit WOW64 targets (preserve self-thread calls for timeout testing).
    if (pid != GetCurrentProcessId()) {
        HANDLE hTargetProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hTargetProc) {
            BOOL isWow64 = FALSE;
            BOOL wowOk = IsWow64Process(hTargetProc, &isWow64);
            CloseHandle(hTargetProc);
            if (wowOk && isWow64) {
                SetLastErrorMsg(L"Target PID %lu is a 32-bit (WOW64) process; Bifrost64.dll requires 64-bit targets",
                                static_cast<unsigned long>(pid));
                return HRESULT_FROM_WIN32(ERROR_EXE_MACHINE_TYPE_MISMATCH);
            }
        }
    }

    UINT triggerMsg = GetTriggerMessage();
    if (triggerMsg == 0) {
        DWORD err = GetLastError();
        SetLastErrorMsg(L"RegisterWindowMessageW failed (err=%lu)", static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    PSECURITY_DESCRIPTOR pSd = nullptr;
    bool allowLowIl = (req.flags & BIFROST_FLAG_ALLOW_LOW_IL) != 0;
    HRESULT sdHr = BuildCurrentUserPipeSecurityDescriptor(allowLowIl, &pSd);
    if (FAILED(sdHr) || !pSd) {
        return FAILED(sdHr) ? sdHr : E_ACCESSDENIED;
    }

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = pSd;
    sa.bInheritHandle = FALSE;

    uint32_t nonce = GenerateNonce();
    wchar_t pipeName[128];
    BuildPipeName(pipeName, 128, pid, nonce);

    HANDLE hPipe = CreateNamedPipeW(
        pipeName,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1,
        8192,
        8192,
        timeoutMs,
        &sa
    );
    LocalFree(pSd);
    pSd = nullptr;

    if (hPipe == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        SetLastErrorMsg(L"CreateNamedPipeW failed for PID %lu (err=%lu)",
                        static_cast<unsigned long>(pid), static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    HANDLE hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hEvent) {
        DWORD err = GetLastError();
        CloseHandle(hPipe);
        SetLastErrorMsg(L"CreateEventW failed (err=%lu)", static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    OVERLAPPED ovConn;
    ZeroMemory(&ovConn, sizeof(ovConn));
    ovConn.hEvent = hEvent;

    bool pendingConn = false;
    BOOL connOk = ConnectNamedPipe(hPipe, &ovConn);
    if (!connOk) {
        DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            pendingConn = true;
        } else if (err != ERROR_PIPE_CONNECTED) {
            CloseHandle(hEvent);
            CloseHandle(hPipe);
            SetLastErrorMsg(L"ConnectNamedPipe failed (err=%lu)", static_cast<unsigned long>(err));
            return HRESULT_FROM_WIN32(err);
        }
    }

    HHOOK hHook = SetWindowsHookExW(WH_GETMESSAGE, GetMsgProc, g_hModule, tid);
    if (!hHook) {
        DWORD err = GetLastError();
        if (pendingConn) {
            CancelIoEx(hPipe, &ovConn);
            DWORD dummy = 0;
            GetOverlappedResult(hPipe, &ovConn, &dummy, TRUE);
        }
        CloseHandle(hEvent);
        CloseHandle(hPipe);
        if (err == ERROR_ACCESS_DENIED) {
            SetLastErrorMsg(L"SetWindowsHookExW access denied for PID %lu TID %lu (err=5; target may run at higher Integrity Level / UIPI)",
                            static_cast<unsigned long>(pid), static_cast<unsigned long>(tid));
        } else {
            SetLastErrorMsg(L"SetWindowsHookExW failed for PID %lu TID %lu (err=%lu)",
                            static_cast<unsigned long>(pid), static_cast<unsigned long>(tid),
                            static_cast<unsigned long>(err));
        }
        return HRESULT_FROM_WIN32(err);
    }

    ULONGLONG deadlineTick = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);

    LPARAM triggerLp = PackTriggerLParam(GetCurrentProcessId(), 0u);
    if (!PostMessageW(targetHwnd, triggerMsg, static_cast<WPARAM>(nonce), triggerLp)) {
        DWORD err = GetLastError();
        UnhookWindowsHookEx(hHook);
        if (pendingConn) {
            CancelIoEx(hPipe, &ovConn);
            DWORD dummy = 0;
            GetOverlappedResult(hPipe, &ovConn, &dummy, TRUE);
        }
        CloseHandle(hEvent);
        CloseHandle(hPipe);
        if (err == ERROR_ACCESS_DENIED) {
            SetLastErrorMsg(L"PostMessageW access denied for HWND 0x%p (err=5; blocked by UIPI / target higher Integrity Level)",
                            targetHwnd);
        } else {
            SetLastErrorMsg(L"PostMessageW failed for HWND 0x%p (err=%lu)",
                            targetHwnd, static_cast<unsigned long>(err));
        }
        return HRESULT_FROM_WIN32(err);
    }

    HRESULT resultHr = S_OK;

    if (pendingConn) {
        ULONGLONG now = GetTickCount64();
        DWORD rem = (deadlineTick > now) ? static_cast<DWORD>(deadlineTick - now) : 0u;
        DWORD waitRes = WaitForSingleObject(hEvent, rem);
        if (waitRes != WAIT_OBJECT_0) {
            CancelIoEx(hPipe, &ovConn);
            DWORD dummy = 0;
            GetOverlappedResult(hPipe, &ovConn, &dummy, TRUE);
            resultHr = RPC_E_TIMEOUT;
            SetLastErrorMsg(L"Timed out (%lums) waiting for PID %lu STA thread response",
                            static_cast<unsigned long>(timeoutMs), static_cast<unsigned long>(pid));
        } else {
            DWORD dummy = 0;
            if (!GetOverlappedResult(hPipe, &ovConn, &dummy, FALSE)) {
                DWORD err = GetLastError();
                resultHr = HRESULT_FROM_WIN32(err);
                SetLastErrorMsg(L"GetOverlappedResult(connect) failed (err=%lu)",
                                static_cast<unsigned long>(err));
            }
        }
    }

    if (SUCCEEDED(resultHr)) {
        ULONG clientPid = 0;
        if (!GetNamedPipeClientProcessId(hPipe, &clientPid) || clientPid != pid) {
            DWORD err = GetLastError();
            DisconnectNamedPipe(hPipe);
            resultHr = E_ACCESSDENIED;
            SetLastErrorMsg(L"Pipe client PID mismatch (got %lu, expected %lu, err=%lu)",
                            static_cast<unsigned long>(clientPid),
                            static_cast<unsigned long>(pid),
                            static_cast<unsigned long>(err));
        }
    }

    if (SUCCEEDED(resultHr)) {
        DWORD ioErr = 0;
        if (!WriteExactOverlapped(hPipe, &req, sizeof(req), hEvent, deadlineTick, &ioErr)) {
            resultHr = (ioErr == ERROR_TIMEOUT) ? RPC_E_TIMEOUT : HRESULT_FROM_WIN32(ioErr);
            SetLastErrorMsg(L"Failed sending request packet to PID %lu (err=%lu)",
                            static_cast<unsigned long>(pid), static_cast<unsigned long>(ioErr));
        } else if (!ReadExactOverlapped(hPipe, outResp, sizeof(BifrostResponseHeader), hEvent, deadlineTick, &ioErr)) {
            resultHr = (ioErr == ERROR_TIMEOUT) ? RPC_E_TIMEOUT : HRESULT_FROM_WIN32(ioErr);
            SetLastErrorMsg(L"Failed reading response header from PID %lu (err=%lu)",
                            static_cast<unsigned long>(pid), static_cast<unsigned long>(ioErr));
        } else if (outResp->magic != kRespMagic) {
            resultHr = E_UNEXPECTED;
            SetLastErrorMsg(L"Invalid response magic 0x%08lX from PID %lu",
                            static_cast<unsigned long>(outResp->magic), static_cast<unsigned long>(pid));
        } else if (FAILED(outResp->hr)) {
            resultHr = outResp->hr;
            if (req.mode == kModeProbeRefCnt && outResp->hr == HRESULT_FROM_WIN32(ERROR_INVALID_STATE)) {
                SetLastErrorMsg(L"Factory in PID %lu returns distinct COM instances on each call (not a singleton)",
                                static_cast<unsigned long>(pid));
            } else {
                SetLastErrorMsg(L"Target STA agent failed in PID %lu at stage %lu (hr=0x%08lX)",
                                static_cast<unsigned long>(pid), static_cast<unsigned long>(outResp->stage),
                                static_cast<unsigned long>(outResp->hr));
            }
        } else if (outResp->dataSize > 0) {
            if (!outPayloadBuf || outResp->dataSize > payloadBufCap) {
                resultHr = E_OUTOFMEMORY;
                SetLastErrorMsg(L"OBJREF payload size %lu exceeds cap %lu",
                                static_cast<unsigned long>(outResp->dataSize),
                                static_cast<unsigned long>(payloadBufCap));
            } else if (!ReadExactOverlapped(hPipe, outPayloadBuf, outResp->dataSize, hEvent, deadlineTick, &ioErr)) {
                resultHr = (ioErr == ERROR_TIMEOUT) ? RPC_E_TIMEOUT : HRESULT_FROM_WIN32(ioErr);
                SetLastErrorMsg(L"Failed reading OBJREF payload (%lu bytes) from PID %lu (err=%lu)",
                                static_cast<unsigned long>(outResp->dataSize),
                                static_cast<unsigned long>(pid), static_cast<unsigned long>(ioErr));
            } else if (!ValidateStandardDispatchObjRef(outPayloadBuf, outResp->dataSize)) {
                resultHr = E_ACCESSDENIED;
                SetLastErrorMsg(L"Rejected invalid or non-IDispatch OBJREF_STANDARD payload (%lu bytes) from PID %lu",
                                static_cast<unsigned long>(outResp->dataSize),
                                static_cast<unsigned long>(pid));
            } else {
                const uint8_t ackByte = kDeliveryAckByte;
                if (!WriteExactOverlapped(hPipe, &ackByte, 1, hEvent, deadlineTick, &ioErr)) {
                    resultHr = (ioErr == ERROR_TIMEOUT) ? RPC_E_TIMEOUT : HRESULT_FROM_WIN32(ioErr);
                    SetLastErrorMsg(L"Failed sending OBJREF delivery ACK to PID %lu (err=%lu)",
                                    static_cast<unsigned long>(pid), static_cast<unsigned long>(ioErr));
                }
            }
        }
    }

    // Immediate teardown + WM_NULL nudge so User32 unmaps the DLL promptly.
    CloseHandle(hPipe);
    CloseHandle(hEvent);
    UnhookWindowsHookEx(hHook);
    PostMessageW(targetHwnd, WM_NULL, 0, 0);

    return resultHr;
}

static HRESULT MarshalFromWindow(
    HWND targetHwnd,
    DWORD pid,
    DWORD tid,
    const BifrostTargetSpec* spec,
    DWORD timeoutMs,
    IDispatch** ppDisp
) {
    if (!ppDisp) {
        SetLastErrorMsg(L"ppDisp output pointer is null");
        return E_POINTER;
    }
    *ppDisp = nullptr;
    ClearLastErrorMsg();

    BifrostRequestPacket req;
    HRESULT hr = ValidateAndBuildRequest(spec, kModeMarshal, &req);
    if (FAILED(hr)) {
        return hr;
    }

    // Fail fast before creating pipe/hook if caller thread has not initialized COM.
    APTTYPE aptType = APTTYPE_CURRENT;
    APTTYPEQUALIFIER aptQual = APTTYPEQUALIFIER_NONE;
    hr = CoGetApartmentType(&aptType, &aptQual);
    if (FAILED(hr)) {
        SetLastErrorMsg(L"Caller thread has not initialized COM (call CoInitializeEx first)");
        return (hr == CO_E_NOTINITIALIZED) ? CO_E_NOTINITIALIZED : hr;
    }

    // Pre-allocate and lock stream buffer BEFORE sending 0xAC ACK so Host receives
    // OBJREF zero-copy directly into IStream without any post-ACK allocation or copy failure window.
    IStream* pStream = nullptr;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &pStream);
    if (FAILED(hr) || !pStream) {
        SetLastErrorMsg(L"CreateStreamOnHGlobal failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

    ULARGE_INTEGER preSz;
    preSz.QuadPart = kMaxObjRefBytes;
    hr = pStream->SetSize(preSz);
    if (FAILED(hr)) {
        pStream->Release();
        SetLastErrorMsg(L"IStream::SetSize pre-allocation failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
        return hr;
    }

    HGLOBAL hMem = nullptr;
    hr = GetHGlobalFromStream(pStream, &hMem);
    if (FAILED(hr) || !hMem) {
        pStream->Release();
        SetLastErrorMsg(L"GetHGlobalFromStream failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

    uint8_t* pBuf = static_cast<uint8_t*>(GlobalLock(hMem));
    if (!pBuf) {
        DWORD err = GetLastError();
        pStream->Release();
        SetLastErrorMsg(L"GlobalLock failed for OBJREF stream (err=%lu)", static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    hr = RunHostExchange(targetHwnd, pid, tid, req, timeoutMs, &resp, pBuf, kMaxObjRefBytes);
    GlobalUnlock(hMem);
    pBuf = nullptr;

    if (FAILED(hr)) {
        pStream->Release();
        return hr;
    }
    if (resp.dataSize == 0) {
        pStream->Release();
        SetLastErrorMsg(L"Target STA agent returned empty OBJREF for PID %lu",
                        static_cast<unsigned long>(pid));
        return E_UNEXPECTED;
    }

    ULARGE_INTEGER exactSz;
    exactSz.QuadPart = resp.dataSize;
    hr = pStream->SetSize(exactSz);
    if (FAILED(hr)) {
        pStream->Release();
        SetLastErrorMsg(L"IStream::SetSize trim failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
        return hr;
    }

    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    hr = pStream->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) {
        pStream->Release();
        SetLastErrorMsg(L"IStream::Seek failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
        return hr;
    }

    // CoUnmarshalInterface consumes/releases MSHLFLAGS_NORMAL marshal data on both success
    // and failure; do NOT call CoReleaseMarshalData afterward.
    IDispatch* pDisp = nullptr;
    hr = CoUnmarshalInterface(pStream, IID_IDispatch, reinterpret_cast<void**>(&pDisp));
    pStream->Release();
    if (FAILED(hr) || !pDisp) {
        SetLastErrorMsg(L"CoUnmarshalInterface failed for PID %lu (hr=0x%08lX)",
                        static_cast<unsigned long>(pid), static_cast<unsigned long>(hr));
        return FAILED(hr) ? hr : E_FAIL;
    }

    *ppDisp = pDisp;
    return S_OK;
}

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_moduleVerified = VerifySelfModuleName(hinstDLL);
        if (!g_moduleVerified) {
            return FALSE;
        }
        g_hModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

__declspec(dllexport) HRESULT __stdcall Bifrost_ConnectByHwnd(
    HWND hwnd,
    const BifrostTargetSpec* spec,
    DWORD timeoutMs,
    IDispatch** ppDisp
) {
    if (!ppDisp) {
        SetLastErrorMsg(L"ppDisp is null");
        return E_POINTER;
    }
    *ppDisp = nullptr;
    if (!hwnd || !IsWindow(hwnd)) {
        SetLastErrorMsg(L"Invalid HWND 0x%p", hwnd);
        return E_INVALIDARG;
    }

    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || tid == 0) {
        SetLastErrorMsg(L"GetWindowThreadProcessId failed for HWND 0x%p", hwnd);
        return E_INVALIDARG;
    }

    // Only upgrade to an ancestor window if it resides on the exact same (pid, tid).
    HWND targetHwnd = hwnd;
    HWND candidates[2] = { GetAncestor(hwnd, GA_ROOTOWNER), GetAncestor(hwnd, GA_ROOT) };
    for (size_t i = 0; i < 2u; ++i) {
        HWND anc = candidates[i];
        if (anc && anc != hwnd && IsWindow(anc)) {
            DWORD ancPid = 0;
            DWORD ancTid = GetWindowThreadProcessId(anc, &ancPid);
            if (ancPid == pid && ancTid == tid) {
                targetHwnd = anc;
                break;
            }
        }
    }

    return MarshalFromWindow(targetHwnd, pid, tid, spec, timeoutMs, ppDisp);
}

__declspec(dllexport) HRESULT __stdcall Bifrost_ConnectByPid(
    DWORD pid,
    const BifrostTargetSpec* spec,
    DWORD timeoutMs,
    IDispatch** ppDisp
) {
    if (!ppDisp) {
        SetLastErrorMsg(L"ppDisp is null");
        return E_POINTER;
    }
    *ppDisp = nullptr;
    if (pid == 0) {
        SetLastErrorMsg(L"Invalid PID 0");
        return E_INVALIDARG;
    }

    HWND targetHwnd = FindMainHwndByPid(pid);
    if (!targetHwnd) {
        SetLastErrorMsg(L"No visible top-level window or STA OleMainThreadWndClass found for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    DWORD actualPid = 0;
    DWORD tid = GetWindowThreadProcessId(targetHwnd, &actualPid);
    if (tid == 0 || actualPid != pid) {
        SetLastErrorMsg(L"Target window thread lookup failed for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE);
    }

    return MarshalFromWindow(targetHwnd, pid, tid, spec, timeoutMs, ppDisp);
}

__declspec(dllexport) HRESULT __stdcall Bifrost_ProbeRefCountByPid(
    DWORD pid,
    const BifrostTargetSpec* spec,
    DWORD timeoutMs,
    uint32_t* outR1,
    uint32_t* outR2,
    uint32_t* outR3,
    uint32_t* outR4
) {
    ClearLastErrorMsg();
    if (pid == 0) {
        SetLastErrorMsg(L"Invalid PID 0");
        return E_INVALIDARG;
    }

    BifrostRequestPacket req;
    HRESULT hr = ValidateAndBuildRequest(spec, kModeProbeRefCnt, &req);
    if (FAILED(hr)) {
        return hr;
    }

    HWND targetHwnd = FindMainHwndByPid(pid);
    if (!targetHwnd) {
        SetLastErrorMsg(L"No visible top-level window or STA OleMainThreadWndClass found for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    DWORD actualPid = 0;
    DWORD tid = GetWindowThreadProcessId(targetHwnd, &actualPid);
    if (tid == 0 || actualPid != pid) {
        SetLastErrorMsg(L"Target window thread lookup failed for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE);
    }

    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    hr = RunHostExchange(targetHwnd, pid, tid, req, timeoutMs, &resp, nullptr, 0);
    if (outR1) *outR1 = resp.diag1;
    if (outR2) *outR2 = resp.diag2;
    if (outR3) *outR3 = resp.diag3;
    if (outR4) *outR4 = resp.diag4;
    return hr;
}

__declspec(dllexport) void __stdcall Bifrost_GetLastErrorMsg(
    wchar_t* buf,
    int bufLen
) {
    if (!buf || bufLen <= 0) {
        return;
    }
    DWORD tid = GetCurrentThreadId();
    AcquireSRWLockShared(&g_errLock);
    const ErrSlot* match = nullptr;
    const ErrSlot* latest = nullptr;
    for (size_t i = 0; i < kErrSlotCount; ++i) {
        if (g_errSlots[i].tid == tid) {
            match = &g_errSlots[i];
            break;
        }
        if (g_errSlots[i].seq > 0 && (!latest || g_errSlots[i].seq > latest->seq)) {
            latest = &g_errSlots[i];
        }
    }
    const ErrSlot* chosen = match ? match : latest;
    if (chosen) {
        wcsncpy(buf, chosen->msg, static_cast<size_t>(bufLen - 1));
        buf[bufLen - 1] = L'\0';
    } else {
        buf[0] = L'\0';
    }
    ReleaseSRWLockShared(&g_errLock);
}

} // extern "C"
