# Bifrost 仓库协作与 CI/CD 规范

## 1. 分支与集成流

- **`dev` 为唯一集成分支**：所有功能、修复、文档及 CI/CD 改动均从最新 `dev` 切出分支开发并合回 `dev`。
- **`master` 受保护**：`master` 仅接收来自 `dev` 的 `--no-ff` 合并；严禁直接在 `master` 开发，严禁对共享分支执行 `git push --force`。
- **精确暂存**：严禁 `git add .`，始终显式指定文件路径 `git add <path>`。
- **消息文件约定**：Windows 环境下禁止使用 `-m` 参数；所有 commit、merge、annotated tag 必须先将消息写入临时纯文本文件，再执行：
  - `git commit -F <file>`
  - `git merge --no-ff -F <file>`
  - `git tag -a vX.Y.Z -F <file>`

## 2. 构建与导出约束

- **单一导出真源**：以下 4 个导出符号统一由 `src/bifrost.def` 控制：
  - `Bifrost_ConnectByHwnd`
  - `Bifrost_ConnectByPid`
  - `Bifrost_ProbeRefCountByPid`
  - `Bifrost_GetLastErrorMsg`
- **禁止重复导出修饰**：严禁在 `src/bifrost.cpp` 函数定义处添加 `__declspec(dllexport)`，否则与 `.def` 同时生效会触发 MSVC `C2375` 重定义错误。
- **构建脚本约定**：`scripts/build.cmd` 必须保持 `PATH` 优先探测工具链（优先 `where g++` / `where gcc` / `where windres`，未命中再回退 `C:\mingw64\bin\`），且仅在工具链目录下存在 `..\lib\libssp.a` 时按需链接 `-Wl,-Bstatic -lssp -Wl,-Bdynamic`。
- **CI 工具链与导出硬检**：GitHub Actions 在 `windows-latest` 使用 MSYS2 `UCRT64`（`mingw-w64-ucrt-x86_64-gcc`）编译，并在编译后通过 `objdump -p build/Bifrost64.dll` 逐一硬校验上述 4 个导出符号。

## 3. CI/CD 修改与测试规范

- **正式触发范围**：`.github/workflows/build.yml` 正式版 `on` 块仅监听 `master` 分支、`v*` tag 与 `workflow_dispatch`。
- **变更与验证闭环**：
  1. 从最新 `dev` 切出 `test/*` 分支（如 `test/ci-cd`），临时将 `on.push.branches` 指向该 `test/*` 分支。
  2. 推送至远端实测 GitHub Actions 构建与 Artifact 产出，确认全绿。
  3. `--no-ff` 合回 `dev` 后，在 `dev` 上将 `on.push.branches` 收敛回 `master` 并提交。
  4. 将 `dev` `--no-ff` 合并至 `master` 并推送。
  5. 确认 `master` CI 绿灯后，删除本地与远端 `test/*` 分支。

## 4. Release 发布文档规范

- **路径约定**：`docs/releases/vX.Y.Z.md`，文件名须与 Git Tag（`vX.Y.Z`）严格一致，随源码版本化管理。
- **编写时机**：必须在 `dev` 合入 `master` **之前**编写并提交（建议提交信息：`docs(release): add release notes for vX.Y.Z`），确保后续在 `master` 打 tag 时该文档已在目标 commit 树内。
- **自动引用**：`.github/workflows/build.yml` 的 `Publish release` 步骤在 `refs/tags/v*` 触发时自动检测 `docs/releases/$env:GITHUB_REF_NAME.md`；文件存在则使用 `--notes-file` 注入 Release 正文，不存在则安全回退至 `--generate-notes`。

## 5. 完整发版 SOP 与 Apache-2.0 分发标准

### 发版 SOP（Tag 手动、Release 自动）

1. 在 `dev` 同步更新版本元数据（`src/bifrost.rc`、`CITATION.cff`、`README.md`、`README.zh-CN.md`），集成全部发版内容与 `docs/releases/vX.Y.Z.md`，运行 `cmd /c scripts\build.cmd` 验证本地构建通过。
2. 将 `dev` 通过 `git merge --no-ff -F <file>` 合并至 `master`，推送 `master` 并等待 GitHub Actions CI 全绿。
3. 在 `master` HEAD 手动创建 annotated tag：`git tag -a vX.Y.Z -F <file>`。
4. 推送 tag：`git push origin vX.Y.Z`，由 CI 自动完成编译、打包、校验、构建溯源签发并创建 GitHub Release。
5. 严禁本地手工打包并拖拽上传 Release 资产。

### 双校验文件、构建溯源与 Apache-2.0 分发标准

- **构建溯源（SLSA Provenance Attestation）**：`.github/workflows/build.yml` 必须声明 `id-token: write` 与 `attestations: write`，通过 `actions/attest-build-provenance@v4` 对 `dist/Bifrost-<version>-win64.zip` 与 `build/Bifrost64.dll` 签发 Artifact Attestations；下游可通过 `gh attestation verify <file> -R zedeeee/Bifrost` 验证。

- **包内文件（`Bifrost-<version>-win64/`）**：
  - `Bifrost64.dll`（加载时校验精确文件名）
  - `SHA256SUMS.txt`（记录 `Bifrost64.dll` 的 SHA-256，两空格标准格式）
  - Apache-2.0 及必备文档：`LICENSE`、`NOTICE`、`CITATION.cff`、`README*`（`README.md`、`README.zh-CN.md`）
  - 开发与示例目录：`include/`、`bindings/`、`examples/`
- **Release 顶层资产**：
  - `Bifrost-<version>-win64.zip`
  - `Bifrost-<version>-win64.zip.sha256`（独立顶层 zip 校验文件，两空格标准格式）
