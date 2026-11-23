# 开发版启动

在项目根目录双击 `start-owo-dev.cmd`：编译当前工作区的 Release 内核和
x64/x86 TSF，重启 Core/ModelHost，注册开发版输入法并打开记事本。
已有应用可能仍加载旧 TSF；请在新窗口中测试，必要时按 Win+Space 选择 OwO。

入口脚本可从任意工作目录调用，并转发额外参数，例如：

```powershell
D:\0program\OwO\start-owo-dev.cmd -OpenSettings
D:\0program\OwO\start-owo-dev.cmd -DisableModelHost
```

日常开发和候选回归以不启动 Stanza 为基线。常规入口只支持现有的 libime 排序，
加 `-DisableModelHost` 可进一步只测 Core。Stanza 权重只在模型管理器里手动下载；
下载权重不会改变普通启动行为。需要重做实验时使用[独立的 Stanza A/B 流程](stanza-dependency-parser.md)。

启动 Core 不再隐式安装、授权或激活五笔插件，不影响现有插件的启用状态。
需要部署五笔开发插件时显式添加 `-DeployWubi86`；未签名开发包仍要求
明确了解风险并传入 `-AcceptDevelopmentPackageRisk`，普通启动不需要该参数。

不重新编译、仅启动已有开发构建：

```powershell
& D:\0program\OwO\scripts\start-dev.ps1 -BuildDirectory D:\0program\OwO\build\windows-release\Release -RestartCore -OpenNotepad
```

脚本会检查进程路径、输入法激活状态和 Core 管道是否就绪后才报告启动成功。
此流程会更新本机开发版注册，但不会打包或发布发行版。

已有测试 Core 时，可只打开指定的设置中心发布目录，不重编、不重启 Core，也不关闭已有窗口：

```powershell
& .\scripts\open-active-settings.ps1 -PublishDirectory build\settings-publish\win-x64
```

脚本只连接当前用户、当前会话中从本工作树运行的 Core，自动沿用它的配置路径。
添加 `-CheckOnly` 可只检查发布目录和配置路径，不打开窗口；如果指定的发布目录不完整，
脚本会报错，不会自动打开旧版本。

设置中心构建遵循 `global.json` 的 SDK 版本。若发行构建已在
`build/dependencies/dotnet-<版本>/` 准备了对应 SDK，
`build_settings_center.ps1` 会优先使用它；否则使用系统 `dotnet`。
该选择不修改系统 SDK 或全局 PATH。
