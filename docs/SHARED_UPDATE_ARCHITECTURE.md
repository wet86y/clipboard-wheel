# DesktopUpdateKit 子模块架构

`shared\DesktopUpdateKit` 是独立 Git 仓库。主仓库只记录经过验证的提交 SHA，不复制更新实现，
也不自动跟随远程分支。

## 原生接入

- 根 CMake 通过 `add_subdirectory` 引入 `DesktopUpdateKit/native` 静态库。
- 原生 Stub 作为 RCDATA 嵌入 `超级中键.exe`；`--verify-release` 离线检查其 PE/x64 结构。
- `NativeUpdateCoordinator`（原生更新协调器）持有检查、下载、暂停、继续、取消、节点切换和安装会话。
- `release.config.json` 保存宿主仓库、资产、下载节点和发布目录；资产准备和上传仍复用子模块工具。
- 更新界面由宿主设置窗口维护，共享组件不拥有页面布局。

## 宿主和共享组件的职责

- 宿主为每次检查和每次新下载分配代次，按修订号提交状态。检查失败时清除旧候选，下载失败或取消时保留当前候选，已校验文件仍可用时允许重试启动安装助理。
- `start_download`（启动新下载）从设置草稿读取本次加速选择，交给共享库的 `DownloadSession::start`（启动下载会话）。保存只修改默认偏好，暂停后继续沿用已有会话。
- `settings_closed`（设置窗口已收起）在普通关闭或保存成功后统一处理。明确转入后台的会话继续运行，其余前台下载调用 `pause_when_ui_closes`（界面关闭时暂停）。
- 共享库继续负责传输、摘要校验和安装事务。宿主的 `UpdateMailbox`（更新通知队列）在窗口端合并普通进度，保留关键状态顺序，不改变共享库的回调协议。字段说明和测试边界见[程序内更新设计](UPDATE_DESIGN.md)。

## 修改顺序

1. 在 DesktopUpdateKit 独立仓库创建分支、测试、提交并合入其 `main`。
2. 回到本仓库，将 gitlink 固定到已推送的合并提交。
3. 运行根仓库 Release、RelWithDebInfo、CTest、替换和回滚门禁。

不得让主仓库引用只存在于本机或已被强制改写的子模块提交。

## 发布边界

- 主项目采用 Apache-2.0，DesktopUpdateKit 采用 MIT。
- 正式资产同时携带双方许可证和第三方声明。
- `update.json` 只描述版本、固定 Tag、资产、大小、SHA-256 与 HTTPS 节点。
- 第三方节点只能改变传输路径，不能决定版本、资产或校验值；官方直连始终是强制兜底。

宿主发布入口在上传资产后会调用 `scripts\verify-online-release.ps1`。默认校验 GitHub 资产元数据、大小、服务器端 SHA-256 digest，以及公开的 `update.json` 和 `.sha256`；不会重新下载完整 EXE。只有发布脚本或更新器发生变化、资产被覆盖、校验异常、重大版本或专项验收时，才增加完整 EXE 回下载。

该脚本只负责上传后的宿主无关在线校验，不调用或替换更新器实现。超级中键继续使用 Native C++ DesktopUpdateKit、原生 Stub、CTest 和 `--verify-release`；轻量在线门禁不能替代这些原生发布门禁。
