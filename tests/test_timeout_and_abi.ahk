#Requires AutoHotkey v2.0
; Copyright (c) 2026 zedeeee
; SPDX-License-Identifier: Apache-2.0
#SingleInstance Force

#Include ..\bindings\ahk\Bifrost.ahk

; Generic vendor-neutral ABI, anti-rename integrity, and timeout circuit-breaker test suite

HandleFatalError(err, mode) {
    try FileAppend("[FATAL] " . err.Message . " (file:" . err.File . " line:" . err.Line . ")`r`n", "*", "UTF-8")
    ExitApp(1)
    return 1
}
OnError(HandleFatalError)

logPath := A_Args.Length >= 1 ? A_Args[1] : (A_ScriptDir . "\..\scratch\test_abi_" . DllCall("GetCurrentProcessId", "UInt") . ".log")
SplitPath(logPath, , &logDir)
if !DirExist(logDir)
    DirCreate(logDir)
try FileDelete(logPath)

Log(msg) {
    global logPath
    line := msg . "`r`n"
    try FileAppend(line, "*", "UTF-8")
    loop 5 {
        try {
            FileAppend(line, logPath, "UTF-8")
            break
        } catch {
            if (A_Index < 5)
                Sleep(20)
        }
    }
}

QPC() {
    static freq := (DllCall("QueryPerformanceFrequency", "Int64*", &f := 0), f)
    DllCall("QueryPerformanceCounter", "Int64*", &c := 0)
    return (c * 1000.0) / freq
}

dllPath := A_ScriptDir . "\..\build\Bifrost64.dll"
bridge := BifrostBridge(dllPath, "NonExistentRealm.dll", "GetRealmSingleton", BifrostBridge.FLAG_BORROWED_PTR, 300)

failures := 0
AssertEq(label, actual, expected) {
    global failures
    ok := (actual == expected)
    Log(Format("[{}] {} actual={} expected={}", ok ? "PASS" : "FAIL", label, actual, expected))
    if !ok
        failures += 1
}

; 0. Renamed binary copy MUST be refused by DllMain (LoadLibraryW returns 0)
renamedDll := logDir . "\NotBifrost64.dll"
FileCopy(dllPath, renamedDll, true)
hRenamed := DllCall("LoadLibraryW", "Str", renamedDll, "Ptr")
lastErr := A_LastError
if (hRenamed)
    DllCall("FreeLibrary", "Ptr", hRenamed)
try FileDelete(renamedDll)
AssertEq("RenamedDllRejected", hRenamed == 0 ? "REJECTED" : "LOADED", "REJECTED")
Log(Format("[INFO] Renamed LoadLibraryW err={}", lastErr))

; 1. Null spec -> E_INVALIDARG (0x80070057)
pDisp := 0
myGui := Gui("+ToolWindow", "BifrostTestDummy")
myGui.Show("x-32000 y-32000 w120 h120 NoActivate")

hrNullSpec := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", myGui.Hwnd, "Ptr", 0, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("NullSpec", Format("0x{:08X}", hrNullSpec), "0x80070057")

; 2. Wrong signature -> E_ACCESSDENIED (0x80070005)
badSigSpec := Buffer(32, 0)
NumPut("UInt64", 0x00414B4546414645, badSigSpec, 0)
NumPut("UInt", 32, badSigSpec, 8)
NumPut("UInt", 1, badSigSpec, 12)
NumPut("Ptr", bridge._mod_buf.Ptr, badSigSpec, 16)
NumPut("Ptr", bridge._sym_buf.Ptr, badSigSpec, 24)
hrBadSig := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", myGui.Hwnd, "Ptr", badSigSpec.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("WrongSignature", Format("0x{:08X}", hrBadSig), "0x80070005")

; 3. Invalid PID -> ERROR_NOT_FOUND (0x80070490)
hrBadPid := DllCall(dllPath . "\Bifrost_ConnectByPid", "UInt", 999999, "Ptr", bridge._spec_buf.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("InvalidPid", Format("0x{:08X}", hrBadPid), "0x80070490")

; 4. Invalid HWND -> E_INVALIDARG (0x80070057)
hrBadHwnd := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", 0x123456, "Ptr", bridge._spec_buf.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("InvalidHwnd", Format("0x{:08X}", hrBadHwnd), "0x80070057")

; 5. Conflicting flags (BORROWED | ADDREFED) -> E_INVALIDARG (0x80070057)
badSpec := Buffer(32, 0)
NumPut("UInt64", BifrostBridge.SPEC_SIGNATURE, badSpec, 0)
NumPut("UInt", 32, badSpec, 8)
NumPut("UInt", 3, badSpec, 12)
NumPut("Ptr", bridge._mod_buf.Ptr, badSpec, 16)
NumPut("Ptr", bridge._sym_buf.Ptr, badSpec, 24)
hrBadFlags := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", myGui.Hwnd, "Ptr", badSpec.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("ConflictingFlags", Format("0x{:08X}", hrBadFlags), "0x80070057")

; 6. Blocked STA thread timeout -> RPC_E_TIMEOUT (0x8001011F) in ~300ms
t0 := QPC()
hrTimeout := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", myGui.Hwnd, "Ptr", bridge._spec_buf.Ptr, "UInt", 300, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
dt := QPC() - t0
AssertEq("BlockedThreadTimeoutHR", Format("0x{:08X}", hrTimeout), "0x8001011F")
Log(Format("[INFO] Timeout elapsed={:.1f}ms err='{}'", dt, bridge.get_last_error()))
if (dt < 250 || dt > 700) {
    Log("[FAIL] Timeout duration out of expected window (250..700ms)")
    failures += 1
}

; 7. Unknown/illegal flag bit (0x8000) -> E_INVALIDARG (0x80070057)
unkFlagSpec := Buffer(32, 0)
NumPut("UInt64", BifrostBridge.SPEC_SIGNATURE, unkFlagSpec, 0)
NumPut("UInt", 32, unkFlagSpec, 8)
NumPut("UInt", 0x8000, unkFlagSpec, 12)
NumPut("Ptr", bridge._mod_buf.Ptr, unkFlagSpec, 16)
NumPut("Ptr", bridge._sym_buf.Ptr, unkFlagSpec, 24)
hrUnkFlags := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", myGui.Hwnd, "Ptr", unkFlagSpec.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("UnknownFlagBit", Format("0x{:08X}", hrUnkFlags), "0x80070057")

; 8. Valid FLAG_ALLOW_LOW_IL accepted by spec validator (ProbeRefCount on missing PID reaches ERROR_NOT_FOUND)
lowIlSpec := Buffer(32, 0)
NumPut("UInt64", BifrostBridge.SPEC_SIGNATURE, lowIlSpec, 0)
NumPut("UInt", 32, lowIlSpec, 8)
NumPut("UInt", BifrostBridge.FLAG_BORROWED_PTR | BifrostBridge.FLAG_ALLOW_LOW_IL, lowIlSpec, 12)
NumPut("Ptr", bridge._mod_buf.Ptr, lowIlSpec, 16)
NumPut("Ptr", bridge._sym_buf.Ptr, lowIlSpec, 24)
r1 := 0, r2 := 0, r3 := 0, r4 := 0
hrLowIlProbe := DllCall(bridge._fn_probe_refcnt, "UInt", 999999, "Ptr", lowIlSpec.Ptr, "UInt", 200,
    "UInt*", &r1, "UInt*", &r2, "UInt*", &r3, "UInt*", &r4, "Int") & 0xFFFFFFFF
AssertEq("AllowLowIlFlagValid", Format("0x{:08X}", hrLowIlProbe), "0x80070490")

; 9. BifrostBridge cached function pointers, get_last_error(), safe invalid HWND, and clear_dead()
fnBoundOk := (bridge._fn_connect_hwnd != 0 && bridge._fn_connect_pid != 0 && bridge._fn_probe_refcnt != 0 && bridge._fn_get_last_err != 0)
AssertEq("BridgeFnPtrsCached", fnBoundOk ? "OK" : "MISSING", "OK")

probeRes := bridge.probe_refcount(999999, 200)
AssertEq("BridgeProbeViaFnPtr", Format("0x{:08X}", probeRes.hr), "0x80070490")
AssertEq("BridgeProbeErrNonEmpty", StrLen(probeRes.err) > 0 ? "NONEMPTY" : "EMPTY", "NONEMPTY")

invalidHwndProxy := bridge.get_by_hwnd(0x123456, 200)
AssertEq("BridgeInvalidHwndNoThrow", invalidHwndProxy == "" ? "EMPTY" : "NONEMPTY", "EMPTY")

selfTimeoutProxy := bridge.get_by_hwnd(myGui.Hwnd, 200)
AssertEq("BridgeConnectByHwndViaFnPtr", selfTimeoutProxy == "" ? "EMPTY" : "NONEMPTY", "EMPTY")
lastErrMsg := bridge.get_last_error()
AssertEq("BridgeGetLastErrorAfterTimeout", InStr(lastErrMsg, "Timed out") > 0 ? "HAS_TIMEOUT" : "MISSING", "HAS_TIMEOUT")

bridge._cache[999999] := { proxy: "", ctime: 12345 }
bridge.clear_dead()
AssertEq("BridgeClearDeadEvictsStale", bridge._cache.Has(999999) ? "STILL_CACHED" : "EVICTED", "EVICTED")

tmpBridge := BifrostBridge(dllPath, "NonExistentRealm.dll", "GetRealmSingleton", BifrostBridge.FLAG_BORROWED_PTR | BifrostBridge.FLAG_ALLOW_LOW_IL, 200)
tmpBridge := ""

myGui.Destroy()
Log(Format("[SUMMARY] failures={}", failures))
ExitApp(failures == 0 ? 0 : 1)
