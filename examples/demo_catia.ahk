#Requires AutoHotkey v2.0
#SingleInstance Off

#Include ..\bindings\ahk\Bifrost.ahk

; Bifrost CATIA V5 多实例隔离连接 Demo (AHK v2 x64)
;
; 配置加载优先级：系统/终端环境变量 > examples\targets.local.ini ([catia] 节)
; 首次使用请复制 examples\targets.example.ini 为 examples\targets.local.ini 并填入目标符号。
;
; 用法:
;   AutoHotkey64.exe examples\demo_catia.ahk             ; 枚举所有 CNEXT.exe 实例并汇总弹窗
;   AutoHotkey64.exe examples\demo_catia.ahk greet       ; 在每个 CATIA 实例内同时弹出 Bifrost 彩虹桥接入对话框
;   AutoHotkey64.exe examples\demo_catia.ahk <PID> [TIMEOUT_MS] [CMD_ID]

LOCAL_INI := A_ScriptDir . "\targets.local.ini"

GetTargetConfig(envKey, iniKey, fallback := "") {
    val := EnvGet(envKey)
    if (val != "")
        return val
    if FileExist(LOCAL_INI) {
        iniVal := Trim(IniRead(LOCAL_INI, "catia", iniKey, ""))
        if (iniVal != "")
            return iniVal
    }
    return fallback
}

TARGET_MODULE := GetTargetConfig("BIFROST_CATIA_MODULE", "module")
TARGET_SYMBOL := GetTargetConfig("BIFROST_CATIA_SYMBOL", "symbol")

if (TARGET_MODULE == "" || TARGET_SYMBOL == "") {
    MsgBox(
        "缺少目标模块名或工厂导出符号。`n`n请复制 examples\targets.example.ini 为 examples\targets.local.ini 并填入 [catia] 配置：`n"
        . "  module=...`n"
        . "  symbol=...`n`n"
        . "（也可通过环境变量 BIFROST_CATIA_MODULE / BIFROST_CATIA_SYMBOL 传入）",
        "Bifrost CATIA Demo",
        "Icon!"
    )
    ExitApp(2)
}

TARGET_FLAGS := Integer(GetTargetConfig("BIFROST_CATIA_FLAGS", "flags", "1"))

dllPath := A_ScriptDir . "\..\build\Bifrost64.dll"
if !FileExist(dllPath) {
    MsgBox("找不到 Bifrost64.dll:`n" . dllPath, "Bifrost CATIA Demo", "Iconx")
    ExitApp(2)
}

EnumCnextPids() {
    pids := []
    seen := Map()
    for hwnd in WinGetList("ahk_exe CNEXT.exe") {
        pid := WinGetPID("ahk_id " . hwnd)
        if (pid && !seen.Has(pid)) {
            seen[pid] := true
            pids.Push(pid)
        }
    }
    return pids
}

VbsQuote(text) {
    lines := StrSplit(text, "`n", "`r")
    out := ""
    for i, line in lines {
        escaped := StrReplace(line, '"', '""')
        out .= (i > 1 ? " & vbCrLf & " : "") . '"' . escaped . '"'
    }
    return out != "" ? out : '""'
}

ShowCatiaGreeting(pid, idx, catia) {
    realms := [
        ["阿斯加德 (Asgard)",
            "海姆达尔已为你降下彩虹桥！`n"
            . "全局 ROT 还在傻傻排队，Bifrost 已经精准锁死你的 STA 主线程。`n"
            . "别慌，隔壁几个兄弟实例也各自独立，绝不串台。"],
        ["米德加德 (Midgard)",
            "叮！彩虹桥二号航道已贯通！`n"
            . "GetActiveObject 永远找不到你，但 Bifrost 连你藏在哪颗套间里都一清二楚。`n"
            . "放轻松，这只是跨套间封送，不是来抢你草图约束的。"],
        ["约顿海姆 (Jotunheim)",
            "九界分立，一桥贯通——三号分身正式入网！`n"
            . "就算再多开六个 CNEXT.exe，彩虹桥照样按 PID 挨个点名。`n"
            . "现在，你也是受 Bifrost 庇护的体面 COM 实例了。"],
        ["华纳海姆 (Vanaheim)",
            "彩虹桥四号锚点就位！`n"
            . "你的 IDispatch 代理已跨越套间边界安全送达。`n"
            . "今日份多开不串线成就达成。"],
        ["尼达维勒 (Nidavellir)",
            "矮人锻炉已点火，彩虹桥五号专线连通！`n"
            . "该实例已由 Bifrost 独立接管，绝不和隔壁进程抢 ROT 席位。"]
    ]

    entry := realms[Mod(idx - 1, realms.Length) + 1]
    realm := entry[1]
    banter := entry[2]

    wbId := "<未知>"
    docName := "<无打开文档>"
    try wbId := catia.GetWorkbenchId()
    try {
        if (catia.Documents.Count > 0)
            docName := catia.ActiveDocument.Name
    }

    title := "Bifrost 彩虹桥已接入 · " . realm
    body := banter . "`n`n"
        . "────────────────────────`n"
        . "节点代号：" . realm . "`n"
        . "进程 PID：" . pid . "`n"
        . "当前工作台：" . wbId . "`n"
        . "当前文档：" . docName

    vbs := "Sub CATMain()`r`n"
        . "  MsgBox " . VbsQuote(body) . ", 64, " . VbsQuote(title) . "`r`n"
        . "End Sub"

    ; 1 = CATVBScriptLanguage, ComObjArray(12, 0) = 空 VARIANT 数组
    catia.SystemService.Evaluate(vbs, 1, "CATMain", ComObjArray(12, 0))
}

; 模式 1：并发给所有 CNEXT.exe 实例派发独立弹窗子进程
if (A_Args.Length >= 1 && StrLower(A_Args[1]) == "greet") {
    pids := EnumCnextPids()
    if (pids.Length == 0) {
        MsgBox("未检测到运行中的 CNEXT.exe 实例。", "Bifrost CATIA Demo", "Iconi")
        ExitApp(0)
    }
    for idx, pid in pids {
        Run(Format('"{1}" "{2}" --greet-one {3} {4}', A_AhkPath, A_ScriptFullPath, pid, idx))
        Sleep(80) ; 错开握手窗口，随后三个实例同时弹出原生对话框
    }
    ExitApp(0)
}

; 模式 2（内部子进程）：连接单个 PID 并在其 CATIA 进程内弹窗
if (A_Args.Length >= 3 && A_Args[1] == "--greet-one") {
    pid := Integer(A_Args[2])
    idx := Integer(A_Args[3])
    try {
        bridge := BifrostBridge(dllPath, TARGET_MODULE, TARGET_SYMBOL, TARGET_FLAGS, 2000)
        catia := bridge.get_by_pid(pid, 2000)
        if !catia {
            MsgBox(Format("PID={} 握手失败：`n{}", pid, bridge.get_last_error()), "Bifrost CATIA Demo", "Iconx")
            ExitApp(1)
        }
        ShowCatiaGreeting(pid, idx, catia)
        ExitApp(0)
    } catch Error as e {
        MsgBox(Format("PID={} 弹窗失败：`n{}", pid, e.Message), "Bifrost CATIA Demo", "Iconx")
        ExitApp(1)
    }
}

; 模式 3：默认汇总检查模式
targetPidArg := A_Args.Length >= 1 ? Integer(A_Args[1]) : 0
timeoutMs := A_Args.Length >= 2 ? Integer(A_Args[2]) : 1500
cmdId := A_Args.Length >= 3 ? A_Args[3] : ""

pids := []
if (targetPidArg > 0) {
    if !ProcessExist(targetPidArg) {
        MsgBox("目标进程不存在: PID=" . targetPidArg, "Bifrost CATIA Demo", "Iconx")
        ExitApp(2)
    }
    pids.Push(targetPidArg)
} else {
    pids := EnumCnextPids()
}

if (pids.Length == 0) {
    MsgBox("未检测到运行中的 CNEXT.exe 实例。", "Bifrost CATIA Demo", "Iconi")
    ExitApp(0)
}

try {
    bridge := BifrostBridge(dllPath, TARGET_MODULE, TARGET_SYMBOL, TARGET_FLAGS, timeoutMs)
} catch Error as e {
    MsgBox("初始化 BifrostBridge 失败:`n" . e.Message, "Bifrost CATIA Demo", "Iconx")
    ExitApp(1)
}

report := "检测到 " . pids.Length . " 个 CNEXT.exe 实例：`n`n"
failures := 0

for pid in pids {
    catia := bridge.get_by_pid(pid, timeoutMs)
    if !catia {
        failures += 1
        errMsg := bridge.get_last_error()
        report .= Format("[FAIL] PID={} -> {}`n", pid, errMsg != "" ? errMsg : "未知错误")
        continue
    }

    caption := "<unavailable>"
    wbId := "<unavailable>"
    docCount := -1
    activeDoc := "<none>"

    try caption := catia.Caption
    try wbId := catia.GetWorkbenchId()
    try docCount := catia.Documents.Count
    if (docCount > 0) {
        try activeDoc := catia.ActiveDocument.Name
    }

    report .= Format("[OK] PID={} | Workbench={} | Docs={} | ActiveDoc={} | Caption={}`n", pid, wbId, docCount, activeDoc, caption)

    if (cmdId != "") {
        try {
            catia.StartCommand(cmdId)
            report .= Format("     StartCommand('{}') 已发射`n", cmdId)
        } catch Error as e {
            failures += 1
            report .= Format("     StartCommand('{}') 异常: {}`n", cmdId, e.Message)
        }
    }
}

MsgBox(report, "Bifrost CATIA Demo", failures == 0 ? "Iconi" : "Icon!")
ExitApp(failures == 0 ? 0 : 1)
