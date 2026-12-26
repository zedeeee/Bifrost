#Requires AutoHotkey v2.0
; Copyright (c) 2026 zedeeee
; SPDX-License-Identifier: Apache-2.0
#SingleInstance Force
#Warn All, StdOut

#Include ..\bindings\ahk\Bifrost.ahk

; Offline lifecycle / error-state test suite for the Bifrost AHK v2 binding.
; Zero GUI, zero MsgBox, zero live CATIA dependency.
; Optional real-DLL checks run only if ..\build\Bifrost64.dll exists.

logPath := A_Args.Length >= 1 ? A_Args[1] : ""
if (logPath != "") {
    SplitPath(logPath, , &logDir)
    if (logDir != "" && !DirExist(logDir))
        DirCreate(logDir)
    try FileDelete(logPath)
}

TestLog(msg) {
    global logPath
    line := msg . "`r`n"
    FileAppend(line, "*", "UTF-8")
    if (logPath != "")
        FileAppend(line, logPath, "UTF-8")
}

failures := 0
assertCount := 0

AssertTrue(label, cond) {
    global failures, assertCount
    assertCount += 1
    ok := cond ? true : false
    if !ok
        failures += 1
    TestLog(Format("[{}] {}", ok ? "PASS" : "FAIL", label))
}

AssertEq(label, actual, expected) {
    global failures, assertCount
    assertCount += 1
    ok := (actual == expected)
    if !ok
        failures += 1
    TestLog(Format("[{}] {} actual={} expected={}", ok ? "PASS" : "FAIL", label, actual, expected))
}

; ---------------------------------------------------------------------------
; Offline mock plumbing: CallbackCreate lets the real binding methods run
; against script callbacks, without loading any DLL (and without any COM
; object allocation, so no accidental Release() on fake pointers).
; ---------------------------------------------------------------------------
g_probe_hr := 0
g_probe_hr_by_pid := Map()
g_probe_err := ""
g_probe_err_by_pid := Map()
g_last_probe_pid := 0
g_connect_hr := 0
g_connect_hr_by_arg := Map()
g_connect_calls := 0

_SignedHr(hr_u) {
    return hr_u > 0x7FFFFFFF ? hr_u - 0x100000000 : hr_u
}

_CopyTextToAddr(addr, text) {
    if (!addr)
        return
    charCount := StrLen(text) + 1
    src := Buffer(charCount * 2, 0)
    StrPut(text, src, "UTF-16")
    DllCall("RtlMoveMemory", "Ptr", addr, "Ptr", src.Ptr, "UPtr", charCount * 2)
}

MockProbe(pid, spec, timeout_ms, r1, r2, r3, r4) {
    global g_probe_hr, g_probe_hr_by_pid, g_last_probe_pid
    g_last_probe_pid := pid
    if g_probe_hr_by_pid.Has(pid)
        return g_probe_hr_by_pid[pid]
    return g_probe_hr
}

MockGetLastErr(buf, size) {
    global g_probe_err, g_probe_err_by_pid, g_last_probe_pid
    if (!buf || size <= 0)
        return 0
    msg := g_probe_err
    if g_probe_err_by_pid.Has(g_last_probe_pid)
        msg := g_probe_err_by_pid[g_last_probe_pid]
    _CopyTextToAddr(buf, msg)
    return 0
}

MockConnect(arg, spec, timeout_ms, p_disp_ptr) {
    global g_connect_hr, g_connect_hr_by_arg, g_connect_calls
    g_connect_calls += 1
    if g_connect_hr_by_arg.Has(arg)
        return g_connect_hr_by_arg[arg]
    return g_connect_hr
}

_ResetMockGlobals() {
    global g_probe_hr, g_probe_hr_by_pid, g_probe_err, g_probe_err_by_pid
    global g_last_probe_pid, g_connect_hr, g_connect_hr_by_arg, g_connect_calls
    g_probe_hr := 0
    g_probe_hr_by_pid := Map()
    g_probe_err := ""
    g_probe_err_by_pid := Map()
    g_last_probe_pid := 0
    g_connect_hr := 0
    g_connect_hr_by_arg := Map()
    g_connect_calls := 0
}

_NewMockBridge() {
    b := {}
    b.base := BifrostBridge.Prototype
    b.dll_path := "(mock)"
    b.h_dll := 0
    b.default_timeout_ms := 100
    b.fail_cooldown_ms := 2000
    b.last_hr := 0
    b._fn_connect_hwnd := CallbackCreate(MockConnect, "Fast", 4)
    b._fn_connect_pid := b._fn_connect_hwnd
    b._fn_probe_refcnt := CallbackCreate(MockProbe, "Fast", 7)
    b._fn_get_last_err := CallbackCreate(MockGetLastErr, "Fast", 2)
    b._mod_buf := Buffer(16, 0)
    b._sym_buf := Buffer(16, 0)
    b._spec_buf := Buffer(32, 0)
    b._cache := Map()
    b._fail_until := Map()
    b._last_err_text := ""
    b._last_err_by_pid := Map()
    return b
}

_ResetMockGlobals()
RunAllTests()

RunAllTests() {
    global g_probe_hr, g_probe_hr_by_pid, g_probe_err, g_probe_err_by_pid
    global g_last_probe_pid, g_connect_hr, g_connect_hr_by_arg, g_connect_calls
    global assertCount, failures
    curPid := DllCall("GetCurrentProcessId", "UInt")
liveCtime := BifrostBridge.get_process_creation_time(curPid)

; === 1. get_process_creation_time ==========================================
TestLog("=== 1. get_process_creation_time ===")
AssertTrue("CreationTimeCurrentPidPositive", liveCtime > 0)
AssertEq("CreationTimePidZero", BifrostBridge.get_process_creation_time(0), 0)
AssertEq("CreationTimePidNegative", BifrostBridge.get_process_creation_time(-1), 0)
AssertEq("CreationTimePidBogus", BifrostBridge.get_process_creation_time(0xFFFFFFFE), 0)

; === 2. invalidate_pid =====================================================
TestLog("=== 2. invalidate_pid ===")
b := _NewMockBridge()
pid := 4242
b._cache[pid] := { proxy: "x", ctime: 1 }
b._fail_until[pid] := { until: 9999999999999, ctime: 1, hr: 0x80070006, err: "e" }
b._last_err_by_pid[pid] := { hr: 0x80070006, err: "e", ctime: 1 }
removed := b.invalidate_pid(pid, false)
AssertTrue("InvalidateNoCooldownReturnsTrue", removed)
AssertTrue("InvalidateNoCooldownRemovesCache", !b._cache.Has(pid))
AssertTrue("InvalidateNoCooldownKeepsFailUntil", b._fail_until.Has(pid))
AssertTrue("InvalidateNoCooldownKeepsLastErr", b._last_err_by_pid.Has(pid))
removed2 := b.invalidate_pid(pid, true)
AssertTrue("InvalidateWithCooldownReturnsTrue", removed2)
AssertTrue("InvalidateWithCooldownRemovesFailUntil", !b._fail_until.Has(pid))
AssertTrue("InvalidateWithCooldownRemovesLastErr", !b._last_err_by_pid.Has(pid))
pidAll := 4343
b._cache[pidAll] := { proxy: "x", ctime: 1 }
b._fail_until[pidAll] := { until: 9999999999999, ctime: 1, hr: 0x80070006, err: "e" }
b._last_err_by_pid[pidAll] := { hr: 0x80070006, err: "e", ctime: 1 }
removedAll := b.invalidate_pid(pidAll, true)
AssertTrue("InvalidateWithCooldownAllReturnsTrue", removedAll)
AssertTrue("InvalidateWithCooldownAllRemovesCache", !b._cache.Has(pidAll))
AssertTrue("InvalidateWithCooldownAllRemovesFailUntil", !b._fail_until.Has(pidAll))
AssertTrue("InvalidateWithCooldownAllRemovesLastErr", !b._last_err_by_pid.Has(pidAll))
removedMissing := b.invalidate_pid(9999999, true)
AssertEq("InvalidateMissingPidReturnsFalse", removedMissing, false)

; === 3. clear_dead / evict_dead ============================================
TestLog("=== 3. clear_dead / evict_dead ===")
b := _NewMockBridge()
deadPid := 0xFFFFFFFE
nowTick := b._now64()
b._cache[curPid] := { proxy: "live", ctime: liveCtime }
b._cache[deadPid] := { proxy: "dead", ctime: 12345 }
b._fail_until[curPid] := { until: nowTick + 60000, ctime: liveCtime, hr: 0x80070490, err: "liveerr" }
b._fail_until[deadPid] := { until: nowTick + 60000, ctime: 12345, hr: 0x80070490, err: "deaderr" }
b._last_err_by_pid[curPid] := { hr: 0x80070490, err: "liveerr", ctime: liveCtime }
b._last_err_by_pid[deadPid] := { hr: 0x80070490, err: "deaderr", ctime: 12345 }
b.clear_dead()
AssertTrue("ClearDeadRetainsLiveCache", b._cache.Has(curPid))
AssertTrue("ClearDeadEvictsDeadCache", !b._cache.Has(deadPid))
AssertTrue("ClearDeadRetainsLiveCooldown", b._fail_until.Has(curPid))
AssertTrue("ClearDeadEvictsDeadCooldown", !b._fail_until.Has(deadPid))
AssertTrue("ClearDeadRetainsLiveError", b._last_err_by_pid.Has(curPid))
AssertTrue("ClearDeadEvictsDeadError", !b._last_err_by_pid.Has(deadPid))

b := _NewMockBridge()
reuseCtime := liveCtime + 1
b._cache[curPid] := { proxy: "reuse", ctime: reuseCtime }
b._fail_until[curPid] := { until: nowTick + 60000, ctime: reuseCtime, hr: 0x80070490, err: "reuse" }
b._last_err_by_pid[curPid] := { hr: 0x80070490, err: "reuse", ctime: reuseCtime }
b.evict_dead()
AssertTrue("EvictDeadEvictsReusedCache", !b._cache.Has(curPid))
AssertTrue("EvictDeadEvictsReusedCooldown", !b._fail_until.Has(curPid))
AssertTrue("EvictDeadEvictsReusedError", !b._last_err_by_pid.Has(curPid))

b := _NewMockBridge()
b._cache[curPid] := { proxy: "live", ctime: liveCtime }
b._fail_until[curPid] := { until: nowTick - 1, ctime: liveCtime, hr: 0x80070490, err: "old" }
b._last_err_by_pid[curPid] := { hr: 0x80070490, err: "old", ctime: liveCtime }
b.clear_dead()
AssertTrue("ClearDeadEvictsExpiredCooldown", !b._fail_until.Has(curPid))
AssertTrue("ClearDeadRetainsLiveErrorForExpiredCooldown", b._last_err_by_pid.Has(curPid))
AssertTrue("ClearDeadRetainsLiveCacheForExpiredCooldown", b._cache.Has(curPid))

; === 4. _in_cooldown =======================================================
TestLog("=== 4. _in_cooldown ===")
b := _NewMockBridge()
cbPid := 5151
cbCtime := 777
cbUntil := b._now64() + 60000
b._fail_until[cbPid] := { until: cbUntil, ctime: cbCtime, hr: 0x80070490, err: "cooldown error" }
inCooldown := b._in_cooldown(cbPid, cbCtime)
AssertTrue("InCooldownActiveReturnsTrue", inCooldown)
AssertEq("InCooldownSyncsLastHr", b.last_hr, 0x80070490)
AssertEq("InCooldownSyncsLastErrText", b._last_err_text, "cooldown error")
AssertTrue("InCooldownSyncsPerPidEntry", b._last_err_by_pid.Has(cbPid))
AssertEq("InCooldownPerPidHr", b._last_err_by_pid[cbPid].hr, 0x80070490)
AssertEq("InCooldownPerPidErr", b._last_err_by_pid[cbPid].err, "cooldown error")

b := _NewMockBridge()
b._fail_until[cbPid] := { until: cbUntil + 60000, ctime: cbCtime, hr: 0x80070490, err: "old" }
b._last_err_by_pid[cbPid] := { hr: 0x80070490, err: "old", ctime: cbCtime }
reuseResult := b._in_cooldown(cbPid, cbCtime + 1)
AssertTrue("InCooldownReuseReturnsFalse", !reuseResult)
AssertTrue("InCooldownReuseDeletesCooldown", !b._fail_until.Has(cbPid))
AssertTrue("InCooldownReuseDeletesPerPidError", !b._last_err_by_pid.Has(cbPid))

b := _NewMockBridge()
b._fail_until[cbPid] := { until: b._now64() - 1, ctime: cbCtime, hr: 0x80070490, err: "expired" }
expiredResult := b._in_cooldown(cbPid, cbCtime)
AssertTrue("InCooldownExpiredReturnsFalse", !expiredResult)
AssertTrue("InCooldownExpiredDeletesCooldown", !b._fail_until.Has(cbPid))
AssertTrue("InCooldownMissingReturnsFalse", !b._in_cooldown(6161, 1))

; === 5. per-PID error & hr isolation =======================================
TestLog("=== 5. per-PID error & hr isolation ===")
_ResetMockGlobals()
b := _NewMockBridge()
pidA := 11111
pidB := 22222
g_probe_hr_by_pid[pidA] := _SignedHr(0x80070490)
g_probe_hr_by_pid[pidB] := _SignedHr(0x80070005)
g_probe_err_by_pid[pidA] := "error A"
g_probe_err_by_pid[pidB] := "error B"
resA := b.probe_refcount(pidA, 50)
resB := b.probe_refcount(pidB, 50)
AssertEq("IsolationProbeAHR", resA.hr, 0x80070490)
AssertEq("IsolationProbeBHR", resB.hr, 0x80070005)
AssertEq("IsolationProbeAErr", resA.err, "error A")
AssertEq("IsolationProbeBErr", resB.err, "error B")
AssertEq("IsolationGetLastHrA", b.get_last_hr(pidA), 0x80070490)
AssertEq("IsolationGetLastHrB", b.get_last_hr(pidB), 0x80070005)
AssertEq("IsolationGetLastErrA", b.get_last_error(pidA), "error A")
AssertEq("IsolationGetLastErrB", b.get_last_error(pidB), "error B")
AssertEq("IsolationUnknownPidErrEmpty", b.get_last_error(33333), "")
AssertEq("IsolationUnknownPidHrZero", b.get_last_hr(33333), 0)
AssertEq("IsolationGlobalErrReflectsLast", b.get_last_error(0), "error B")
AssertEq("IsolationGlobalHrReflectsLast", b.get_last_hr(0), 0x80070005)
g_probe_hr_by_pid[pidA] := 0
resA2 := b.probe_refcount(pidA, 50)
AssertEq("IsolationProbeASuccessHR", resA2.hr, 0)
AssertEq("IsolationProbeASuccessErrEmpty", resA2.err, "")
AssertTrue("IsolationProbeASuccessClearsPerPidA", !b._last_err_by_pid.Has(pidA))
AssertEq("IsolationProbeASuccessClearsLastHr", b.last_hr, 0)
AssertEq("IsolationProbeASuccessClearsLastErrText", b._last_err_text, "")
AssertEq("IsolationProbeASuccessKeepsPidBErr", b.get_last_error(pidB), "error B")
AssertEq("IsolationProbeASuccessKeepsPidBHr", b.get_last_hr(pidB), 0x80070005)

; === 6. invalid hwnd/pid overwrite stale error state =======================
TestLog("=== 6. invalid hwnd/pid overwrite stale error state ===")
b := _NewMockBridge()
b.last_hr := 0x80070490
b._last_err_text := "stale error"
r := b.get_by_hwnd(0)
AssertEq("GetByHwndZeroReturnsEmpty", r, "")
AssertEq("GetByHwndZeroHr", b.last_hr, 0x80070057)
AssertEq("GetByHwndZeroErrText", b._last_err_text, "Invalid HWND")

b.last_hr := 0x80070490
b._last_err_text := "stale error"
r := b.get_by_hwnd(0x123456)
AssertEq("GetByHwndInvalidReturnsEmpty", r, "")
AssertEq("GetByHwndInvalidHr", b.last_hr, 0x80070057)
AssertEq("GetByHwndInvalidErrText", b._last_err_text, "Invalid HWND")

b.last_hr := 0x80070490
b._last_err_text := "stale error"
r := b.get_by_pid(0)
AssertEq("GetByPidZeroReturnsEmpty", r, "")
AssertEq("GetByPidZeroHr", b.last_hr, 0x80070057)
AssertEq("GetByPidZeroErrText", b._last_err_text, "Invalid PID")

b.last_hr := 0x80070490
b._last_err_text := "stale error"
r := b.get_by_pid(-1)
AssertEq("GetByPidNegativeReturnsEmpty", r, "")
AssertEq("GetByPidNegativeHr", b.last_hr, 0x80070057)
AssertEq("GetByPidNegativeErrText", b._last_err_text, "Invalid PID")

; === 7. probe_refcount invalid and stale reset ============================
TestLog("=== 7. probe_refcount invalid and stale reset ===")
_ResetMockGlobals()
b := _NewMockBridge()
b.last_hr := 0x80070490
b._last_err_text := "stale"
b._last_err_by_pid[1234] := { hr: 0x80070490, err: "stale", ctime: 0 }
r0 := b.probe_refcount(0)
AssertEq("ProbeZeroHR", r0.hr, 0x80070057)
AssertEq("ProbeZeroR1", r0.r1, 0)
AssertEq("ProbeZeroR2", r0.r2, 0)
AssertEq("ProbeZeroR3", r0.r3, 0)
AssertEq("ProbeZeroR4", r0.r4, 0)
AssertEq("ProbeZeroErr", r0.err, "Invalid PID")
AssertEq("ProbeZeroLastHr", b.last_hr, 0x80070057)
AssertEq("ProbeZeroLastErrText", b._last_err_text, "Invalid PID")
rNeg := b.probe_refcount(-1)
AssertEq("ProbeNegativeHR", rNeg.hr, 0x80070057)
AssertEq("ProbeNegativeErr", rNeg.err, "Invalid PID")

b := _NewMockBridge()
probePid := 1234
b.last_hr := 0x80070490
b._last_err_text := "stale"
b._last_err_by_pid[probePid] := { hr: 0x80070490, err: "stale", ctime: 0 }
rs := b.probe_refcount(probePid, 50)
AssertEq("ProbeSuccessHR", rs.hr, 0)
AssertEq("ProbeSuccessErrEmpty", rs.err, "")
AssertEq("ProbeSuccessClearsLastHr", b.last_hr, 0)
AssertEq("ProbeSuccessClearsLastErrText", b._last_err_text, "")
AssertTrue("ProbeSuccessClearsPerPidError", !b._last_err_by_pid.Has(probePid))
AssertEq("ProbeSuccessGetLastHrPid", b.get_last_hr(probePid), 0)
AssertEq("ProbeSuccessGetLastErrPid", b.get_last_error(probePid), "")

g_probe_hr := _SignedHr(0x80070490)
g_probe_err := "Target not found"
rf := b.probe_refcount(probePid, 50)
AssertEq("ProbeFailHR", rf.hr, 0x80070490)
AssertEq("ProbeFailErr", rf.err, "Target not found")
AssertEq("ProbeFailLastHr", b.last_hr, 0x80070490)
AssertEq("ProbeFailLastErrText", b._last_err_text, "Target not found")
AssertTrue("ProbeFailRecordsPerPid", b._last_err_by_pid.Has(probePid))
AssertEq("ProbeFailPerPidHR", b._last_err_by_pid[probePid].hr, 0x80070490)
AssertEq("ProbeFailPerPidErr", b._last_err_by_pid[probePid].err, "Target not found")

; === 8. cache hit clears stale error state ================================
TestLog("=== 8. cache hit clears stale error state ===")
_ResetMockGlobals()
b := _NewMockBridge()
cachedProxy := { tag: "cached-proxy" }
b._cache[curPid] := { proxy: cachedProxy, ctime: liveCtime }
b.last_hr := 0x80070490
b._last_err_text := "stale error"
b._last_err_by_pid[curPid] := { hr: 0x80070490, err: "stale error", ctime: liveCtime }
hit := b.get_by_pid(curPid, 50)
AssertEq("CacheHitReturnsProxyTag", hit.tag, "cached-proxy")
AssertEq("CacheHitClearsLastHr", b.last_hr, 0)
AssertEq("CacheHitClearsLastErrText", b._last_err_text, "")
AssertTrue("CacheHitClearsPerPidError", !b._last_err_by_pid.Has(curPid))
AssertEq("CacheHitLeavesCacheEntry", b._cache.Has(curPid) ? "CACHED" : "MISSING", "CACHED")
AssertEq("CacheHitSkipsConnectCallback", g_connect_calls, 0)

; === 9. dead PID in _connect_and_cache ====================================
TestLog("=== 9. dead PID in _connect_and_cache ===")
_ResetMockGlobals()
b := _NewMockBridge()
dead2 := 0xFFFFFFFE
b._cache[dead2] := { proxy: "stale", ctime: 123 }
b._fail_until[dead2] := { until: b._now64() + 60000, ctime: 123, hr: 0x80070490, err: "stale" }
b._last_err_by_pid[dead2] := { hr: 0x80070490, err: "stale", ctime: 123 }
deadRes := b._connect_and_cache(dead2, b._fn_connect_pid, "UInt", dead2, 50, 0)
AssertEq("DeadPidConnectReturnsEmpty", deadRes, "")
AssertTrue("DeadPidEvictsStaleCache", !b._cache.Has(dead2))
AssertTrue("DeadPidEvictsStaleCooldown", !b._fail_until.Has(dead2))
AssertEq("DeadPidSetsLastHr", b.last_hr, 0x80070006)
AssertEq("DeadPidSetsLastErrText", b._last_err_text, "Target process is not alive")
AssertTrue("DeadPidRecordsPerPidError", b._last_err_by_pid.Has(dead2))
AssertEq("DeadPidPerPidHr", b._last_err_by_pid[dead2].hr, 0x80070006)
AssertEq("DeadPidSkipsConnectCallback", g_connect_calls, 0)

; === 10. connect failure cooldown (and invalid HWND / verify path) ========
TestLog("=== 10. connect failure cooldown & verify path ===")
; Successful COM pointers cannot be fabricated offline safely: ComValue(9, ptr)
; would Release() the fake pointer. The verify_hwnd TOCTOU/invalid-target paths
; are covered through hr < 0 failure cooldown recording here and through real
; DLL invalid PID/HWND/probe checks in section 11 when the DLL is available.
_ResetMockGlobals()
b := _NewMockBridge()
b.fail_cooldown_ms := 60000
failPid := curPid
failHr := 0x80070490
g_connect_hr := _SignedHr(failHr)
g_probe_err := "connect failed: not found"
rFail := b.get_by_pid(failPid, 50)
AssertEq("ConnectFailReturnsEmpty", rFail, "")
AssertEq("ConnectFailLastHr", b.last_hr, failHr)
AssertEq("ConnectFailLastErrText", b._last_err_text, "connect failed: not found")
AssertTrue("ConnectFailRecordsPerPid", b._last_err_by_pid.Has(failPid))
AssertEq("ConnectFailPerPidHr", b._last_err_by_pid[failPid].hr, failHr)
AssertEq("ConnectFailPerPidErr", b._last_err_by_pid[failPid].err, "connect failed: not found")
AssertTrue("ConnectFailRecordsCooldown", b._fail_until.Has(failPid))
AssertEq("ConnectFailCooldownHr", b._fail_until[failPid].hr, failHr)
AssertTrue("ConnectFailCooldownFuture", b._fail_until[failPid].until > b._now64())
AssertEq("ConnectFailCallbackCalledOnce", g_connect_calls, 1)
b.last_hr := 0
b._last_err_text := ""
rCooldown := b.get_by_pid(failPid, 50)
AssertEq("CooldownBlocksReturnEmpty", rCooldown, "")
AssertEq("CooldownBlocksNoCallback", g_connect_calls, 1)
AssertEq("CooldownRestoresLastHr", b.last_hr, failHr)
AssertEq("CooldownRestoresLastErrText", b._last_err_text, "connect failed: not found")
AssertTrue("CooldownRestoresPerPidError", b._last_err_by_pid.Has(failPid))

; === 11. real Bifrost64.dll (optional) ====================================
TestLog("=== 11. real Bifrost64.dll (optional) ===")
dllPath := A_ScriptDir . "\..\build\Bifrost64.dll"
if FileExist(dllPath) {
    rb := ""
    try rb := BifrostBridge(dllPath, "NonExistentRealm.dll", "GetRealmSingleton", BifrostBridge.FLAG_BORROWED_PTR, 200)
    catch Error as e {
        TestLog(Format("[INFO] Real DLL bridge init failed: {}", e.Message))
    }
    if IsObject(rb) {
        AssertTrue("RealDllFnPointersResolved", rb._fn_connect_hwnd != 0 && rb._fn_connect_pid != 0 && rb._fn_probe_refcnt != 0 && rb._fn_get_last_err != 0)
        rb.last_hr := 0x80070490
        rb._last_err_text := "stale"
        deadProxy := rb.get_by_pid(999999, 200)
        AssertEq("RealDllGetByPid999999Empty", deadProxy, "")
        AssertEq("RealDllGetByPid999999Hr", rb.get_last_hr(999999), 0x80070006)
        AssertTrue("RealDllGetByPid999999ErrNonEmpty", StrLen(rb.get_last_error(999999)) > 0)
        rb.last_hr := 0x80070490
        rb._last_err_text := "stale"
        badHwndProxy := rb.get_by_hwnd(0x123456, 200)
        AssertEq("RealDllGetByHwndInvalidEmpty", badHwndProxy, "")
        AssertEq("RealDllGetByHwndInvalidHr", rb.last_hr, 0x80070057)
        AssertEq("RealDllGetByHwndInvalidErr", rb._last_err_text, "Invalid HWND")
        probeReal := rb.probe_refcount(999999, 200)
        AssertEq("RealDllProbe999999Hr", probeReal.hr, 0x80070490)
        AssertEq("RealDllProbe999999LastHr", rb.get_last_hr(999999), 0x80070490)
        AssertTrue("RealDllProbe999999PerPidRecorded", rb._last_err_by_pid.Has(999999))
        AssertTrue("RealDllProbe999999ErrNonEmpty", StrLen(rb.get_last_error(999999)) > 0)
        AssertEq("RealDllProbeZeroHr", rb.probe_refcount(0, 200).hr, 0x80070057)
        rb := ""
    } else {
        AssertTrue("RealDllInitialized", false)
    }
} else {
    TestLog("[INFO] ..\build\Bifrost64.dll not present; real DLL checks skipped")
}

    TestLog(Format("[SUMMARY] assertions={} failures={}", assertCount, failures))
    ExitApp(failures == 0 ? 0 : 1)
}
