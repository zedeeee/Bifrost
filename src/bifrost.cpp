// Copyright (c) 2026 zedeeee
// SPDX-License-Identifier: Apache-2.0
//
// bifrost.cpp
// Bifrost64.dll - Minimal Win64 STA COM apartment crossing bridge.
// Single-binary Host + Agent communicating over a bounded Overlapped Duplex Named Pipe.
// Zero non-system runtime dependencies (no libstdc++, no libwinpthread, no exceptions/RTTI).

#include "../include/bifrost.h"
#include <sddl.h>
#include <string.h>
#include <wchar.h>

namespace {

static const uint32_t kReqMagic         = 0x51524642u; // 'BFRQ'
static const uint32_t kRespMagic        = 0x53524642u; // 'BFRS'
static const uint32_t kMaxObjRefBytes   = 65536u;
static const DWORD    kDefaultTimeoutMs = 1500u;
static const size_t   kMaxModuleChars   = 128u;
static const size_t   kMaxSymbolChars   = 256u;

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

typedef HRESULT (__stdcall *PFN_SingletonFactory)(IUnknown** ppUnk);

static HMODULE       g_hModule     = nullptr;
static SRWLOCK       g_errLock     = SRWLOCK_INIT;
static wchar_t       g_lastErr[512] = { 0 };
static volatile LONG g_nonceSeq    = 0;
static volatile LONG g_inFlight    = 0;
static volatile LONG g_lastNonce   = 0;
static volatile LONG g_triggerMsg  = 0;

static bool VerifySelfModuleName(HMODULE hMod) {
    if (!hMod) {
        return false;
    }
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(hMod, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }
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

static void SetLastErrorMsg(const wchar_t* fmt, ...) {
    wchar_t tmp[512];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf(tmp, 511, fmt, args);
    va_end(args);
    tmp[511] = L'\0';

    AcquireSRWLockExclusive(&g_errLock);
    wcsncpy(g_lastErr, tmp, 511);
    g_lastErr[511] = L'\0';
    ReleaseSRWLockExclusive(&g_errLock);
}

static void ClearLastErrorMsg() {
    AcquireSRWLockExclusive(&g_errLock);
    g_lastErr[0] = L'\0';
    ReleaseSRWLockExclusive(&g_errLock);
}

static void BuildPipeName(wchar_t* buf, size_t cch, DWORD pid, uint32_t nonce) {
    _snwprintf(buf, cch - 1, L"\\\\.\\pipe\\BifrostSta_%lu_%08lX",
               static_cast<unsigned long>(pid), static_cast<unsigned long>(nonce));
    buf[cch - 1] = L'\0';
}

// Synchronous exact pipe I/O used on the short-lived Agent side (inside target STA thread).
static bool ReadAllSync(HANDLE hPipe, void* buf, DWORD len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        DWORD got = 0;
        if (!ReadFile(hPipe, p + total, len - total, &got, nullptr) || got == 0) {
            return false;
        }
        total += got;
    }
    return true;
}

static bool WriteAllSync(HANDLE hPipe, const void* data, DWORD len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    DWORD total = 0;
    while (total < len) {
        DWORD written = 0;
        if (!WriteFile(hPipe, p + total, len - total, &written, nullptr) || written == 0) {
            return false;
        }
        total += written;
    }
    return true;
}

// Overlapped exact pipe I/O with strict deadline enforcement used on the Host side.
static bool WriteExactOverlapped(
    HANDLE hPipe,
    const void* buf,
    DWORD len,
    HANDLE hEvent,
    DWORD deadlineTick,
    DWORD* outWinErr
) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        DWORD now = GetTickCount();
        DWORD rem = (deadlineTick > now) ? (deadlineTick - now) : 0;
        if (rem == 0) {
            if (outWinErr) *outWinErr = ERROR_TIMEOUT;
            return false;
        }

        ResetEvent(hEvent);
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof(ov));
        ov.hEvent = hEvent;

        DWORD chunk = 0;
        BOOL ok = WriteFile(hPipe, p + total, len - total, &chunk, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                DWORD waitRes = WaitForSingleObject(hEvent, rem);
                if (waitRes != WAIT_OBJECT_0) {
                    CancelIoEx(hPipe, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                    if (outWinErr) *outWinErr = ERROR_TIMEOUT;
                    return false;
                }
                if (!GetOverlappedResult(hPipe, &ov, &chunk, FALSE)) {
                    if (outWinErr) *outWinErr = GetLastError();
                    return false;
                }
            } else {
                if (outWinErr) *outWinErr = err;
                return false;
            }
        }
        if (chunk == 0) {
            if (outWinErr) *outWinErr = ERROR_BROKEN_PIPE;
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
    DWORD deadlineTick,
    DWORD* outWinErr
) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        DWORD now = GetTickCount();
        DWORD rem = (deadlineTick > now) ? (deadlineTick - now) : 0;
        if (rem == 0) {
            if (outWinErr) *outWinErr = ERROR_TIMEOUT;
            return false;
        }

        ResetEvent(hEvent);
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof(ov));
        ov.hEvent = hEvent;

        DWORD chunk = 0;
        BOOL ok = ReadFile(hPipe, p + total, len - total, &chunk, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                DWORD waitRes = WaitForSingleObject(hEvent, rem);
                if (waitRes != WAIT_OBJECT_0) {
                    CancelIoEx(hPipe, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                    if (outWinErr) *outWinErr = ERROR_TIMEOUT;
                    return false;
                }
                if (!GetOverlappedResult(hPipe, &ov, &chunk, FALSE)) {
                    if (outWinErr) *outWinErr = GetLastError();
                    return false;
                }
            } else {
                if (outWinErr) *outWinErr = err;
                return false;
            }
        }
        if (chunk == 0) {
            if (outWinErr) *outWinErr = ERROR_BROKEN_PIPE;
            return false;
        }
        total += chunk;
    }
    return true;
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
    if (outHr) *outHr = S_OK;
    return reinterpret_cast<PFN_SingletonFactory>(reinterpret_cast<void*>(proc));
}

static bool SendResponseOnPipe(
    HANDLE hPipe,
    const BifrostResponseHeader& resp,
    const void* payload,
    DWORD payloadLen
) {
    bool ok = WriteAllSync(hPipe, &resp, sizeof(resp));
    if (ok && payload && payloadLen > 0) {
        ok = WriteAllSync(hPipe, payload, payloadLen);
    }
    if (ok) {
        FlushFileBuffers(hPipe);
    }
    return ok;
}

static void AgentHandleProbe(HANDLE hPipe, const BifrostRequestPacket& req) {
    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    resp.magic = kRespMagic;
    resp.stage = 1;

    HRESULT hr = S_OK;
    PFN_SingletonFactory fn = ResolveTargetFactory(req.moduleName, req.factorySymbol, &hr);
    if (!fn) {
        resp.hr = hr;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    resp.stage = 2;
    IUnknown* pUnk1 = nullptr;
    hr = fn(&pUnk1);
    if (FAILED(hr) || !pUnk1) {
        resp.hr = FAILED(hr) ? hr : E_POINTER;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    ULONG r1 = pUnk1->AddRef();
    ULONG r2 = pUnk1->Release();

    resp.stage = 3;
    IUnknown* pUnk2 = nullptr;
    hr = fn(&pUnk2);
    if (FAILED(hr) || !pUnk2) {
        resp.hr    = FAILED(hr) ? hr : E_POINTER;
        resp.diag1 = r1;
        resp.diag2 = r2;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    ULONG r3 = pUnk2->AddRef();
    ULONG r4 = pUnk2->Release();

    // Self-balance if factory increments refcount on each invocation.
    if (pUnk2 == pUnk1 && r3 == r1 + 1) {
        pUnk2->Release();
        pUnk1->Release();
    }

    resp.hr    = S_OK;
    resp.stage = 4;
    resp.diag1 = r1;
    resp.diag2 = r2;
    resp.diag3 = r3;
    resp.diag4 = r4;
    SendResponseOnPipe(hPipe, resp, nullptr, 0);
}

static void AgentHandleMarshal(HANDLE hPipe, const BifrostRequestPacket& req) {
    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    resp.magic = kRespMagic;
    resp.stage = 1;

    HRESULT hr = S_OK;
    PFN_SingletonFactory fn = ResolveTargetFactory(req.moduleName, req.factorySymbol, &hr);
    if (!fn) {
        resp.hr = hr;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    resp.stage = 2;
    IUnknown* pUnk = nullptr;
    hr = fn(&pUnk);
    if (FAILED(hr) || !pUnk) {
        resp.hr = FAILED(hr) ? hr : E_POINTER;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    resp.stage = 3;
    IDispatch* pDisp = nullptr;
    hr = pUnk->QueryInterface(IID_IDispatch, reinterpret_cast<void**>(&pDisp));
    if ((req.flags & BIFROST_FLAG_ADDREFED_PTR) != 0) {
        pUnk->Release();
    }
    pUnk = nullptr;

    if (FAILED(hr) || !pDisp) {
        resp.hr = FAILED(hr) ? hr : E_NOINTERFACE;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    resp.stage = 4;
    IStream* pStream = nullptr;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &pStream);
    if (FAILED(hr) || !pStream) {
        pDisp->Release();
        resp.hr = FAILED(hr) ? hr : E_OUTOFMEMORY;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    resp.stage = 5;
    hr = CoMarshalInterface(
        pStream,
        IID_IDispatch,
        pDisp,
        MSHCTX_LOCAL,
        nullptr,
        MSHLFLAGS_NORMAL
    );
    pDisp->Release();
    pDisp = nullptr;

    if (FAILED(hr)) {
        pStream->Release();
        resp.hr = hr;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
        return;
    }

    resp.stage = 6;
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    ULARGE_INTEGER curPos;
    curPos.QuadPart = 0;
    hr = pStream->Seek(zero, STREAM_SEEK_CUR, &curPos);

    HGLOBAL hMem = nullptr;
    if (SUCCEEDED(hr)) {
        hr = GetHGlobalFromStream(pStream, &hMem);
    }

    bool sentOk = false;
    if (SUCCEEDED(hr) && hMem && curPos.QuadPart > 0 && curPos.QuadPart <= kMaxObjRefBytes) {
        void* pData = GlobalLock(hMem);
        if (pData) {
            resp.hr       = S_OK;
            resp.dataSize = static_cast<uint32_t>(curPos.LowPart);
            resp.stage    = 7;
            sentOk = SendResponseOnPipe(hPipe, resp, pData, resp.dataSize);
            GlobalUnlock(hMem);
        } else {
            resp.hr = HRESULT_FROM_WIN32(GetLastError());
            SendResponseOnPipe(hPipe, resp, nullptr, 0);
        }
    } else {
        resp.hr = FAILED(hr) ? hr : E_UNEXPECTED;
        SendResponseOnPipe(hPipe, resp, nullptr, 0);
    }

    // Roll back COM stub reference if the marshaled OBJREF could not be delivered.
    if (!sentOk) {
        pStream->Seek(zero, STREAM_SEEK_SET, nullptr);
        CoReleaseMarshalData(pStream);
    }

    pStream->Release();
}

static void ExecuteAgentTransaction(uint32_t nonce) {
    wchar_t pipeName[128];
    BuildPipeName(pipeName, 128, GetCurrentProcessId(), nonce);

    HANDLE hPipe = CreateFileW(
        pipeName,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr
    );
    if (hPipe == INVALID_HANDLE_VALUE) {
        return;
    }

    BifrostRequestPacket req;
    ZeroMemory(&req, sizeof(req));
    if (ReadAllSync(hPipe, &req, sizeof(req)) && req.magic == kReqMagic) {
        req.moduleName[kMaxModuleChars - 1]    = L'\0';
        req.factorySymbol[kMaxSymbolChars - 1] = '\0';

        if (req.mode == kModeProbeRefCnt) {
            AgentHandleProbe(hPipe, req);
        } else if (req.mode == kModeMarshal) {
            AgentHandleMarshal(hPipe, req);
        }
    }

    CloseHandle(hPipe);
}

static LRESULT CALLBACK GetMsgProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && (wParam & PM_REMOVE) && lParam != 0) {
        MSG* pMsg = reinterpret_cast<MSG*>(lParam);
        UINT triggerMsg = GetTriggerMessage();
        if (triggerMsg != 0 && pMsg->message == triggerMsg) {
            uint32_t nonce = static_cast<uint32_t>(pMsg->wParam);

            // Consume synthetic message before dispatching to target WndProc.
            pMsg->message = WM_NULL;
            pMsg->wParam  = 0;
            pMsg->lParam  = 0;

            if (VerifySelfModuleName(g_hModule) && nonce != 0 &&
                InterlockedExchange(&g_lastNonce, static_cast<LONG>(nonce)) != static_cast<LONG>(nonce)) {
                if (InterlockedCompareExchange(&g_inFlight, 1, 0) == 0) {
                    ExecuteAgentTransaction(nonce);
                    InterlockedExchange(&g_inFlight, 0);
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

struct FindWndCtx {
    DWORD targetPid;
    HWND  bestHwnd;
    int   bestScore;
};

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
    ctx.targetPid = pid;
    ctx.bestHwnd  = nullptr;
    ctx.bestScore = 0;
    EnumWindows(EnumMainWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.bestHwnd;
}

static HRESULT ValidateAndBuildRequest(
    const BifrostTargetSpec* spec,
    RequestMode mode,
    BifrostRequestPacket* outReq
) {
    if (!VerifySelfModuleName(g_hModule)) {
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
    if ((spec->flags & BIFROST_FLAG_BORROWED_PTR) && (spec->flags & BIFROST_FLAG_ADDREFED_PTR)) {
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
    HWND rootHwnd,
    DWORD pid,
    DWORD tid,
    const BifrostRequestPacket& req,
    DWORD timeoutMs,
    BifrostResponseHeader* outResp,
    uint8_t* outPayloadBuf,
    uint32_t payloadBufCap
) {
    if (timeoutMs == 0) {
        timeoutMs = kDefaultTimeoutMs;
    }

    UINT triggerMsg = GetTriggerMessage();
    if (triggerMsg == 0) {
        DWORD err = GetLastError();
        SetLastErrorMsg(L"RegisterWindowMessageW failed (err=%lu)", static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    LONG seq = InterlockedIncrement(&g_nonceSeq);
    uint32_t nonce = (GetTickCount() ^ (static_cast<uint32_t>(seq) * 2654435761u)) | 1u;

    wchar_t pipeName[128];
    BuildPipeName(pipeName, 128, pid, nonce);

    // Permit Medium/Low IL target process to connect even when caller is Elevated.
    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    PSECURITY_DESCRIPTOR pSd = nullptr;
    LPSECURITY_ATTRIBUTES pSa = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GRGW;;;AU)S:(ML;;NW;;;LW)",
            SDDL_REVISION_1,
            &pSd,
            nullptr)) {
        sa.lpSecurityDescriptor = pSd;
        pSa = &sa;
    }

    HANDLE hPipe = CreateNamedPipeW(
        pipeName,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1,
        8192,
        8192,
        timeoutMs,
        pSa
    );
    if (pSd) {
        LocalFree(pSd);
        pSd = nullptr;
    }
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
        SetLastErrorMsg(L"SetWindowsHookExW failed for PID %lu TID %lu (err=%lu)",
                        static_cast<unsigned long>(pid), static_cast<unsigned long>(tid),
                        static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    DWORD deadlineTick = GetTickCount() + timeoutMs;

    if (!PostMessageW(rootHwnd, triggerMsg, static_cast<WPARAM>(nonce), 0)) {
        DWORD err = GetLastError();
        UnhookWindowsHookEx(hHook);
        if (pendingConn) {
            CancelIoEx(hPipe, &ovConn);
            DWORD dummy = 0;
            GetOverlappedResult(hPipe, &ovConn, &dummy, TRUE);
        }
        CloseHandle(hEvent);
        CloseHandle(hPipe);
        SetLastErrorMsg(L"PostMessageW failed for HWND 0x%p (err=%lu)",
                        rootHwnd, static_cast<unsigned long>(err));
        return HRESULT_FROM_WIN32(err);
    }

    HRESULT resultHr = S_OK;

    if (pendingConn) {
        DWORD now = GetTickCount();
        DWORD rem = (deadlineTick > now) ? (deadlineTick - now) : 0;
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
            SetLastErrorMsg(L"Target STA agent failed in PID %lu at stage %lu (hr=0x%08lX)",
                            static_cast<unsigned long>(pid), static_cast<unsigned long>(outResp->stage),
                            static_cast<unsigned long>(outResp->hr));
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
            }
        }
    }

    // Immediate teardown + WM_NULL nudge so User32 unmaps the DLL promptly.
    CloseHandle(hPipe);
    CloseHandle(hEvent);
    UnhookWindowsHookEx(hHook);
    PostMessageW(rootHwnd, WM_NULL, 0, 0);

    return resultHr;
}

static HRESULT MarshalFromWindow(
    HWND rootHwnd,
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

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, kMaxObjRefBytes);
    if (!hMem) {
        SetLastErrorMsg(L"GlobalAlloc failed for OBJREF buffer");
        return E_OUTOFMEMORY;
    }

    uint8_t* pBuf = static_cast<uint8_t*>(GlobalLock(hMem));
    if (!pBuf) {
        GlobalFree(hMem);
        SetLastErrorMsg(L"GlobalLock failed for OBJREF buffer");
        return E_OUTOFMEMORY;
    }

    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    hr = RunHostExchange(rootHwnd, pid, tid, req, timeoutMs, &resp, pBuf, kMaxObjRefBytes);
    GlobalUnlock(hMem);

    if (FAILED(hr)) {
        GlobalFree(hMem);
        return hr;
    }
    if (resp.dataSize == 0) {
        GlobalFree(hMem);
        SetLastErrorMsg(L"Target STA agent returned empty OBJREF for PID %lu",
                        static_cast<unsigned long>(pid));
        return E_UNEXPECTED;
    }

    HGLOBAL hExact = GlobalReAlloc(hMem, resp.dataSize, GMEM_MOVEABLE);
    if (hExact) {
        hMem = hExact;
    }

    IStream* pStream = nullptr;
    hr = CreateStreamOnHGlobal(hMem, TRUE, &pStream);
    if (FAILED(hr) || !pStream) {
        GlobalFree(hMem);
        SetLastErrorMsg(L"CreateStreamOnHGlobal failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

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
        if (!VerifySelfModuleName(hinstDLL)) {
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

    HWND rootHwnd = GetAncestor(hwnd, GA_ROOTOWNER);
    if (!rootHwnd) rootHwnd = GetAncestor(hwnd, GA_ROOT);
    if (!rootHwnd) rootHwnd = hwnd;

    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(rootHwnd, &pid);
    if (pid == 0 || tid == 0) {
        SetLastErrorMsg(L"GetWindowThreadProcessId failed for HWND 0x%p", rootHwnd);
        return E_INVALIDARG;
    }

    return MarshalFromWindow(rootHwnd, pid, tid, spec, timeoutMs, ppDisp);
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

    HWND rootHwnd = FindMainHwndByPid(pid);
    if (!rootHwnd) {
        SetLastErrorMsg(L"No visible top-level window found for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    DWORD actualPid = 0;
    DWORD tid = GetWindowThreadProcessId(rootHwnd, &actualPid);
    if (tid == 0 || actualPid != pid) {
        SetLastErrorMsg(L"Target window thread lookup failed for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE);
    }

    return MarshalFromWindow(rootHwnd, pid, tid, spec, timeoutMs, ppDisp);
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

    HWND rootHwnd = FindMainHwndByPid(pid);
    if (!rootHwnd) {
        SetLastErrorMsg(L"No visible top-level window found for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    DWORD actualPid = 0;
    DWORD tid = GetWindowThreadProcessId(rootHwnd, &actualPid);
    if (tid == 0 || actualPid != pid) {
        SetLastErrorMsg(L"Target window thread lookup failed for PID %lu",
                        static_cast<unsigned long>(pid));
        return HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE);
    }

    BifrostResponseHeader resp;
    ZeroMemory(&resp, sizeof(resp));
    hr = RunHostExchange(rootHwnd, pid, tid, req, timeoutMs, &resp, nullptr, 0);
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
    AcquireSRWLockShared(&g_errLock);
    wcsncpy(buf, g_lastErr, static_cast<size_t>(bufLen - 1));
    buf[bufLen - 1] = L'\0';
    ReleaseSRWLockShared(&g_errLock);
}

} // extern "C"
