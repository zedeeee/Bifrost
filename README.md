# Bifrost

English | [简体中文](README.zh-CN.md)

> *Nine realms, one crossing.*

A minimal x64 Win32 STA COM apartment bridge for acquiring isolated per-instance `IDispatch` proxies when multiple out-of-process servers share a single ProgID in the Running Object Table (ROT).

## Overview

When several instances of an out-of-process STA COM server run concurrently under identical CLSID/ProgID registration, global ROT lookups (`GetActiveObject`) resolve only the first registered instance. Accessing an in-process singleton from a foreign worker thread violates STA apartment affinity and destabilizes the COM stub manager.

**Bifrost** provides a single-binary (`< 40 KB`) x64 Host+Agent library that crosses the apartment boundary on the target GUI thread itself:

- **STA-native execution**: Dispatches on the target process's main message loop via `WH_GETMESSAGE` (`PM_REMOVE` only, reentrancy-guarded).
- **Zero shared segments**: Exchanges target descriptors and `OBJREF` streams over a short-lived, nonce-scoped Overlapped Duplex Named Pipe (`\\.\pipe\BifrostSta_<PID>_<NONCE>`).
- **Bounded & rollback-safe**: Enforces strict `timeoutMs` deadlines (`RPC_E_TIMEOUT`), calls `CancelIoEx` on timeout, rolls back undelivered marshals via `CoReleaseMarshalData`, and nudges immediate unmap via `WM_NULL`.
- **Zero external runtime dependencies**: Links only against standard Windows system libraries and UCRT.
- **Module & ABI integrity**: Enforces exact binary filename (`Bifrost64.dll`) at `DllMain` and requires the 8-byte `"BIFROST\0"` signature (`BIFROST_SPEC_SIGNATURE`) in `BifrostTargetSpec`.

## Architecture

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

## Build

Requires either x64 **MinGW-w64 (UCRT)** or **MSVC Build Tools** (`x64 Native Tools Command Prompt`).

```bat
scripts\build.cmd
```

Output: `build\Bifrost64.dll` (~35 KB, undecorated C ABI exports).

## C ABI

Header: [`include/bifrost.h`](include/bifrost.h)

| Export | Purpose |
| :--- | :--- |
| `Bifrost_ConnectByHwnd(hwnd, spec, timeoutMs, ppDisp)` | Marshal an owned `IDispatch*` from the STA thread owning `hwnd`. |
| `Bifrost_ConnectByPid(pid, spec, timeoutMs, ppDisp)` | Locate the primary top-level window of `pid` and marshal its `IDispatch*`. |
| `Bifrost_ProbeRefCountByPid(pid, spec, timeoutMs, r1..r4)` | Self-balancing probe to verify whether the target factory returns a borrowed (`r3 == r1`) or AddRef'd (`r3 == r1 + 1`) pointer. |
| `Bifrost_GetLastErrorMsg(buf, bufLen)` | Retrieve the last diagnostic UTF-16 error message. |

### Reference Counting Contract

Always probe an unfamiliar factory once with `Bifrost_ProbeRefCountByPid` before marshaling in production:

- `r3 == r1` → set `BIFROST_FLAG_BORROWED_PTR` (do not `Release` the singleton returned by the factory).
- `r3 == r1 + 1` → set `BIFROST_FLAG_ADDREFED_PTR` (`Release` the factory pointer after `QueryInterface`).

Caller caching discipline: keep **one** marshaled proxy per target PID lifetime; avoid repeated handshakes while the target process remains alive.

## Bindings

### AutoHotkey v2 ([`bindings/ahk/Bifrost.ahk`](bindings/ahk/Bifrost.ahk))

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

### Python x64 ([`bindings/python/bifrost.py`](bindings/python/bifrost.py))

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

## Citation & Attribution

Official binary builds strictly enforce the exact module filename `Bifrost64.dll` at `DllMain` load time. When integrating or redistributing Bifrost, preserve [`NOTICE`](NOTICE) and attribute the project using one of the formats below:

### Product / About / Credits

```text
Powered by Bifrost (https://github.com/zedeeee/Bifrost) by zedeeee (co-engineered with Gemini / Antigravity), licensed under Apache-2.0.
```

### Markdown / Documentation

```markdown
Built with [Bifrost](https://github.com/zedeeee/Bifrost) by zedeeee (co-engineered with Gemini / Antigravity, Apache-2.0).
```

### BibTeX

Machine-readable metadata is also provided in [`CITATION.cff`](CITATION.cff) (supported natively by GitHub's *Cite this repository* menu):

```bibtex
@software{zedeeee_bifrost_2026,
  author  = {zedeeee},
  title   = {{Bifrost}: Minimal x64 Win32 STA COM Apartment Crossing Bridge},
  year    = {2026},
  version = {0.1.2},
  url     = {https://github.com/zedeeee/Bifrost},
  license = {Apache-2.0}
}
```

## License

Licensed under the [Apache License, Version 2.0](LICENSE). Official binary distributions strictly require keeping the module filename `Bifrost64.dll` unmodified at runtime (`DllMain` check) and preserving the attribution notice in [`NOTICE`](NOTICE) per Section 4(d) of the license.

Copyright (c) 2026 **zedeeee** · Co-engineered with **Gemini (Antigravity)**.
