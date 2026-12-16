# Bifrost

[English](README.md) | 简体中文

> *九界分立，一桥贯通。*

极简 x64 Win32 STA COM 跨套间桥接库。当多个进程外 COM Server 在 ROT（Running Object Table）中共享同一 `ProgID` 时，可按进程精准隔离并获取各自独立的 `IDispatch` 代理。

## 概述

当多个进程外 STA COM Server 实例以相同的 `CLSID` / `ProgID` 并发运行时，全局 ROT 查找（`GetActiveObject`）永远只命中首个注册的实例；若试图从外部工作线程直连进程内单例，则会违背 STA 套间亲和性（Apartment Affinity），引发 COM Stub Manager 异常甚至崩溃。

**Bifrost** 以单二进制（`< 40 KB`）集成 Host 与 Agent 双角色，直接在目标进程 GUI 主线程内完成跨套间封送：

- **STA 原生执行**：借助 `WH_GETMESSAGE`（仅响应 `PM_REMOVE`，内置重入保护）调度至目标进程主消息循环内执行。
- **零共享内存段**：通过短生命周期、带 Nonce 隔离的 Overlapped Duplex Named Pipe（`\\.\pipe\BifrostSta_<PID>_<NONCE>`）传输目标描述符与 `OBJREF` 数据流。
- **严格超时与回滚兜底**：硬控 `timeoutMs` 截止时间（超时返回 `RPC_E_TIMEOUT`），超时即以 `CancelIoEx` 终止挂起 I/O、通过 `CoReleaseMarshalData` 回收未交付的封送数据，并投递 `WM_NULL` 促使模块立即卸载。
- **零第三方运行时依赖**：仅链接标准 Windows 系统库与 UCRT。
- **模块与 ABI 完整性校验**：`DllMain` 加载期硬校验精确文件名 `Bifrost64.dll`；`BifrostTargetSpec` 强制校验 8 字节 `"BIFROST\0"` 签名（`BIFROST_SPEC_SIGNATURE`）。

## 架构

```mermaid
sequenceDiagram
    autonumber
    participant Caller as Caller (C / AHK v2 / Python)
    participant Host as Bifrost64.dll (Host)
    participant Target as Target Process (STA Main Thread)

    Caller->>Host: Bifrost_ConnectByPid / ByHwnd(target, &spec, timeoutMs, &pDisp)
    Host->>Host: CreateNamedPipeW(DUPLEX | OVERLAPPED, nonce)
    Host->>Target: SetWindowsHookExW(WH_GETMESSAGE) + PostMessageW(trigger, nonce)
    Target->>Host: Connect \\.\pipe\BifrostSta_<PID>_<NONCE>
    Host->>Target: BifrostRequest { mode, flags, moduleName, factorySymbol }
    Target->>Target: GetModuleHandleW -> GetProcAddress -> factory(&pUnk) -> QI(IDispatch) -> CoMarshalInterface
    Target->>Host: BifrostResponseHeader + OBJREF payload
    Host->>Target: UnhookWindowsHookEx + PostMessageW(WM_NULL)
    Host->>Host: CoUnmarshalInterface -> IDispatch*
    Host-->>Caller: S_OK + owned IDispatch*
```

## 构建

依赖 x64 **MinGW-w64 (UCRT)** 或 **MSVC Build Tools**（`x64 Native Tools Command Prompt`）。

```bat
scripts\build.cmd
```

产物：`build\Bifrost64.dll`（约 35 KB，标准无修饰 C ABI 导出）。

## C ABI

头文件：[`include/bifrost.h`](include/bifrost.h)

| 导出函数 | 说明 |
| :--- | :--- |
| `Bifrost_ConnectByHwnd(hwnd, spec, timeoutMs, ppDisp)` | 从 `hwnd` 所属的 STA 线程封送并返回一个具所有权的 `IDispatch*`。 |
| `Bifrost_ConnectByPid(pid, spec, timeoutMs, ppDisp)` | 定位 `pid` 对应的主顶层窗口，并封送其 `IDispatch*`。 |
| `Bifrost_ProbeRefCountByPid(pid, spec, timeoutMs, r1..r4)` | 自平衡引用计数探针，用于判定目标工厂函数返回的是借用指针（`r3 == r1`）还是已 `AddRef` 指针（`r3 == r1 + 1`）。 |
| `Bifrost_GetLastErrorMsg(buf, bufLen)` | 读取最近一次 UTF-16 诊断错误信息。 |

### 引用计数契约

生产环境接入陌生工厂函数前，务必先以 `Bifrost_ProbeRefCountByPid` 探测一次：

- `r3 == r1` → 传入 `BIFROST_FLAG_BORROWED_PTR`（不 `Release` 工厂返回的单例指针）。
- `r3 == r1 + 1` → 传入 `BIFROST_FLAG_ADDREFED_PTR`（完成 `QueryInterface` 后 `Release` 工厂指针）。

调用方缓存规范：单个目标 PID 生命周期内仅缓存 **1 个** 封送代理，目标进程存活期间切忌反复握手。

## 语言绑定

### AutoHotkey v2（[`bindings/ahk/Bifrost.ahk`](bindings/ahk/Bifrost.ahk)）

```autohotkey
#Requires AutoHotkey v2.0
#Include bindings\ahk\Bifrost.ahk

bridge := BifrostBridge(
    "build\Bifrost64.dll",
    "RealmCore.dll",
    "GetRealmSingleton",
    BifrostBridge.FLAG_BORROWED_PTR
)
proxy := bridge.get_by_pid(targetPid)
```

### Python x64（[`bindings/python/bifrost.py`](bindings/python/bifrost.py)）

```python
import pythoncom
from bifrost import BifrostBridge, BIFROST_FLAG_BORROWED_PTR

pythoncom.CoInitialize()
try:
    bridge = BifrostBridge(
        module_name="RealmCore.dll",
        factory_symbol="GetRealmSingleton",
        flags=BIFROST_FLAG_BORROWED_PTR,
        dll_path="build/Bifrost64.dll",
    )
    proxy = bridge.connect_by_pid(target_pid)
finally:
    pythoncom.CoUninitialize()
```

## 引用与署名规范

官方编译二进制在 `DllMain` 加载期强制锁定模块文件名 `Bifrost64.dll`。集成或再分发 Bifrost 时，须保留 [`NOTICE`](NOTICE) 文件，并按下列任一范式显式署名：

### 产品界面 / 关于 / 致谢

```text
Powered by Bifrost (https://github.com/zedeeee/Bifrost) by zedeeee (co-engineered with Gemini / Antigravity), licensed under Apache-2.0.
```

### Markdown / 文档

```markdown
Built with [Bifrost](https://github.com/zedeeee/Bifrost) by zedeeee (co-engineered with Gemini / Antigravity, Apache-2.0).
```

### BibTeX

仓库根目录亦提供机器可读的 [`CITATION.cff`](CITATION.cff)，GitHub 右侧 *Cite this repository* 菜单原生支持一键导出引用：

```bibtex
@software{zedeeee_bifrost_2026,
  author  = {zedeeee},
  title   = {{Bifrost}: Minimal x64 Win32 STA COM Apartment Crossing Bridge},
  year    = {2026},
  version = {0.1.2},
  url     = {https://github.com/zedeeee/Bifrost},
  license = {Apache-2.0},
}
```

## 开源协议

本项目遵循 [Apache License, Version 2.0](LICENSE) 开源。官方二进制分发在运行期严格锁定模块文件名 `Bifrost64.dll`（由 `DllMain` 硬校验），并须依协议第 4(d) 条完整保留 [`NOTICE`](NOTICE) 中的归属声明。

Copyright (c) 2026 **zedeeee** · Co-engineered with **Gemini (Antigravity)**.
