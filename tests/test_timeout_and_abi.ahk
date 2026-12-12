#Requires AutoHotkey v2.0
#SingleInstance Force

#Include ..\bindings\ahk\Bifrost.ahk

; Generic vendor-neutral ABI & timeout circuit-breaker self-test for Bifrost64.dll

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

; 1. Null spec -> E_INVALIDARG (0x80070057)
pDisp := 0
myGui := Gui("+ToolWindow", "BifrostTestDummy")
myGui.Show("x-32000 y-32000 w120 h120 NoActivate")

hrNullSpec := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", myGui.Hwnd, "Ptr", 0, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("NullSpec", Format("0x{:08X}", hrNullSpec), "0x80070057")

; 2. Invalid PID -> ERROR_NOT_FOUND (0x80070490)
hrBadPid := DllCall(dllPath . "\Bifrost_ConnectByPid", "UInt", 999999, "Ptr", bridge._spec_buf.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("InvalidPid", Format("0x{:08X}", hrBadPid), "0x80070490")

; 3. Invalid HWND -> E_INVALIDARG (0x80070057)
hrBadHwnd := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", 0x123456, "Ptr", bridge._spec_buf.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("InvalidHwnd", Format("0x{:08X}", hrBadHwnd), "0x80070057")

; 4. Conflicting flags (BORROWED | ADDREFED) -> E_INVALIDARG (0x80070057)
badSpec := Buffer(24, 0)
NumPut("UInt", 24, badSpec, 0)
NumPut("UInt", 3, badSpec, 4)
NumPut("Ptr", bridge._mod_buf.Ptr, badSpec, 8)
NumPut("Ptr", bridge._sym_buf.Ptr, badSpec, 16)
hrBadFlags := DllCall(dllPath . "\Bifrost_ConnectByHwnd", "Ptr", myGui.Hwnd, "Ptr", badSpec.Ptr, "UInt", 200, "Ptr*", &pDisp, "Int") & 0xFFFFFFFF
AssertEq("ConflictingFlags", Format("0x{:08X}", hrBadFlags), "0x80070057")

; 5. Blocked STA thread timeout -> RPC_E_TIMEOUT (0x8001011F) in ~300ms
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
