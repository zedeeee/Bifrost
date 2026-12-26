#Requires AutoHotkey v2.0
; Copyright (c) 2026 zedeeee
; SPDX-License-Identifier: Apache-2.0
#SingleInstance Force

#Include ..\bindings\ahk\Bifrost.ahk

; Read-only live multi-instance CATIA verification (CLI, vendor-neutral config).
; Outputs structured [PASS]/[FAIL]/[INFO]/[SKIP] lines to StdOut and optional log file.
; Never modifies any open CATIA document and never shows a MsgBox/GUI.

HandleFatalError(err, mode) {
    try FileAppend("[FATAL] " . err.Message . " (file:" . err.File . " line:" . err.Line . ")`r`n", "*", "UTF-8")
    ExitApp(1)
    return 1
}
OnError(HandleFatalError)

iniPath := A_ScriptDir . "\..\examples\targets.local.ini"
logPath := A_Args.Length >= 1 ? A_Args[1] : ""
if (logPath != "") {
    SplitPath(logPath, , &logDir)
    if (logDir != "" && !DirExist(logDir))
        DirCreate(logDir)
    try FileDelete(logPath)
}

Say(level, msg) {
    global logPath
    line := Format("[{}] {}", level, msg)
    FileAppend(line . "`r`n", "*", "UTF-8")
    if (logPath != "")
        FileAppend(line . "`r`n", logPath, "UTF-8")
}

failures := 0
checkCount := 0
Check(label, cond) {
    global failures, checkCount
    checkCount += 1
    if cond
        Say("PASS", label)
    else {
        failures += 1
        Say("FAIL", label)
    }
}

QPC() {
    static freq := (DllCall("QueryPerformanceFrequency", "Int64*", &f := 0), f)
    DllCall("QueryPerformanceCounter", "Int64*", &c := 0)
    return (c * 1000.0) / freq
}

GetCfg(envKey, iniKey, fallback := "") {
    global iniPath
    val := Trim(EnvGet(envKey))
    if (val != "")
        return val
    if FileExist(iniPath) {
        iniVal := Trim(IniRead(iniPath, "catia", iniKey, ""))
        if (iniVal != "")
            return iniVal
    }
    return fallback
}

EnumerateCnextInstances() {
    best := Map()
    for hwnd in WinGetList("ahk_exe CNEXT.exe") {
        if !DllCall("IsWindowVisible", "Ptr", hwnd, "Int")
            continue
        pid := 0
        try pid := WinGetPID("ahk_id " . hwnd)
        catch {
            continue
        }
        if (!pid)
            continue
        title := ""
        try title := WinGetTitle("ahk_id " . hwnd)
        score := 0
        if (DllCall("GetWindow", "Ptr", hwnd, "UInt", 4, "Ptr") == 0)
            score += 50
        if ((DllCall("GetWindowLongPtrW", "Ptr", hwnd, "Int", -20, "Ptr") & 0x80) == 0)
            score += 20
        if InStr(title, "CATIA")
            score += 20
        if (title != "")
            score += 10
        if !best.Has(pid) || score > best[pid].score
            best[pid] := { pid: pid, hwnd: hwnd, title: title, score: score }
    }
    instances := []
    for pid, entry in best
        instances.Push({ pid: entry.pid, hwnd: entry.hwnd, title: entry.title })
    return instances
}

SnapshotCatia(comObj) {
    snap := {
        okCaption: false, caption: "",
        okWorkbench: false, workbench: "",
        okDocs: false, docCount: -1,
        okActiveDoc: false, activeDoc: "",
        err: ""
    }
    try {
        snap.caption := comObj.Caption
        snap.okCaption := true
    } catch Error as e {
        snap.err .= "Caption: " . e.Message . "; "
    }
    try {
        snap.workbench := comObj.GetWorkbenchId()
        snap.okWorkbench := true
    } catch Error as e {
        snap.err .= "Workbench: " . e.Message . "; "
    }
    try {
        snap.docCount := comObj.Documents.Count
        snap.okDocs := true
    } catch Error as e {
        snap.err .= "Documents: " . e.Message . "; "
    }
    if (snap.okDocs && snap.docCount > 0) {
        try {
            snap.activeDoc := comObj.ActiveDocument.Name
            snap.okActiveDoc := true
        } catch Error as e {
            snap.err .= "ActiveDocument: " . e.Message . "; "
        }
    }
    return snap
}

; --- Vendor-neutral target config: env vars override examples\targets.local.ini
moduleName := GetCfg("BIFROST_CATIA_MODULE", "module", "")
symbolName := GetCfg("BIFROST_CATIA_SYMBOL", "symbol", "")
if (moduleName == "" || symbolName == "") {
    Say("FAIL", "Missing target configuration: set BIFROST_CATIA_MODULE and BIFROST_CATIA_SYMBOL, or fill [catia] module/symbol in " . iniPath)
    ExitApp(2)
}
flagsStr := GetCfg("BIFROST_CATIA_FLAGS", "flags", "1")
flags := 1
try flags := Integer(flagsStr)
catch {
    Say("FAIL", "Invalid target flags value: '" . flagsStr . "'")
    ExitApp(2)
}

dllPath := A_ScriptDir . "\..\build\Bifrost64.dll"
if !FileExist(dllPath) {
    Say("FAIL", "Bifrost64.dll not found: " . dllPath)
    ExitApp(2)
}

instances := EnumerateCnextInstances()
if (instances.Length == 0) {
    Say("SKIP", "No CNEXT.exe instances running")
    ExitApp(0)
}
Say("INFO", Format("Discovered {} visible CNEXT.exe instance(s)", instances.Length))
Say("INFO", Format("Target config: module={} symbol={} flags={}", moduleName, symbolName, flags))

bridge := ""
try bridge := BifrostBridge(dllPath, moduleName, symbolName, flags, 2000)
catch Error as e {
    Say("FAIL", "Failed to initialize BifrostBridge: " . e.Message)
    ExitApp(2)
}

timeoutMs := 2000
expected := Map()

for inst in instances {
    pid := inst.pid
    hwnd := inst.hwnd
    Say("INFO", Format("Instance PID={} HWND={} Title='{}'", pid, hwnd, inst.title))

    ; 1. Read-only probe: a target factory is either a singleton (hr==0) or a
    ; per-call COM wrapper factory (hr==0x8007139F ERROR_INVALID_STATE, as in CATIA R27).
    probeWasWrapper := false
    probe := bridge.probe_refcount(pid, timeoutMs)
    isSingleton := (probe.hr == 0)
    isWrapperFactory := (probe.hr == 0x8007139F)
    Check(Format("PID={} probe_refcount succeeds or reports per-call wrapper factory", pid), isSingleton || isWrapperFactory)
    if (isSingleton) {
        Check(Format("PID={} get_last_hr(pid)==0 after probe", pid), bridge.get_last_hr(pid) == 0)
        Check(Format("PID={} get_last_error(pid)=='' after probe", pid), bridge.get_last_error(pid) == "")
    } else if (isWrapperFactory) {
        probeWasWrapper := true
        Check(Format("PID={} get_last_hr(pid)==0x8007139F after probe", pid), bridge.get_last_hr(pid) == 0x8007139F)
        Check(Format("PID={} get_last_error(pid)!='' after probe", pid), bridge.get_last_error(pid) != "")
        Say("INFO", Format("PID={} factory returns per-call COM wrappers (0x8007139F, r1={} r3={})", pid, probe.r1, probe.r3))
    } else {
        Say("INFO", Format("PID={} probe failed hr=0x{:08X} err='{}'", pid, probe.hr, probe.err))
        continue
    }

    ; 2. First get_by_pid connects and reads read-only properties
    catia := bridge.get_by_pid(pid, timeoutMs)
    Check(Format("PID={} first get_by_pid succeeds", pid), IsObject(catia))
    if (!IsObject(catia)) {
        Say("INFO", Format("PID={} get_by_pid failed hr=0x{:08X} err='{}'", pid, bridge.get_last_hr(pid), bridge.get_last_error(pid)))
        continue
    }
    if (probeWasWrapper) {
        Check(Format("PID={} get_by_pid clears prior per-PID probe error", pid), bridge.get_last_hr(pid) == 0 && bridge.get_last_error(pid) == "")
    }
    snap1 := SnapshotCatia(catia)
    if (snap1.err != "")
        Say("INFO", Format("PID={} snapshot warnings: {}", pid, snap1.err))
    Check(Format("PID={} Caption readable", pid), snap1.okCaption)
    Check(Format("PID={} GetWorkbenchId readable", pid), snap1.okWorkbench)
    Check(Format("PID={} Documents.Count readable", pid), snap1.okDocs)
    if (snap1.okDocs && snap1.docCount > 0) {
        Check(Format("PID={} ActiveDocument.Name readable", pid), snap1.okActiveDoc)
        Say("INFO", Format("PID={} Workbench={} Docs={} ActiveDoc='{}' Caption='{}'", pid, snap1.workbench, snap1.docCount, snap1.activeDoc, snap1.caption))
    } else {
        Say("INFO", Format("PID={} Workbench={} Docs={} (no open document) Caption='{}'", pid, snap1.workbench, snap1.docCount, snap1.caption))
    }
    expected[pid] := snap1

    ; 3. Second get_by_pid must hit cache quickly and return the same Caption
    t0 := QPC()
    catia2 := bridge.get_by_pid(pid, timeoutMs)
    elapsedMs := QPC() - t0
    Check(Format("PID={} second get_by_pid uses cache", pid), bridge._cache.Has(pid))
    Check(Format("PID={} second get_by_pid returns proxy", pid), IsObject(catia2))
    snap2 := { caption: "" }
    if IsObject(catia2)
        snap2 := SnapshotCatia(catia2)
    Check(Format("PID={} second get_by_pid fast ({:.2f}ms)", pid, elapsedMs), elapsedMs < 200.0)
    Check(Format("PID={} second get_by_pid Caption identical", pid), IsObject(catia2) && snap2.caption == snap1.caption)
    Check(Format("PID={} cache hit leaves clean error state", pid), bridge.get_last_hr(pid) == 0 && bridge.get_last_error(pid) == "")

    ; 4. invalidate_pid(true), then reconnect through get_by_hwnd and compare values
    invRemoved := bridge.invalidate_pid(pid, true)
    Check(Format("PID={} invalidate_pid(pid,true) returns true", pid), invRemoved == true)
    Check(Format("PID={} invalidate_pid removes cache entry", pid), !bridge._cache.Has(pid))
    catia3 := bridge.get_by_hwnd(hwnd, timeoutMs)
    Check(Format("PID={} get_by_hwnd reconnects", pid), IsObject(catia3))
    if (IsObject(catia3)) {
        snap3 := SnapshotCatia(catia3)
        if (snap3.err != "")
            Say("INFO", Format("PID={} hwnd snapshot warnings: {}", pid, snap3.err))
        Check(Format("PID={} get_by_hwnd Caption identical", pid), snap3.okCaption && snap3.caption == snap1.caption)
        if (snap1.okDocs && snap1.docCount > 0)
            Check(Format("PID={} get_by_hwnd ActiveDocument identical", pid), snap3.okActiveDoc && snap3.activeDoc == snap1.activeDoc)
        else
            Check(Format("PID={} get_by_hwnd Documents.Count identical", pid), snap3.okDocs && snap3.docCount == snap1.docCount)
        Check(Format("PID={} cache repopulated after hwnd reconnect", pid), bridge._cache.Has(pid))
    } else {
        Say("INFO", Format("PID={} get_by_hwnd failed hr=0x{:08X} err='{}'", pid, bridge.get_last_hr(pid), bridge.get_last_error(pid)))
    }
}

; 5. Multi-instance cross-check (only meaningful with 2+ live instances)
if (instances.Length >= 2) {
    crossPids := []
    for inst in instances {
        if expected.Has(inst.pid)
            crossPids.Push(inst.pid)
    }
    if (crossPids.Length >= 2) {
        Say("INFO", Format("Cross-checking {} cached proxies in sequence", crossPids.Length))
        seq := []
        for p in crossPids
            seq.Push(p)
        seq.Push(crossPids[1])
        for p in seq {
            Check(Format("Crosstalk PID={} cache hit", p), bridge._cache.Has(p))
            proxy := bridge.get_by_pid(p, timeoutMs)
            if !IsObject(proxy) {
                Check(Format("Crosstalk PID={} proxy valid", p), false)
                continue
            }
            snap := SnapshotCatia(proxy)
            expSnap := expected[p]
            Check(Format("Crosstalk PID={} Caption matches its own snapshot", p), snap.okCaption && snap.caption == expSnap.caption)
            if (expSnap.okDocs && expSnap.docCount > 0)
                Check(Format("Crosstalk PID={} ActiveDocument matches its own snapshot", p), snap.okActiveDoc && snap.activeDoc == expSnap.activeDoc)
            else
                Check(Format("Crosstalk PID={} Documents.Count matches its own snapshot", p), snap.okDocs && snap.docCount == expSnap.docCount)
        }
        bridge.clear_dead()
        for inst in instances
            Check(Format("clear_dead retains live PID={}", pid := inst.pid), bridge._cache.Has(pid))
    } else {
        Say("INFO", "Fewer than 2 instances connected cleanly; skipping cross-instance sequence check")
    }
}

Say("INFO", Format("Summary checks={} failures={}", checkCount, failures))
ExitApp(failures == 0 ? 0 : 1)
