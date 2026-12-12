#Requires AutoHotkey v2.0
; Copyright (c) 2026 zedeeee
; SPDX-License-Identifier: Apache-2.0
#SingleInstance Force

#Include ..\bindings\ahk\Bifrost.ahk

; Generic vendor-neutral ABI, anti-rename integrity, and timeout circuit-breaker test suite

logPath := A_Args.Length >= 1 ? A_Args[1] : (A_ScriptDir . "\..\scratch\test_abi.log")
SplitPath(logPath, , &logDir)
if !DirExist(logDir)
    DirCreate(logDir)
try FileDelete(logPath)

Log(msg) {
    global logPath
    FileAppend(msg . "`r`n", logPath, "UTF-8")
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

myGui.Destroy()
Log(Format("[SUMMARY] failures={}", failures))
ExitApp(failures == 0 ? 0 : 1)
