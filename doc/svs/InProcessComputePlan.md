# AI 声音异步同进程推理最小修改计划书

实施顺序为 M2 → M3 → M4 → M5。M1 和 M6 留待后续，不作为本轮启动或交付条件。2026-12-23 已确认默认保持独立进程，本轮仅运行定向功能测试。

## 目标与边界

让使用 SVS Compute 的合成任务在 LMMS 进程内执行 ONNX 推理，减少逐次 RPC、共享内存映射和张量复制。沿用 `SVSSynthesisScheduler` 后台线程池、插件互斥、分段缓存和结果发布。GUI 和实时音频线程均不得等待推理。

保持 `sdk/svs/docs/compute.md` 约定的 C ABI 和同步调用语义。异步边界留在现有调度器。保留独立 Worker 路径和部署能力，不新增线程池、公共 SDK、设置页面或工程格式。暂不修改 SVC、播放和编辑模块。

## 本轮实施

### M2　提取可复用的推理核心

- 在 `src/core/svs/compute/` 内从 `ComputeWorker.cpp` 提取内部 `ComputeRuntime.h/.cpp`，封装现有 ORT 环境、设备、模型会话、推理和驻留管理。核心接收张量视图与取消信号，不依赖管道、共享内存名称或进程入口。
- Worker 保留协议解析、共享内存映射、结果写回和错误映射。调整同目录 `CMakeLists.txt`，先仅由 Worker 使用核心。保留现有设备策略和依赖加载方式。
- 验收同一固定输入的 Worker 输出、形状、类型、非法输入错误和取消状态。确认现有插件仍可完成合成。

### M3　接通同进程路径

- 2026-12-23 已确认在现有 SVS 设置页增加推理模式下拉框，选项为“独立进程”（默认）和“同进程”，保存后重启生效。保持当前进程的模式不变。在 `ComputeClient.cpp` 创建上下文时固定执行路径。
- 同进程路径直接调用核心，覆盖设备探测、创建会话、执行、取消、释放和驻留查询。移除该路径对 Worker 可执行文件的运行时检查。隔离路径继续使用 `ComputeTransport.cpp`。同步更新计算契约中的部署说明。
- 在 `SVSCompute` 目标接入所需 ORT 和 DirectML 依赖，核对宿主已有 DLL 的版本和加载路径。加载失败明确报错，避免静默切换进程或设备。
- 验收同一模型、设备和输入在两条路径上的输出符合既有容差。同进程合成不启动计算 Worker，编辑期间可取消，旧结果不会覆盖新结果。进程内原生崩溃会影响 LMMS，不能沿用杀 Worker 的超时处理。

### M4　复用现有资源限制

- 沿用 `ComputeResidency.h`、`ComputeDevice.h` 和 `SVSComputePolicy.cpp` 的预算与策略，仅补齐进程内共享状态的同步。按现有设备和模型身份复用会话，保持原有串行约束，避免持有全局注册表锁执行推理。
- 验收不同轨道提交任务时预算生效，取消单个请求不影响其他任务，使用中的会话不会被回收。暂不引入跨业务调度器。

### M5　消除同进程路径的多余复制

- 保留张量类型、维度、字节上限和数值校验。同步调用期间只借用输入，结果句柄持有输出及元数据直至 `release_result`。避免经共享内存和 JSON 中转张量，保留 ABI 要求的执行信息。
- 验收输入借用范围、输出有效期、错误返回及实际 SVS 分段合成和播放。检查本地执行分支无逐次 Worker RPC 和共享内存复制。暂不做 GPU I/O Binding 或跨模型显存传递。

## 编译、验证与增量替换包

每阶段记录定向检查结果。每次编译前检查 Codex 同工程任务状态。有其他任务运行时记录 `PENDING（同工程其他任务运行中）`，重新检查后再编译。所有 Windows 编译，包括单目标和最终增量编译，必须在仓库根目录使用 `build.py --window`。脚本内部已通过 PowerShell 将完整构建输出写入 `build.log`。外层再次打开同一文件会发生写入冲突，因此另存控制台输出。

```powershell
. ./buildtools/Enter-LmmsEnvironment.ps1
& python ./buildtools/build.py --window --target SVSCompute SVSComputeWorker SVSComputeConformance lmms SVSIntegrationTest en.qm zh_CN.qm ja.qm ko.qm 2>&1 |
    Tee-Object -FilePath "build/compute-mode-build-console.log" -Encoding utf8
$buildExitCode = $LASTEXITCODE
if ($buildExitCode -ne 0) {
    Get-Content -LiteralPath "build.log" -Tail 40
    exit $buildExitCode
}
```

- 编译、测试和打包均使用会话内前台 PowerShell PTY，加载上述环境，完整输出到终端与 `build.log`，立即检查退出码，失败读取日志。每次编译成功后按仓库规则检查额度并完成对应增量包校验。
- 使用现有 `build/Release/lmms.exe` 和 `build/Release/plugins`，核对实际加载的 DLL、依赖及禁用插件残留。使用真实 Windows Qt 窗口和目标推理设备验证。生命周期测试记为 `SKIPPED (Prohibited by user policy)`。未执行的人工验收记为 `MANUAL/PENDING`。
- M5 完成后用上述入口编译最终产物。按本轮全部变更收集替换文件和必要依赖，生成相对安装目录的清单与哈希。使用 `buildtools/New-LmmsReplacementExe.ps1 -ArchivePath <ZIP> -Production` 封装单文件自解压 EXE。ZIP 仅作中间文件。
- 确认启动器固定安装到 `D:\Program Files\LMMS`，无需选目录。用 `VerifyOnly` 校验包内清单和逐文件哈希，不执行安装。分别记录编译、封装和校验结果，最终提供开发主程序及自解压 EXE 的绝对路径。

## 2026-12-23 实施与定向验收

| 阶段 | 状态 | 已验证内容 |
| --- | --- | --- |
| M2 | PASS | 两种模式共用 `ComputeRuntime`。独立 Worker 继续负责管道和共享内存。固定 ONNX 输入的结果、类型、形状、越界拒绝和取消符合预期。 |
| M3 | PASS | 原生 Windows Qt 设置页显示下拉框。无配置时为独立进程，保存后当前模式不变。两种配置下均核对了真实推理 PID。同进程时宿主加载 DiffSinger 与计算目录各自的 ORT，计算 Worker 数量为 0。 |
| M4 | PASS | 调度器并发预算、队列取消、丢弃过期结果、会话复用及渲染期间的模型保留检查通过。沿用既有按设备串行执行与显式回退策略。 |
| M5 | PASS | 同进程直接借用对齐输入，未对齐输入与别名输出按需复制。两种模式的 CPU、AMD Radeon 780M 和 NVIDIA GeForce RTX 5060 Laptop GPU 的数值、设备路由、输出所有权及运行中取消检查通过。 |

- **真实合成**。在 NVIDIA DirectML 上用同一 DiffSinger 声库验证两种模式。声学阶段均报告 4,132 个 DirectML 节点。播放数据、WAV 导出、分段保留、缓存复用、取消、错误恢复和冻结导出的断言通过。首次分段检查暴露了预览标记读取会往 JSON 插入空值，导致编辑后未更改的分段签名失配。改用只读访问后两条路径均通过这些断言。
- **FAIL 1 项**。`diffSingerSegmentedRendering` 在上述音频检查之后检查曲线颜色唯一性。声库同时启用 `diffsinger.tone_shift` 和 `diffsinger.expr`，基线 `plugins/SVSDiffSinger/Synthesis.cpp` 对两者都返回 `#E5DD73`。两种模式均复现，保留原断言及配色。原生组合用例同进程 6 通过、1 失败，独立进程对照 4 通过、1 失败，均含初始化和收尾。
- **PASS 编译及交付**。通过 `build.py --window` 定向编译 Windows Release 主程序、计算库、Worker、计算一致性测试、SVS 集成测试和四份语言资源。已确认 `build/Release/plugins/SVSCompute.dll` 和清单中 52 个插件 DLL 就位，未发现禁用的 SID、GIG 活动 DLL。保留已安装主程序的 3,286 个导出，三项计算依赖与安装目录哈希一致。
- **PASS 增量包**。开发程序为 `D:\UserData\Desktop\Project\lmms\build\Release\lmms.exe`。生产自解压包为 `D:\UserData\Desktop\Project\lmms\build\packages\lmms-svs-compute-mode-win64.exe`，SHA256 为 `9912046F6B602A396C97039A223777CDCD5CD80AD0F6F049F8867331E0A1307A`。已用 `-Production` 固定目标 `D:\Program Files\LMMS`。`VerifyOnly` 和独立解包比对均通过，共 7 项，含主程序、计算 DLL、Worker 和英、简中、日、韩语言文件。无删除项，未安装。
- **验证记录**。日志位于 `build/compute-mode-{build,final-build,isolated,inprocess,native-final,isolated-native,modules,package,payload-check}.log`。原生窗口截图位于 `build/ui-baseline/svs-compute-mode.png` 和 `build/ui-baseline/svs-compute-mode-isolated.png`。生命周期用例为 `SKIPPED (Prohibited by user policy)`。人工听感为 `MANUAL/PENDING`。同进程失去原生崩溃隔离，切回独立进程并重启可恢复隔离。

## 统一提交与推送

本轮按用户指定方式交付。M2～M5 期间不分阶段推送。完成后更新计划和交接记录，检查格式、`git status`、差异及 `git diff --check`。仅将本任务计划、实现、测试和记录合为一个提交。若已有多个本任务本地提交，先合并为一个，保留无关改动和其他人的提交。向 `origin/dev` 普通推送一次并核对远端提交号，不改写已推送历史。

## 后续

- **M1 性能基准**。保留 Worker 对照路径，分别测量冷启动、热会话、短句编辑和长句合成的耗时，区分传输、排队与模型计算。实测前不承诺加速比例。
- **M6 原生 SVC**。待模型与接口明确后，从 `SVCConversion.cpp` 接入内存 PCM，复用推理核心和设备预算，保留现有网络引擎与缓存语义。
