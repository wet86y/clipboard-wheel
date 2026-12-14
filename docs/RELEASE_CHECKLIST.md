# 原生版本发布检查清单

## 仓库与结构

- [ ] 当前提交位于 `main`，工作区干净，仅包含预期 submodule SHA。
- [ ] `git submodule status --recursive` 没有 `-`、`+` 或 `U`。
- [ ] 根目录只维护 `native`、`shared`、`scripts`、`docs`、`assets` 等当前结构；没有恢复托管源码或历史构建目录。
- [ ] `SMK_VERSION`、标签和准备资产版本完全一致。

## 本地自动化门禁

- [ ] 在现有本地项目目录运行 `.\scripts\run-self-check.ps1`，不为发布擅自创建工作区或分支。
- [ ] 发布程序来自待发布提交的本地构建；未使用 GitHub Actions（GitHub 自动化工作流）或其他远端构建产物。
- [ ] 未新增、恢复或启用 GitHub 构建工作流；GitHub 构建结果不作为发布门禁。
- [ ] Release 与 RelWithDebInfo 的全部 CTest 通过。
- [ ] 两种配置的 `--verify-release` 返回 0，诊断配置生成 PDB。
- [ ] `artifacts\超级中键-win-x64` 只包含 `超级中键.exe`。
- [ ] `prepare-release-assets.ps1` 生成的大小、SHA-256、Tag、资产名和节点列表一致。

## 人工验收

- [ ] 按 `docs\ACCEPTANCE_TESTS.md` 验证文本、图片、轮盘、设置、托盘和突破动作。
- [ ] 验证 Windows 10/11 x64、普通权限、管理员重启和多 DPI/多显示器。
- [ ] 验证托管旧版 `v1.1.0 → v2.2.3`、`v2.0.2 → v2.2.3`、`v2.1.3 → v2.2.3`、`v2.2.0 → v2.2.3`、`v2.2.1 → v2.2.3`、`v2.2.2 → v2.2.3`，以及启动失败和健康超时回滚。
- [x] 已人工验证轮盘层级切换无阻塞，管理员/UAC 边界取消后不会锁定全局鼠标。
- [ ] 确认正式更新入口使用 `wet86y/clipboard-wheel`，Release 拒绝测试仓库参数。

## 发布

- [ ] 通过本地 `prepare-release-assets.ps1`（发布资产准备脚本）准备同一源码提交的产物，再通过本地 `publish-release.ps1`（发布资产上传脚本）上传；源码推送不能代替本地构建与验证。
- [ ] Release 资产包含项目许可证、NOTICE、第三方声明和 DesktopUpdateKit MIT 文本。
- [ ] 只有明确发布时运行 `.\scripts\publish-release.ps1 -Version <version> -Finalize`；上传完成后脚本自动执行轻量在线门禁。
- [ ] 在线门禁核对 GitHub 资产名称、数量、大小、`uploaded` 状态和服务器端 SHA-256 digest，并读取公开的 `latest/update.json` 与 `.sha256`。
- [ ] 默认不重新下载完整 EXE。仅在发布脚本或更新器变更、资产被覆盖、哈希/大小异常、重大版本或专项验收时执行完整回下载。
- [ ] 在线资产门禁不替代 Native C++ DesktopUpdateKit、原生 Stub、CTest 和 `--verify-release`；不得引入或调用托管下载器。
- [ ] GitHub Release 和源码推送分别核验；不得用本地旧资产冒充当前提交产物。
