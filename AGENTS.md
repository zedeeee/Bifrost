# Bifrost 项目契约卡片（协作、构建与发布）

> 通用 Git 操作、CI `test/*` 验证闭环与 Tag 自动发版步骤遵循 `git-release-suite` 规范；本文件仅定义 **Bifrost 独有事实契约与硬红线**。

## 1. 分支与提交契约

- **分支模型**：`dev` 为唯一集成分支；`master` 受保护，仅接收来自 `dev` 的 `--no-ff` 合并（严禁直接在 `master` 开发或对共享分支 `push --force`）。
- **提交规则**：严禁 `git add .`；Windows 下 commit / merge / annotated tag 一律使用 `-F <file>`，禁止 `-m`。

## 2. 构建与导出硬红线

- **单一导出真源**：`src/bifrost.def` 严格导出 4 个符号：`Bifrost_ConnectByHwnd`、`Bifrost_ConnectByPid`、`Bifrost_ProbeRefCountByPid`、`Bifrost_GetLastErrorMsg`。
- **禁止重复导出修饰**：严禁在 `src/bifrost.cpp` 函数定义处添加 `__declspec(dllexport)`（与 `.def` 并存触发 MSVC `C2375`）。
- **构建脚本契约**：`scripts/build.cmd` 必须保持 `PATH` 优先探测（`where g++` / `gcc` / `windres`，未命中回退 `C:\mingw64\bin\`），仅当 `..\lib\libssp.a` 存在时按需链接 `-Wl,-Bstatic -lssp -Wl,-Bdynamic`。
- **本地与 CI 校验**：
  - 本地验证：`cmd /c scripts\build.cmd`（退出码 `0`）。
  - CI 工具链：`windows-latest` + MSYS2 `UCRT64`（`mingw-w64-ucrt-x86_64-gcc`），编译后通过 `objdump -p build/Bifrost64.dll` 逐一硬校验上述 4 个导出符号。

## 3. 版本、CI/CD 与发布契约

- **Workflow 正式触发范围**：`.github/workflows/build.yml` 仅监听 `master`、`v*` tag 与 `workflow_dispatch`（修改 CI 须经 `test/*` 远端实测后收敛回 `master`）。
- **版本元数据同步清单（4 文件）**：发版前须在 `dev` 同步更新 `src/bifrost.rc`、`CITATION.cff`、`README.md`、`README.zh-CN.md`。
- **Release Notes**：路径 `docs/releases/vX.Y.Z.md`（与 Git Tag 严格一致），必须在 `dev` 合入 `master` **之前**提交；CI 自动检测并传 `--notes-file`，缺失时回退 `--generate-notes`。
- **Tag 驱动发版与构建溯源**：在 `master` HEAD 打 annotated tag `vX.Y.Z` 推送触发 CI 自动发版；严禁本地手工打包上传。CI 须声明 `id-token: write` 与 `attestations: write`，通过 `actions/attest-build-provenance@v4` 对 `dist/Bifrost-<version>-win64.zip` 与 `build/Bifrost64.dll` 签发 SLSA Attestation（下游验证：`gh attestation verify <file> -R zedeeee/Bifrost`）。

## 4. Apache-2.0 分发资产清单

- **包内文件（`Bifrost-<version>-win64/`）**：`Bifrost64.dll`、`SHA256SUMS.txt`（记录 DLL 两空格标准 SHA-256）、`LICENSE`、`NOTICE`、`CITATION.cff`、`README.md`、`README.zh-CN.md`、`include/`、`bindings/`、`examples/`。
- **Release 顶层资产**：`Bifrost-<version>-win64.zip`、`Bifrost-<version>-win64.zip.sha256`（两空格标准格式）。
