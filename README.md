# OwO 输入法

安装、日常使用、源代码环境配置、构建运行、测试调试与打包的统一入口见[项目使用及源代码环境配置与运行说明书](docs/project-usage-and-development-guide.md)。

OwO 是面向 Windows 11 x64 的模块化中文输入法。全拼是默认输入方案；解析、候选服务和设置层允许切换或扩展其他编码方案。基础输入、词典查询和上屏均可离线运行；智能排序不可用时保留基础候选。明确选择的插件输入方案不可用时保留编码，不自动切回拼音。

当前版本：`0.3.5`（[更新说明](docs/releases/0.3.5.md)）

项目交付资料集中在 [`docs/owo-project-blueprint/`](docs/owo-project-blueprint/)；从[七项独立文档导航](docs/project-architecture.html)进入功能架构、技术架构、服务清单、业务调用、API 与数据、验收清单、项目结构与编码规范。各文档分别标注当前实现与未来可加入方向。

## 功能概览

- Windows TSF 输入链路，Direct2D、DirectWrite 候选窗口
- 可选输入方案：全拼、精确编码；已授权插件输入方案（实验性，见[接入说明](docs/plugins/input-schemes.md)）
- 全拼支持完整/不完整拼音、首字母缩写、混合缩写和可切换纠错
- 句子、字典词和单字候选分区；分页、展开、点击与滚轮操作
- 本地词频学习与 libime 中文上下文排序
- 预编辑编码光标、候选暂存、中文标点及可配置的多组快捷键
- WinUI 3 设置中心，按输入方案、候选、学习、快捷键和插件分区，支持全局搜索
- WinUI 3 三步安装向导，将软件介绍、安装选项和安装进度分别呈现
- `.owopkg`、ZIP、文件夹插件安装；高权限插件逐版本告知并授权
- 官方候选主题、Unicode 符号列表和 Agent IPC 连接器

## 安装与使用

使用前请阅读[输入环境与高级编辑使用协议](packaging/windows/USER-AGREEMENT.zh-CN.md)。

运行 `OwO-Input-Method-0.3.5-windows-x64-Setup.exe`，允许系统管理员授权后，由 Setup 解包并启动 WinUI 3 安装助手：先查看软件介绍，再选择安装位置和快捷方式，最后确认安装并查看进度。随包插件可跳过，新插件仍需明确授权；已有同版本插件保留本机设置。安装助手自带运行时，无需另外安装 .NET 或 Windows App SDK。也可解压便携包后双击 `Install-OwO.cmd` 使用脚本入口（不自动导入插件）。系统需要 Windows 11 x64，以及“中文（简体，中国）”语言和基本输入支持；不要求把中文设为 Windows 显示语言。

安装完成后按 `Win + Space` 选择 OwO Input Method。常用入口：

- 设置中心：开始菜单中的“OwO 输入法设置”，或 `Open-OwO-Settings.cmd`
- 重启服务：`Start-OwO.cmd`
- 卸载：开始菜单卸载项，或 `Uninstall-OwO.cmd`

用户配置、词频和日志位于 `%LOCALAPPDATA%\OwO\InputMethod`。卸载助手默认勾选「保留我的用户数据」；取消勾选并再次确认才会删除该目录。卸载进度和错误可在「卸载详情」中查看。

开发环境可运行 `open-owo-uninstaller.cmd` 打开模拟卸载界面，或运行 `scripts\test_uninstall_ui.ps1` 验证流程。两者都不会卸载本机输入法。

## 默认按键

| 操作 | 默认按键 |
| --- | --- |
| 选择首候选 | `Space` |
| 选择编号候选 | 数字键 |
| 上一页 / 下一页 | `[` 或 `-` / `]` 或 `=` |
| 自动展开并选中上一页 / 下一页 | `↑` / `↓` |
| 移动预编辑光标 | `←` / `→` |
| 移动应用文本光标 | `Shift+方向键`，默认不扩展选区 |
| 切换中英文 | `Ctrl+Space` |
| 全屏游戏：切换操作 / 文字输入 | `Ctrl+Shift+Space` |
| 切换全拼纠错 | `Ctrl+Q` |
| 直接输出当前字母 | `Enter` |

快捷键可在设置中心启用、关闭、改键或添加多组绑定。

全屏游戏模式默认开启，可在「快捷键 → 全屏游戏模式」关闭或改键。进入被识别的全屏游戏后，OwO 暂时使用纯净键盘；除场景切换键外，按键直接交给游戏。打开游戏聊天框后按一次场景切换键即可用原输入方案选词，再按一次返回游戏操作（未确认的预编辑会取消）。离开游戏窗口恢复进入前的方案，不更改默认设置。

无边框全屏时，只有主动使用场景切换快捷键才会在右下角短暂列出「游戏操作」和「游戏输入」，并标出当前场景；进入或切回游戏不会弹出列表。列表不会抢走游戏焦点。Minecraft Java 版的全屏 SDL / GLFW 窗口也可识别。在输入场景，OwO 已处理的字母、选词或翻页键不会再作为普通键盘消息交给游戏，直到该键松开；未被输入法使用的按键仍交给游戏。

Minecraft 的 SDL3 聊天框有时不报告输入类型。此时只有游戏明确启用了该窗口的文本输入，且 Windows 确认可在当前光标插入文字，OwO 才允许内置方案显示和提交候选。这个兼容路径不读取聊天前文、不记录词频，也不调用 Agent 或在线模型。明确标识为受保护、只读或禁用的输入框不会启用此路径。

若游戏另外读取原始键盘输入或直接轮询按键状态，OwO 不会拦截这些通道。Windows 报告独占全屏或无法确认能安全显示浮窗时，OwO 不强行覆盖游戏；可切到无边框全屏查看场景列表。

设置中心搜索支持直接查找页面名及常见别名，如「切页」「字典」；用 `page:`、`setting:`、`key:` 或 `plugin:` 可限定类别。

全拼候选上屏后，`Ctrl+Z` 仍由应用撤销。若 OwO 能确认应用恰好撤掉同一位置最近一次的候选上屏，候选栏会恢复原拼音和手动分隔，供重新选词。可在「候选与输入 → 确认与上屏」关闭，默认开启。记录只在内存中保留一条、最多 10 秒；应用合并撤销多次编辑或无法验证时，不恢复候选栏。

候选栏跟随输入光标移动，避开任务栏和屏幕边缘。应用不提供可用的光标位置时，候选栏显示在该应用所在屏幕的右下角，可在「通用设置 → 使用偏好 → 候选栏备用位置」改选其他角落。关闭 Windows 的动画效果后，候选栏位置直接切换。

展开列表会高亮当前选中页，数字键和空格选择该页内的候选；点击页内空白可切换高亮页，点击候选直接上屏。`↑`/`↓` 首次按下会展开并向对应方向切换一页，收起后保留选中页。详见[展开页选择](docs/expanded-candidate-pages.md)。

仅一次的学习记录会快速衰减优先级，重复确认的词保持稳定学习；词条不会因此删除。详见[单次学习衰减规则](docs/singleton-learning-decay.md)。

设置中心「词库管理器」以搜索栏与卡片管理独立字典，支持 Gboard 个人词典、Rime 文本词典、CSV、TSV 和 OwO JSON 导入。原「用户词库」作为其中一个项目，保留学习数据与编辑、清除、备份功能。详见[字典导入与管理](docs/dictionaries.md)及[用户词库与备份](docs/user-lexicon-editor.md)。

设置中心「通用设置」支持配置导入/导出，导入前校验、确认并备份原配置；不包含词库、插件配置或权限。配置项按输入方案能力启用，不支持的功能保留原值。详见[配置备份与迁移](docs/settings-transfer.md)与[设置模块化](docs/settings-modularity.md)。

「通用设置 → 更新与资源下载」可检查官方 GitHub 正式版并经确认下载更新、词库和模型；模型不自动切换。[插件管理器](docs/plugin-manager.md)提供已安装管理、在线发现、搜索、状态筛选、历史版本与权限维护，插件仍需独立授权。详见[更新、资源目录与发行流程](docs/online-distribution.md)。

词库管理器的“发现词库”支持从雾凇拼音、维基、萌娘、THUOCL、CC-CEDICT 联网下载和转换，导入前显示选取范围、待补编码与来源，默认不启用。容量限制和许可、校验差异见[在线词库](docs/dictionary-discovery.md)。

## Agent 模式

0.2.9 新增[模型管理器与选区大模型](docs/model-manager.md)：管理用户自己的模型 API，选中文字后按 `v`、再按数字键选择翻译、润色、代码纠错或内容生成，成功后直接替换选区。默认关闭，需单独确认网络与隐私提示；与 libime 和 Agent 插件独立。

安装并明确授权官方 Agent IPC 连接器后，以小写 `v` 作为拼音串首字符进入 Agent 模式，例如 `vbangwozhaowenjian`。`v` 仅是模式标记；后续内容仍可生成并选择拼音候选，但不会作为普通文本立即上屏。请求完整消耗或用户确认后，连接器会将经过限长和脱敏的数据发送给用户配置的本机第三方 Agent。

Agent 返回的自然语言只用于显示，控制行为必须使用结构化命令 ID。协议支持把意图拆成带原拼音区间的槽位；候选选择可只锁定或修改一个槽位，不重新发送整句，也不直接上屏。删除文件、执行程序、账户、支付、凭据和系统设置等高风险操作不能由候选框直接授权。详见：

- [权限与隐私说明](docs/plugins/agent-ipc-privacy.md)
- [第三方 Agent 接入规范](docs/plugins/agent-ipc-integration.md)
- [模拟 Agent 联调指南](docs/plugins/agent-ipc-mock.md)

## 插件开发

插件 API v1 支持隔离的进程插件和不执行代码的声明式资源插件。插件必须声明权限，不能加载进 TSF 或 Core Service。入门与接口清单见 [插件开发指南](docs/plugins/development.md)，安全边界见 [插件安全基线](docs/security/plugin-baseline.md)。官方插件源码集中在 [`plugins`](plugins)。

## 构建与打包

开发调试可使用独立的 `owo-dev.cmd`：支持隔离候选回放、插件服务调用、输入方案与模型测试。它默认不进入发行包、不连接日常 Core；完整命令和权限边界见[开发 CLI](docs/developer-cli.md)。

批量拼音与候选质量评测支持 JSONL/TSV、首选/首屏/Top-K/MRR、分割与耗时统计、失败集回放和版本报告对照，见[CLI 用户手册](docs/cli-user.md)与[AI/CI 接口手册](docs/cli-ai.md)。

安装版可在“调试与性能”测量内置候选主链路的分阶段耗时、P50/P95 和请求时间线，并导出不含输入原文的本地报告。默认关闭、不自动上传；详见[候选性能诊断](docs/candidate-performance-debugging.md)。

需要 Visual Studio 2022 Build Tools、MSVC x64/x86、CMake 3.25+、.NET 10 SDK 和 Windows 11 SDK；Setup 打包另需 Inno Setup 6/7（可通过 `-CompilerPath` 指定编译器）。完整环境准备、词典与 libime 依赖、开发启动、测试和发行步骤见[项目使用及源代码环境配置与运行说明书](docs/project-usage-and-development-guide.md)。

```powershell
cmake --preset windows-debug
cmake --build --preset windows-debug
ctest --preset windows-debug

cmake --preset windows-release
cmake --build --preset windows-release
.\scripts\build_settings_center.ps1 -Configuration Release
.\open-owo-installer.cmd
.\scripts\package_plugins.ps1
.\scripts\package_release.ps1 -Version 0.3.5 -BundledPluginDirectory .\artifacts\plugins
.\scripts\package_setup.ps1 -Version 0.3.5
.\scripts\package-agent-sdk.ps1 -Version 1.2.0
```

`open-owo-installer.cmd` 会重新发布设置中心、在 `build\installer-preview` 生成临时完整安装暂存目录，并打开 WinUI 3 安装界面；它不会自动执行安装。

安装向导的三个主页面可分别运行 `open-owo-installer-start.cmd`、`open-owo-installer-options.cmd` 和 `open-owo-installer-progress.cmd` 预览。检查中、选项就绪、安装中、成功和失败等状态仍可通过原有的 `open-owo-installer-checking.cmd`、`open-owo-installer-ready.cmd`、`open-owo-installer-installing.cmd`、`open-owo-installer-success.cmd` 和 `open-owo-installer-error.cmd` 查看。阶段预览会禁用所有真实安装操作。

## 许可与完整性

- OwO 源码：`GPL-3.0-only`
- libime / Fcitx5Utils：`LGPL-2.1-or-later`
- 第三方许可：发行包 `LICENSES` 目录

当前构建未进行商业代码签名。请只从可信来源获取，并核对发行目录中的 `SHA256SUMS.txt`。

Setup 引导与 WinUI 安装助手的构建、安全校验与测试说明见 [WinUI 安装器](docs/standalone-winui-setup.md)。

## 一键配置环境依赖

新环境可运行 `setup-owo-environment.cmd`：安装缺失的必需系统工具，准备项目本地 .NET SDK、rime-ice 词典和 libime 模型，并完成基础构建。只读检查使用 `scripts/setup-development-environment.ps1 -CheckOnly`。
