# 全拼整句依存分析实验：Stanza

这是默认关闭的开发模式后置排序实验。正式安装包与便携二进制包不包含 Stanza worker、Python、PyTorch 或模型权重；正常安装和开发启动也不会下载或启动 Stanza。它独立于内置「句法搭配」和 RIME-LMDG，也不生成 0 号候选。

[Stanford Stanza](https://stanfordnlp.github.io/stanza/pipeline.html) 简体中文 GSDSimp 流程输出分词、词性和完整 UD 依存树。OwO 将真实依存边与内置语料搭配比对，需要词对、关系和中心词方向同时匹配，允许超出原来三词间隔的依存关系。不是用“能否解析”给整句判对错：Stanza 可为不自然的候选也分配一棵树。结果只能交换同页、同分区且消费全部拼音的相邻整句；不移动个人学习或上下文优选，不召回隐藏候选，也不能补回未生成的句子。

后台最多分析 6 条、每条 3–24 个汉字且与首项长度最多差一字的候选；只有全拼整句存在不同的精确分割、基础评分相近，且没有用户手动分隔时，才允许跨分割交换。跨字数证据按句长归一，避免长句靠更多依存边占优。首选跨分割换位后预览同步更新。不会把拼音、应用名称、周围文本或用户词库传给解析器。进程预热一次，复用模型；超过预算、退出或依存树校验失败时保留基础候选。Windows 开发版通过 ModelHost 或隔离 CLI 使用；不替换智能排序默认值。

## 准备与查看依存树

模型管理器可以手动下载离线权重和 `resources.json`（约 419.8 MiB）。它不会额外安装 Python/PyTorch，也不会启动或启用 Stanza。默认存于 `%LOCALAPPDATA%\OwO\InputMethod\models\stanza\zh-hans-gsdsimp-v1.10.0`；自定义配置根时使用该根下的 `models`。此目录可直接作为下面的 `--models` 或 `--stanza-models` 参数。

试验通常还需在项目根目录手动准备可信 Python 3.12 环境及依赖。例如，已用模型管理器下载权重时：

```powershell
python -m venv .\build\dependencies\stanza-cpu
$python = (Resolve-Path .\build\dependencies\stanza-cpu\Scripts\python.exe).Path
$worker = (Resolve-Path .\tools\stanza_dependency_worker.py).Path
$models = Join-Path $env:LOCALAPPDATA 'OwO\InputMethod\models\stanza\zh-hans-gsdsimp-v1.10.0'
& $python -m pip install 'torch==2.6.0' 'stanza==1.10.1'
& $python $worker --models $models --parse '学生已经参加会议' '他支付了这些劫匪的账单'
```

也可将 `$models` 指到独立的实验目录，手动运行 `& $python $worker --models $models --prepare` 下载，或按[官方离线布局](https://stanfordnlp.github.io/stanza/download_models.html)复制已准备好的资源。`--parse` 不会自动下载。请只使用可信、明确指定的 Python、脚本和权重；[官方简体中文模型卡](https://huggingface.co/stanfordnlp/stanza-zh-hans)标注 Apache-2.0。这里不打包权重，未来若计划随包分发，还需核对固定版本及各依赖的通知和许可。

## 用真实候选 A/B

使用现有开发 CLI 的隔离测试目录（须先 `init`），关闭学习，记录基础与重排的首选、首屏、退步数和 P95：

```powershell
& $cli --dev --root $testRoot input batch --file .\tests\engine\syntax_collocation_ab.jsonl `
    --lexicon $lexicon --report stanza-base --check-expanded --allow-misses
& $cli --dev --root $testRoot input batch --file .\tests\engine\syntax_collocation_ab.jsonl `
    --lexicon $lexicon --report stanza-on --check-expanded --allow-misses `
    --model-backend stanza --run-model --stanza-python $python --stanza-worker $worker `
    --stanza-models $models --model-timeout-ms 150
```

显式选择 `--model-backend stanza --run-model` 仅为本次隔离 A/B 开启 Stanza，不改用户配置。已有开发 Core 也可以配套启动显式指定三个路径的 `owo_model_host.exe --stanza-python <exe> --stanza-worker <py> --stanza-models <目录>`；该实验后端与同一 ModelHost 的 libime 后端互斥。此时需保留 Core 的 `--model-host`，并分别开启「智能模型排序」和「启用 Stanza（测试）」。优先使用隔离 A/B，不必停止本机的现有 ModelHost。

设置中心 → 学习与排序 →「句法分析（测试）」行右侧是独立的 Stanza 总开关；点击该行其他位置进入明细。新配置与未显式保存该开关的旧配置一律关闭；已显式记录的开关状态正常保留。关闭后，已加载的 Stanza 保持预热但不再解析新的输入法候选，旧请求不能改变列表；打开后即恢复，无需重启。总开关不自动下载或启动模型，只在已加载本地 Stanza 且「智能模型排序」开启时生效；libime、RIME-LMDG 和「句法搭配（实验）」不受影响。

总开关开启时，可用「比较不同拼音分割生成的整句」单独控制跨分割比较。关闭子开关后，Stanza 仍能比较同一分割下符合条件的相邻整句；不会为跨分割比较解析候选。关闭总开关会保留子开关的值。手动分隔的输入始终不能跨分割换位。

跨分割专项使用 `tests/data/stanza-cross-boundaries.jsonl`；报告的 `preview` 与 `final_preview` 分别对应基础首屏与完成模型细化后的拼音预览。

## 首轮实测

Windows x64、Python 3.12、PyTorch 2.6.0 CPU、Stanford 1.10.1、0.3.4 随包词库，24 条现成句法样例。本机离线确实输出了「支付这些账单的劫匪」的 `acl:relcl(劫匪, 支付)` 和 `obj(支付, 账单)`；「他支付了这些劫匪的账单」则取「支付」作整句中心，不过模型把这条中的「账单」切成了「账／单」。

基础 → 加 Stanza 的首选都是 21/24，首屏都是 23/24；24 条逐页与展开一致，而且首屏成员、消耗字节及分区均未变化。最终候选就绪的 P95 在这轮由约 46 ms 到 152 ms（含 Core 与模型通信，不含界面）。五份权重约 419 MiB，不含 Python/PyTorch。样本小，但当前没有观察到值得用额外延迟和体积交换的排序收益；常规安装继续不加载该后端。

扩大到跨分割后，同一词库的 8 条专项中，基础 → 加 Stanza 的首选都是 7/8，首屏都是 8/8，最终候选就绪 P95 约 19 → 96 ms。24 条通用样例仍为首选 21/24、首屏 23/24，两组展开和分页一致。另用可控模型强制切换「作案现场／作案西安厂」验证：首选、拼音预览和展开快照同步，手动分隔时不切换。可控测试证明链路可用，不代表真实模型能提升排序。
