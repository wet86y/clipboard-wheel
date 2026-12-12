<p align="center">
  <img src="assets/app-logo.png" width="88" height="88" alt="超级中键标志">
</p>

<h1 align="center">超级中键</h1>

<p align="center"><strong>按住中键，划选历史，松手粘贴</strong></p>

<p align="center">
  <a href="https://github.com/wet86y/clipboard-wheel/releases/latest"><img alt="最新版本" src="https://img.shields.io/github/v/release/wet86y/clipboard-wheel?label=%E6%9C%80%E6%96%B0%E7%89%88%E6%9C%AC&amp;color=50c878"></a>
  <a href="LICENSE"><img alt="开源许可 Apache 2.0" src="https://img.shields.io/badge/%E8%AE%B8%E5%8F%AF-Apache%202.0-blue"></a>
  <img alt="平台 Windows 10 / 11 64 位" src="https://img.shields.io/badge/%E5%B9%B3%E5%8F%B0-Windows%2010%20%2F%2011%20x64-0078d4">
  <img alt="单文件免安装" src="https://img.shields.io/badge/%E8%BF%90%E8%A1%8C-%E5%8D%95%E6%96%87%E4%BB%B6%E5%85%8D%E5%AE%89%E8%A3%85-orange">
  <img alt="轮盘 6 或 8 个扇区" src="https://img.shields.io/badge/%E8%BD%AE%E7%9B%98-6%20%2F%208%20%E6%89%87%E5%8C%BA-8b5cf6">
</p>

## 关于项目

你是否厌倦了在多个窗口之间反复复制、粘贴和寻找历史内容？

超级中键是一款面向 Windows 的原生剪贴板轮盘工具。按住鼠标中键即可呼出轮盘，从最近复制的内容中快速选择，松开鼠标后直接粘贴到当前窗口。

本项目代码由 AI 全权编写。

运行环境：Windows 10 1809 及以上或 Windows 11 x64，以及一个坚固的鼠标中键。

[**下载最新稳定版**](https://github.com/wet86y/clipboard-wheel/releases/latest) · [使用说明](docs/用户使用说明.md) · [设置速查](assets/超级中键-正式版/超级中键-P2-章节与速查.txt)

单文件免安装，双击即可运行。

## 基础轮盘与突破动作演示

<p align="center">
  <a href="https://www.bilibili.com/video/BV1d5yczoECj/?p=1"><img src="assets/video-p1.jpg" alt="功能演示" width="760"></a>
</p>

<p align="center">
  <a href="https://www.bilibili.com/video/BV1d5yczoECj/?p=1"><strong>功能演示</strong></a>
</p>

## 功能

| 功能 | 使用方法与效果 |
|---|---|
| 中键轮盘 | 按住滚轮，指向要粘贴的内容，松手粘贴。移回中心再松手即可取消。没有历史记录时也能呼出轮盘。轮盘打开时会拦截滚轮误触，避免演示文稿意外翻页。 |
| 快捷复制 | 选中文字，划向绿色「复制」扇区，松手复制。可以连续复制多项，再按需要的顺序粘贴。 |
| 剪贴板历史 | 保留最近 8 条记录，启动时尝试从系统剪贴板历史导入。右键锁定常用记录，再次右键解锁。 |
| 表格与富文本 | 支持纯文本、网页富文本、带格式文本和分隔符表格。在支持相应格式的表格区域粘贴，可保留单元格结构和格式。 |
| 清洗粘贴 | 表格粘贴到纯文本框时，可去掉列间空白。再开启「换行清洗」，就能把多行拼成一段。 |
| 图片粘贴 | 开启「捕获图片」后，从缩略图选取原图粘贴。来源和目标软件都支持时，表格里的多张图片还能分别移动。 |
| 设置轮盘 | 按住中键，在轮盘中心点右键，即可切换复制、图片和清洗选项，或清空历史。 |
| 突破轮盘 | 向外划出内圈，触发快捷键或打开应用、文件、文件夹和网页。上、下、左、右各有 3 个位置。 |

## 设置要点

<p align="center">
  <a href="https://www.bilibili.com/video/BV1d5yczoECj/?p=2"><img src="assets/video-p2.jpg" alt="设置教程" width="760"></a>
</p>

<p align="center">
  <a href="https://www.bilibili.com/video/BV1d5yczoECj/?p=2"><strong>设置教程</strong></a>
</p>

| 设置 | 要点 |
|---|---|
| 轮盘外观 | 圆形轮盘默认 6 个扇区，可改为 8 个。调大轮盘可增加预览空间，调大中心死区可减少误选，降低透明度可看见下方文字。 |
| 快捷复制 | 默认开启，占用最后一格。关闭后，这一格也能显示历史。只有历史扇区可以锁定。 |
| 捕获图片 | 默认关闭。开启并保存后再截图或复制图片。 |
| 表格文本清洗 | 默认关闭。去掉表格纯文本中的横向空白、中英文引号和首尾空行，保留正文换行。需要保留空格或引号时请关闭。 |
| 换行清洗 | 默认关闭。开启后进一步合并正文各行。在设置轮盘中打开它会同时开启「表格文本清洗」，关闭后者则两项都关闭。原始历史记录保持不变。 |
| 突破轮盘 | 打开总开关，点击预览中的外圈位置，选择「快捷键」或「应用」。经常误入外圈时，可以调大「边界缓冲区」。 |
| 启动与权限 | 可按需开启「开机自启动」。需要向管理员窗口粘贴或发送按键时，开启「管理员模式运行」并按提示重启。 |
| 检查更新 | 在「关于」页检查更新，发现新版本后下载，校验完成后点「立即安装」。 |

## 托盘操作

| 操作 | 效果 |
|---|---|
| 左键单击图标 | 蓝色表示启用，灰色表示暂停。暂停时仍会记录剪贴板，再点一次恢复。 |
| 右键单击图标 | 切换轮盘状态、打开设置、清空历史或退出。重复打开设置会激活已有窗口。 |
| 快速暂停 | 半秒内连按两次 `Esc`（取消键），或连按两次同一侧的 `Win`（系统键），即可取消当前操作并暂停轮盘。 |

清空历史会一并清除锁定项，系统剪贴板历史不受影响。退出程序后，本次轮盘历史与临时锁定会释放。程序只运行一个实例，设置保存在 `%AppData%\超级中键\settings.json`（用户配置文件）。

## 开源许可

主项目采用 [Apache 2.0 开源许可证](LICENSE)。共享更新组件 [DesktopUpdateKit（桌面更新工具包）](shared/DesktopUpdateKit) 以子模块接入，采用 MIT 开源许可证。详见[版权声明](NOTICE)和[第三方许可说明](THIRD-PARTY-NOTICES.md)。

## 项目文档

| 主题 | 文档 |
|---|---|
| 使用与排查 | [用户使用说明](docs/用户使用说明.md) · [图片兼容性](docs/CLIPBOARD_IMAGE_COMPATIBILITY.md) · [输入恢复](docs/INPUT_RECOVERY.md) · [诊断与排查](docs/DIAGNOSTIC_BUILD.md) |
| 轮盘与应用 | [设置轮盘](docs/QUICK_SETTINGS_WHEEL_DESIGN.md) · [突破轮盘](docs/EXTENDED_WHEEL_DESIGN.md) · [应用启动兼容性](docs/LAUNCH_COMPATIBILITY.md) |
| 构建与发布 | [构建产物约定](docs/BUILD_OUTPUT_CONTRACT.md) · [人工验收清单](docs/ACCEPTANCE_TESTS.md) · [发布检查清单](docs/RELEASE_CHECKLIST.md) |
| 更新机制 | [共享更新组件架构](docs/SHARED_UPDATE_ARCHITECTURE.md) · [下载、校验与回滚](docs/UPDATE_DESIGN.md) |

## 构建与诊断

主程序使用 C++20 编写，源码位于 `native`（原生程序目录）。首次克隆时一并初始化共享更新子模块。

```powershell
git clone --recurse-submodules https://github.com/wet86y/clipboard-wheel.git
cd clipboard-wheel
```

已有工作区可执行 `git submodule update --init --recursive`（初始化并同步子模块）。在项目根目录打开 PowerShell（命令行终端），构建脚本会通过 Visual Studio（开发环境）的安装程序定位 MSVC（微软编译器）、CMake（构建工具）和 Windows SDK（系统开发包）。

| 用途 | 命令 | 产物与检查 |
|---|---|---|
| 诊断运行 | `.\scripts\run-dev.ps1` | 启动带调试符号的优化版，生成 `build\bin\RelWithDebInfo\超级中键.exe` 和对应的调试符号文件。 |
| 正式打包 | `.\scripts\build-release.ps1` | 生成 `artifacts\超级中键-win-x64\超级中键.exe`，正式目录只保留这一个可执行文件。 |
| 提交前自检 | `.\scripts\run-self-check.ps1` | 构建正式版和诊断版，运行全部测试，检查调试符号与资源，重新生成正式包。 |

诊断版日志位于 `%LOCALAPPDATA%\超级中键\logs\native-diagnostic-*.log`，采用 UTF-8（通用字符编码），每行一条结构化记录。日志不记录剪贴板正文、图片内容、完整路径、网址、窗口标题或用户输入。正式版不写运行日志。

<details>
<summary>查看源码结构与构建目录</summary>

主程序使用 Win32（系统接口）、Direct2D（二维绘图）、DirectWrite（文字渲染）、WIC（图像编解码）、OLE（对象链接与嵌入）和 C++/WinRT（系统运行时接口）。正式版不依赖第三方运行时。

| 模块 | 职责 |
|---|---|
| `native/app` | 进程入口、应用调度、启动与退出顺序 |
| `native/ui` | 轮盘和设置窗口、图形与文字渲染、显示缩放与设备重建 |
| `native/platform/windows` | 剪贴板、输入钩子、窗口与权限边界、设置持久化 |
| `native/core` | 历史、布局、选择和可独立测试的业务逻辑 |
| `native/updater` | 主程序与更新组件之间的适配 |
| `shared/DesktopUpdateKit` | 独立维护的下载、校验、替换与回滚组件 |

共享更新组件以静态库接入主程序，更新引导程序作为资源嵌入正式可执行文件。`build\native` 存放中间文件和测试程序，`build\bin` 存放便于人工运行的应用产物。请通过仓库脚本生成产物，勿手工修改。

</details>
