#Requires AutoHotkey v2.0
#SingleInstance Force

#Include ..\bindings\ahk\Bifrost.ahk

; Bifrost AHK v2 x64 最小测试 Demo
; 用法:
;   AutoHotkey64.exe examples\demo_connect.ahk <PID> <MODULE_NAME> <FACTORY_SYMBOL> [FLAGS] [TIMEOUT_MS]
; 示例:
;   AutoHotkey64.exe examples\demo_connect.ahk 12345 RealmCore.dll GetRealmSingleton 1 1500

; 不传参时使用下方默认配置（按需修改）
DEFAULT_PID := 0
DEFAULT_MODULE := "RealmCore.dll"
DEFAULT_SYMBOL := "GetRealmSingleton"
DEFAULT_FLAGS := BifrostBridge.FLAG_BORROWED_PTR ; 1=BORROWED, 2=ADDREFED
DEFAULT_TIMEOUT := 1500

targetPid := A_Args.Length >= 1 ? Integer(A_Args[1]) : DEFAULT_PID
moduleName := A_Args.Length >= 2 ? A_Args[2] : DEFAULT_MODULE
factorySym := A_Args.Length >= 3 ? A_Args[3] : DEFAULT_SYMBOL
flags := A_Args.Length >= 4 ? Integer(A_Args[4]) : DEFAULT_FLAGS
timeoutMs := A_Args.Length >= 5 ? Integer(A_Args[5]) : DEFAULT_TIMEOUT

if (targetPid <= 0) {
    MsgBox("请传入目标 PID，或在脚本顶部设置 DEFAULT_PID。`n`n用法:`nAutoHotkey64.exe examples\demo_connect.ahk <PID> <MODULE_NAME> <FACTORY_SYMBOL> [FLAGS] [TIMEOUT_MS]", "Bifrost Demo", "Icon!")
    ExitApp(2)
}

if !ProcessExist(targetPid) {
    MsgBox("目标进程不存在: PID=" . targetPid, "Bifrost Demo", "Iconx")
    ExitApp(2)
}

dllPath := A_ScriptDir . "\..\build\Bifrost64.dll"
if !FileExist(dllPath) {
    MsgBox("找不到 Bifrost64.dll:`n" . dllPath, "Bifrost Demo", "Iconx")
    ExitApp(2)
}

try {
    bridge := BifrostBridge(dllPath, moduleName, factorySym, flags, timeoutMs)
} catch Error as e {
    MsgBox("初始化 BifrostBridge 失败:`n" . e.Message, "Bifrost Demo", "Iconx")
    ExitApp(1)
}

proxy := bridge.get_by_pid(targetPid, timeoutMs)
if !proxy {
    errMsg := bridge.get_last_error()
    MsgBox("获取 COM 接口失败 (PID=" . targetPid . "):`n" . (errMsg != "" ? errMsg : "未知错误"), "Bifrost Demo", "Iconx")
    ExitApp(1)
}

comType := ""
try comType := ComObjType(proxy, "Name")
comPtr := 0
try comPtr := ComObjValue(proxy)

info := "成功获取 COM 接口`n"
    . "PID: " . targetPid . "`n"
    . "Type: " . (comType != "" ? comType : "<No TypeInfo>") . "`n"
    . "IDispatch*: " . Format("0x{:X}", comPtr)

MsgBox(info, "Bifrost Demo", "Iconi")
ExitApp(0)
