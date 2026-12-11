# 应用与文档启动兼容层

## 目标

外圈“应用”动作只控制由该动作启动的窗口，绝不根据同名进程扫描或接管用户已有会话。

## 启动会话

每个动作使用一个绑定键：普通快捷方式以快捷方式路径为键；浏览器额外包含规范化后的目标网址。

一次启动遵循以下流程：

1. 对关联应用的可见顶层窗口做快照。
2. 启动目标。
3. 仅登记快照中不存在的新窗口句柄。
4. 二次触发只最小化、恢复或关闭已登记句柄。
5. 若启动页句柄失效，按原始快照重新绑定替换后的新窗口。
6. 已登记窗口若被应用隐藏到托盘，二次触发优先恢复并置前，而不是再次发送关闭。
7. 找不到安全的新顶层窗口时，保留 6 秒等待期；到期后允许按原路径重新启动一次，并以 1.2 秒冷却防止连续触发创建多个窗口。

这套流程覆盖浏览器、PDF 阅读器以及存在启动页或进程交接的应用，同时避免影响手动打开的同名窗口。

文件夹是例外：Explorer 是常驻进程，文件夹绑定只按实际 Explorer 窗口路径判断。窗口不存在时会直接重新打开目标文件夹，不受旧 `explorer.exe` 进程影响。

## 管理员目标的独立启动

超级中键以普通权限运行时，应用模式仍先按原路径创建目标进程。只有返回
`ERROR_ELEVATION_REQUIRED`（错误码 740，需要提升权限）才改用
`ShellExecuteExW`（Windows 外壳启动接口）的 `runas`（以管理员身份运行）请求，
保留组装后的启动参数和工作目录。路径不存在、普通访问拒绝及程序格式错误不触发提权。

快捷方式的 `SLDF_RUNAS_USER`（以管理员身份运行标记）会随目标、参数和工作目录一并读取。
普通权限下，带此标记的程序快捷方式直接请求系统授权；超级中键本身已经以管理员权限运行时，
程序目标仍走原有启动和窗口会话逻辑。

目标的权限由 Windows 的 UAC（用户账户控制）授权决定，超级中键自身不重启或提升权限。
提权请求成功的目标独立运行：关闭目标进程句柄后即结束动作，不登记受控窗口，
不等待新窗口，也不对其执行第二次触发的关闭、最小化或恢复。之后再次触发仍只负责启动，
是否复用已有实例由目标程序决定。

授权成功、取消或失败时均从请求结束重新计算 1.2 秒冷却，避免较长授权等待后积压的触发立即再次请求授权。
用户取消授权时不自动重试，不登记 6 秒窗口等待会话，其他槽位仍可继续执行。
普通启动失败与提权回退之间重新核对急停和输入代次，已经取消的动作不继续请求授权。

`native_extended_action_launch`（应用启动权限回归）通过注入启动器模拟需要提权、授权成功、取消和其他失败，
并用真实普通权限测试窗口验证独立启动不受第二次触发控制；自动测试不弹出真实 UAC 授权界面。

### 权限回退验证记录（2026-12-11）

| 验证 | 已执行结果 |
| --- | --- |
| `./native/scripts/run-native-self-check.ps1 -Configuration Release`（发布配置原生自检） | 13 项全部通过，包含新增应用启动权限回归及原有普通应用窗口管理回归 |
| `./native/scripts/run-native-self-check.ps1 -Configuration RelWithDebInfo`（带调试信息的优化配置原生自检） | 13 项全部通过，诊断程序及匹配调试符号生成正常 |
| 最终修订的 Release（发布配置）内部构建及权限回退回归程序单独复跑 | 重新构建通过，新增权限回归通过 |

权限回退回归覆盖错误码 740 的单次回退、非提权错误不回退、快捷方式管理员标记、
中文及空格参数、浏览器配置与网址、默认工作目录、独立窗口不被二次触发关闭或最小化、
较长授权等待后的取消冷却、手动重试、后续槽位继续执行，以及普通启动和提权之间的急停。

未执行包含正式打包的仓库完整门禁，未替换正式输出或正在运行的程序。
真实 UAC（用户账户控制）界面的同意、取消和凭据输入仍需人工验收；上述自动化通过不代表已完成这部分实测。

## 兼容配置表

`MouseHookService` 中的 `CompatibilityProfiles` 仅描述已知应用的额外规则：

| 应用 | 独立启动 | 主窗口筛选 |
| --- | --- | --- |
| Excel | `/x` | `XLMAIN` |
| Word | 程序本体使用 `/w` | `OpusApp` |
| PowerPoint | 无强制实例参数 | `PPTFrameClass` |
| WPS Writer / 表格 / 演示 / PDF | 使用默认启动方式 | 通用新增窗口观察 |

未知应用不需要加入表即可获得通用窗口会话支持；只有启动页、实例转交或窗口类特殊时才增加专用规则。

## 文档与 WPS

文档通过 Windows 文件关联启动，并使用 `FindExecutable` 获取关联程序用于窗口观察。WPS 默认支持同一窗口多标签；当文档被复用到已有 WPS 窗口时，Windows 顶层窗口 API 无法安全区分其中单个标签。因此兼容层会正常打开文件，但不会最小化或关闭整个已有 WPS 会话。

若 WPS 配置为新开顶层窗口，或本次启动创建了新顶层窗口，兼容层会照常登记并精确控制该窗口。

## Shared WPS host safety

When a WPS document is handed to an existing tabbed host, the session is
activation-only: a second trigger may restore and foreground the recorded host,
but it never binds later splash or helper windows as the document window.
Tab selection is a one-time best-effort UI Automation enhancement. If WPS does
not expose a matching tab, the attempt is disabled for that session so it cannot
delay later triggers. This WPS-specific behavior is deliberately not applied to
other applications.
