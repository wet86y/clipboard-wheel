# 超级中键原生实现

此目录包含超级中键 2.x 的正式 C++20 实现。历史 .NET 8/WPF 基线保存在 Git 标签
`archive/net8-final`，不与当前源码混合维护。

## 本地构建

```powershell
.\native\scripts\build-native.ps1 -Configuration Release
.\native\scripts\run-native-self-check.ps1 -Configuration Release
```

脚本通过 Visual Studio Installer 定位 MSVC 和 CMake，不要求当前 PowerShell 已加载开发者环境。全部生成文件位于根目录 `build\native`。

## 轮盘与快捷设置

主剪贴板轮盘仅保留圆形六扇区和八扇区，设置页使用横向单选项。中心右键可原位进入设置轮盘，右键编辑四个开关及待清空历史动作，正常退出时统一应用并保存。

`core/QuickSettingsWheel`（快捷设置项目与差量草稿）维护开关联动；`ui/WheelWindow`（轮盘绘制与命中）按实际项目数均分并适配内容；`app/AppHost`（主程序协调）处理进入、提交、返回与异常取消。设置轮盘复用普通轮盘的基础尺寸，不沿用主轮盘的六区、八区数量限制。

具体交互、显示层级、旧配置迁移和测试边界见[设置轮盘设计](../docs/QUICK_SETTINGS_WHEEL_DESIGN.md)，用户操作见[使用说明](../docs/用户使用说明.md)，输入取消约束见[输入复位](../docs/INPUT_RECOVERY.md)。

## 多图剪贴板兼容

图片捕获开启时，`platform/windows/NativeClipboardPayload`（原始剪贴板格式捕获与回放）为图片历史保存可独立重建的应用对象数据。回放优先公开原始格式，并保留原有位图回退；不需要安装办公软件加载项或依赖其自动化接口。当前复制仍有效时直接复用系统剪贴板，历史去重同时考虑对象数据和图片摘要。

Excel（微软表格）已通过生产代码捕获与回放实测，WPS（办公软件）的原报告问题已由用户在外部电脑确认修复。具体格式、资源预算、运行期边界及验证证据见[多图剪贴板兼容设计](../docs/CLIPBOARD_IMAGE_COMPATIBILITY.md)。

`platform/windows/ClipboardService`（剪贴板服务）对图片暂时读取失败进行有限重试，按剪贴板序列与捕获代次取消旧任务；
锁屏、连接断开和睡眠分别跟踪暂停原因，全部恢复后延迟补读。`platform/windows/ImageClipboardPayload`（图片数据读取与转换）
在首选格式失败时继续尝试备用格式，并保留可诊断的错误码。图片和服务恢复测试使用独立内存来源与真实窗口定时器，
不写入用户剪贴板；Windows 10 长时间运行及真实锁屏／睡眠场景仍需实机验收。恢复边界见上述兼容设计，日志使用见
[诊断排查说明](../docs/DIAGNOSTIC_BUILD.md)。

## 运行与兼容边界

- 主程序使用 C++20、Win32、Direct2D/DirectWrite、WIC、OLE 和 C++/WinRT，不依赖 .NET 运行时。
- 原生构建使用现有 `SettingsVersion = 4`、应用数据目录、互斥体和自启动标识。
- `DesktopUpdateKit/native` 由根 CMake 直接引入，原生 Stub 以 RCDATA 嵌入单 EXE；`--verify-release`
  会离线验证资源、PE/x64 结构和区段边界。
- Release 与 `RelWithDebInfo` 的“关于”页均开放检查、下载、暂停、后台继续、节点切换和安装；
  Release 固定使用正式仓库，诊断配置可切换到隔离测试仓库。
- 默认版本集中由 CMake 的 `SMK_VERSION` 管理，当前正式原生目标为 `2.1.3`。诊断联网测试可用
  `--update-test-repository owner/repo` 隔离缓存和更新通道，Release 会拒绝该参数。
- 根目录 `scripts` 是正式构建、自检、资产准备和发布入口；`native/scripts` 只负责内部 CMake 构建与诊断。
