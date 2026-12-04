# 内置 Agent 聊天框交付说明（M5）

更新：2026-11-17。计划书：`内置Agent聊天框实施计划书.md`；逐步实施记录：`doc/agent/chat-implementation-progress.md`。

## 增量包

### 工具名称更新（2026-12-05）

内置 Chat 和 MCP 共用 `lmms_` 开头的小写下划线工具名，最长 64 个字符。例如，轨道改名使用 `lmms_track_set_name`，工程摘要使用 `lmms_query_song_summary`，Chat 网页搜索使用 `lmms_chat_web_search`。命名由注册的内部命令 ID 生成，目录加载时检查无效名称和重名。

升级后，MCP 客户端应重新调用 `tools/list` 获取工具名，并更新写死的 `tools/call.params.name`。实时调用只接受新名称。历史 Chat 记录仍会保留原名称，继续使用工具时可开启新会话。脚本内的命令 ID 仍使用 `track.setName` 等原格式。

Windows x64 自解压增量包位于 `build/packages/lmms-agent-tool-names-win64.exe`，目标目录为 `D:\Program Files\LMMS`，替换清单只有 `lmms.exe`。已用 `VerifyOnly` 核验包内文件和安装基线。

| 项目 | 值 |
| --- | --- |
| 路径 | `D:\UserData\Desktop\Project\lmms\build\packages\lmms-agent-chat-20261117-213718-win64.zip` |
| 大小 | 6,733,415 字节 |
| ZIP SHA256 | `C62B896C4DA10E72E236B8F912D976C0472B4F40BA232D1938F8333C9F7E7A33` |
| 生成脚本 | `buildtools/New-AgentChatPackage.ps1`（日志 `build/agent-chat-m5-package.log`） |
| 基线 | 实际安装 `D:\Program Files\LMMS` 的 367 个二进制 SHA256 |

包内文件按安装目录相对路径存放，共 41 个：`lmms.exe`（替换）、`data/locale/zh_CN.qm`（替换）、`data/themes/default/style.css`（替换，仅在末尾新增聊天样式段）、31 个 `data/themes/default/agent_chat_*.svg`（新增）、`data/system_prompt.txt`（新增，保留用户文件）、`tools/` 下 aria2 与 7-Zip 共 6 个文件（新增）。不删除任何文件；与本功能无关的主题差异（`ui-*.svg`）不打包。

## 安装（手动替换，会话未写入生产目录）

1. 关闭 LMMS，备份安装目录中的 `lmms.exe`、`data\locale\zh_CN.qm`、`data\themes\default\style.css`。
2. 把包内 `lmms.exe`、`data`、`tools` 按相同相对路径复制到安装目录。
3. `data\system_prompt.txt` 若已存在且改过，保留你的文件；包内为新默认内容，可另存为 `.default` 后比对选用。
4. 可选：管理员运行包内 `Install-Replace.ps1 -TargetDirectory <安装目录>`，先核对 SHA256 再复制；已有 `system_prompt.txt` 不覆盖（新默认写为 `.default`）；加 `-VerifyOnly` 只核验。
5. 回滚：恢复第 1 步备份；新增的 `tools`、`agent_chat_*.svg`、`system_prompt.txt` 可删除或保留。

## 配置要点

- 设置 → API 与模型：选择预设并填写 Key（存于 Windows 凭据管理器）。
- 批准模式默认“请求批准”。
- 全局设置：联网搜索默认关闭；来源默认 SearXNG（填写自部署实例 URL，可为局域网；实例需在 `settings.yml` 的 `search.formats` 启用 `json`），可选 Brave（API Key）或模型自带搜索（需在连接高级设置 `capabilities` 中声明 `"hostedWebSearch": true`，仅 OpenAI Responses / Anthropic Messages / Gemini）。
- 素材下载：工具默认 `tools/aria2/aria2c.exe`、`tools/7zip/7z.exe`（相对 lmms.exe），“检查工具”按 `tools/manifest.json` 复核 SHA256。

## 工具来源与许可

| 工具 | 版本 | 来源 | SHA256 | 许可 |
| --- | --- | --- | --- | --- |
| aria2 | 1.37.0 | github.com/aria2/aria2 release `aria2-1.37.0-win-64bit-build1.zip` | 归档 `67d01530…b288`，aria2c.exe `be2099c2…70c2` | GPL-2.0-or-later（COPYING） |
| 7-Zip | 26.06 | github.com/ip7z/7zip `7z2606-x64.exe`（由官方 7zr.exe 解包，未运行安装程序） | 安装包 `9b697f65…42ec`，7z.exe `dc049342…ef76`，7z.dll `500db9eb…364e` | LGPL-2.1-or-later + unRAR 限制（License.txt） |

完整值见包内及 `build/Release/tools/manifest.json`；获取脚本 `buildtools/Get-AgentChatTools.ps1`。

## ABI 与依赖

- `lmms.exe` 导出：基线 3120，新 3138，删除 0（插件按名称导入，均仍满足）。
- 新 `lmms.exe` 与包内工具的全部依赖在包内、安装目录或 Windows 系统目录中可解析（Qt6Network 等已在安装目录）。
- 未改变插件 ABI，不替换或重建插件 DLL。

## 验收矩阵

| 范围 | 自动验证 | 真实环境 | 人工 |
| --- | --- | --- | --- |
| M1 界面与本地数据 | PASS（ChatDockTest 等，真实窗口） | — | MANUAL/PENDING |
| M2 协议与附件 | PASS（8 协议夹具、本机 HTTP） | 逐厂商实测 MANUAL/PENDING | — |
| M3 内部工具与批准 | PASS（CTest 19/19，含 MCP 回归） | 真实厂商工具调用 MANUAL/PENDING | MANUAL/PENDING |
| M4 搜索/读取/托管搜索 | PASS（本机 HTTP 夹具） | 真实 SearXNG/Brave/厂商托管搜索 MANUAL/PENDING | — |
| M4 下载/解压/工具清单 | PASS（真实 aria2c 1.37.0、7-Zip 26.06，本机 HTTP） | 公网素材下载 MANUAL/PENDING | — |
| M5 包与安装 | PASS（导出/依赖核验、安装器 VerifyOnly 41 文件） | 生产替换由用户手动执行 | 替换后整机 GUI 验收 MANUAL/PENDING |

最终回归：CTest 19/19（11 Chat、5 MCP、CommandBus/CoreCommands/SvsCommands），日志 `build/agent-chat-m4-regression-{build,tests}.log`；VerifyOnly 日志 `build/agent-chat-m5-verifyonly.log`。按用户要求，本阶段未启动应用做整机 GUI 测试。

## 更新：侧栏默认收起（2026-11-17，提交 5fa76001a）

首次启动时 Agent 侧栏默认收起为 48 px 标签，用户展开或收起后按保存的状态恢复。此时生产目录已由用户手动替换为上一版包（`lmms-agent-chat-20261117-212914-win64.zip`），因此新包按实际安装比对后只含 `lmms.exe` 1 个文件：`build/packages/lmms-agent-chat-20261117-213718-win64.zip`，SHA256 `C62B896C4DA10E72E236B8F912D976C0472B4F40BA232D1938F8333C9F7E7A33`；导出 3138→3138 删除 0，依赖可解析，VerifyOnly 通过且无写入。替换方法：关闭 LMMS，备份并覆盖安装目录中的 `lmms.exe`。

## 更新：失败调用不再取消整轮、Agent 回复 Markdown 排版（2026-11-17）

- 修复（f5528ac94）：命令失败时 CommandBus 用快照回滚工程并发出 projectAboutToReset，调度器曾因此判定“工程已变化”并取消同轮其余调用（实际出现在引用缺失采样 samples/empty.wav 的出厂预设上）。现在执行期间的重置在命令返回后判断：失败回滚不使回合失效；命令本身成功替换工程仍保留结果并取消其余调用。
- 新功能（82809e865）：Agent 回复按 GitHub 方言 Markdown 渲染，禁用内嵌 HTML（原样显示），代码块外单换行保留，链接仅点击打开；用户消息保持纯文本，复制/导出为原文。
- 替换包：build/packages/lmms-agent-chat-20261117-220216-win64.zip（仅 lmms.exe），SHA256 A24B9A9D3FD0C13D9F3EA7E4EE932726F34934D5729886A9718ACF4FE701AC93；导出 3138→3138 删除 0，VerifyOnly 通过且无写入。CTest 18/18。出厂预设所缺 samples/empty.wav 属于既有数据问题，未在本次处理。

## 更新：Agent 操作后新建工程闪退修复（2026-11-17）

- 源码提交 `165be940b` 已推送 master。修复 Pattern 视图延迟删除重新插入失效登记项，以及排队视图创建晚于清理/模型删除的问题；Pattern 下拉框增加空值保护。未修改事务回滚、撤销语义或插件 ABI。完整分析见 `analysis-project-reload-and-new-project-crash.md` 第 6～7 节。
- Release 构建通过；真实 Windows MainWindow 生命周期测试连续三轮各 12 项通过，覆盖成功、dryRun、undo、redo、失败批次后模板新建与直接新建。Chat 11 + MCP 5 + 命令 3，CTest 19/19 通过（45.05 秒）。日志 `build/agent-new-project-final-{build,lifetime-tests,regression-tests}.log`。
- 新包：`D:\UserData\Desktop\Project\lmms\build\packages\lmms-agent-chat-20261117-224748-win64.zip`，3,092,041 字节；SHA256 `03B561E87FF601B169C06241F5D54B74C9A6870842DAEE56042D656AD5E6375F`。按当前生产目录比对，仅替换 `lmms.exe`。备份原文件，关闭 LMMS 后覆盖即可。
- 打包核验：基线 367 个二进制，导出 3138→3138、删除 0，依赖全部可解析；安装器 VerifyOnly 通过 1 个文件，无写入生产目录。日志 `build/agent-new-project-package.log`、`build/agent-new-project-verifyonly.log`。插件未重建/迁移；开发可执行文件为 `build/Release/lmms.exe`。
- 替换后的整机操作验收 MANUAL/PENDING；不阻塞本次交付。失败回滚仍按现有实现恢复快照，并非已实现“全部工具永不重载”。
