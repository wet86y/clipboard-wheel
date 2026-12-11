# GitHub Release（发布版本）资产约定

稳定版标签使用 `v<major>.<minor>.<patch>`，并必须与 `native/CMakeLists.txt` 中的
`SMK_VERSION`（程序版本号）一致。

## 构建来源与上传规则

GitHub 发布资产必须由当前本地项目源码构建。固定流程为：核对待发布提交，在本地运行仓库完整门禁，
通过本地脚本准备资产，核对版本、大小和 SHA-256（完整性摘要），得到明确发布授权后再上传。
正式程序和上传资产必须来自同一源码提交，不得直接复用未验证的旧程序。

不使用 GitHub Actions（GitHub 自动化工作流）编译、打包或生成发布资产，也不得下载远端构建产物后转为正式资产。
GitHub 构建结果不作为发布门禁；未经用户明确要求，不新增、恢复或启用 GitHub 构建工作流。
本地构建、完整门禁和资产准备均在现有项目目录执行，不为发布擅自创建工作区或分支。

GitHub 负责源码、版本标签和发布资产托管。源码推送不能代替本地构建；上传后必须通过
`scripts\verify-online-release.ps1`（在线资产校验脚本）核对真实公开入口的版本、资产、大小和摘要。
该在线校验不编译程序，不能替代本地门禁。

## 正式资产

每个正式 Release 上传：

```text
super-middle-key.exe
super-middle-key.exe.sha256
update.json
LICENSE
NOTICE
THIRD-PARTY-NOTICES.md
DesktopUpdateKit-LICENSE.txt
```

## 本地准备流程

以下命令均在本地项目目录执行：

```powershell
.\scripts\run-self-check.ps1
.\scripts\prepare-release-assets.ps1 -Version 2.2.1 -ReleaseNotes "..."
```

资产生成到 `build\release-assets\v2.2.1`。程序资产使用 ASCII 名称，应用落地名称仍为
`超级中键.exe`。`update.json`、SHA-256 和许可证资产由 DesktopUpdateKit 共享工具生成；
SHA-256 只证明完整性，不代替代码签名。
