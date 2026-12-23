# DiffSinger 显存回收与渲染提速最小优化计划书

2026-12-23 · 基线 `dev@bd8c8e678` · M1～M5 已于 2026-12-24 完成实现和定向验证。编号独立于[同进程推理计划书](InProcessComputePlan.md)。

## 目标与边界

新建工程时释放旧工程全部 SVS Compute 推理显存。切换歌手时，只回收已无人使用的旧歌手独占资源。其他歌手的任务、热会话、已生成音频和导出不受本次切换影响。通过减少会话创建和重复推理缩短等待时间。

保留默认独立进程、可选同进程和现有立即释放、空闲释放、常驻策略。新建工程和最后一个歌手引用消失时主动回收，即使设置为常驻也生效。复用现有调度器、驻留监控线程和缓存。无需新设置、工程格式或额外线程池。范围限于本地 SVS Compute 管理的资源，不涉及外部 SVC 服务及界面显存。

参考 OpenUtau 的[工程歌手集合差分](https://github.com/openutau/OpenUtau/blob/edd6c4aa43b6810228d7ef8b420c3de1c81fa0f1/OpenUtau.Core/SingerManager.cs#L118-L142)、[按歌手加载及释放模型](https://github.com/openutau/OpenUtau/blob/edd6c4aa43b6810228d7ef8b420c3de1c81fa0f1/OpenUtau.Core/DiffSinger/DiffSingerSinger.cs#L197-L312)和[分阶段复用张量](https://github.com/openutau/OpenUtau/blob/edd6c4aa43b6810228d7ef8b420c3de1c81fa0f1/OpenUtau.Core/DiffSinger/DiffSingerRenderer.cs#L464-L516)。LMMS 的多个歌手共用计算上下文，回收时还需判断共享模型归属。

## M1　新建工程全局释放旧工程显存

- 在 `src/core/Song.cpp` 区分新建空白、节点和模板工程。复用实际清空旧工程的时点，每次新建只触发一次。普通打开、快照恢复也调用 `clearProject()`，不在该函数入口无条件回收。模板校验失败且保留当前工程时不触发。
- 在 `SVSSynthesisScheduler.cpp` 隔离新旧工程任务，取消旧工程待执行及运行中的合成。通过 `SVSComputePolicy.h/.cpp`、`ComputeClient.cpp` 和 `ComputeResidency.h` 提交一次性 GPU 回收请求。旧任务退出后由后台执行，避免持有 GUI、音频或全局注册表锁等待推理或 IPC。
- 复用 `ComputeRuntime.cpp` 的 `trim()` 和 `ComputeDevice.h` 的 `releaseGpu()`。先完成旧工程回收再放行新工程 GPU 加载，避免迟到的清理误伤模板中的新任务。保留 CPU 缓存和磁盘结果，不改用户的常驻策略。

**验收**　旧工程 GPU 驻留会话归零，无旧结果回写。新模板可继续合成。驱动可能保留部分显存。

## M2　建立歌手与共享模型的归属关系

- `src/tracks/SVSTrack.cpp` 维护工程内的歌手引用，覆盖普通轨道、节点轨道、撤销重做和轨道移除。以插件 ID、声库 ID 及声库版本识别歌手。同一声库内切换 `diffsinger.speaker` 参数保留原模型。
- 从调度任务已有的 `pluginId`、`voiceId`、`voiceVersion` 传递归属。扩展现有渲染租约，在 `ComputeClient.cpp` 创建或复用会话时把归属作为独立控制字段传给运行时。嵌套租约保留外层身份。
- `ComputeRuntime.cpp` 分开记录模型所属歌手和当前使用情况。现有 `references` 只统计会话句柄。归属字段与现有模型复用键分开保存，避免同一共享声码器重复加载。PCM 和张量缓存保持原有内容身份规则。对 `sdk/svs/include/svs_compute.h` 和 `svs_compute.hpp` 仅追加必需的可选接口，按字段长度和能力位协商，保留旧 ABI 前缀。

**验收**　两轨共用 A 时，切走一轨后 A 仍驻留。A、B 共用同一模型时，运行时保留一份可共享会话及两个归属。旧客户端仍可使用原接口。

## M3　切换歌手时异步定向回收

- 在 `SVSTrack::bindVoice()` 变更前保存旧身份，绑定完成后重新核对引用。仅取消发生变化的轨道上的旧任务，沿用 `SVSClip::invalidate()`。解绑或移除最后一条引用时走同一路径。
- `ComputeResidency.h` 合并待回收请求。执行前复核最新绑定和在途渲染、冻结导出引用。若歌手重新绑定，撤销过期请求。按现有设备执行锁串行回收，等待期间不阻塞界面。
- `ComputeRuntime::control()` 增加定向释放操作，移除旧歌手归属，只卸载无其他归属且无人使用的会话。最后一个 GPU 会话退出后才释放设备。两种模式共用该逻辑。切歌手不调用全局 `cancelAll()`、全量 `trim()` 或缓存清空。

**验收**　A 切换到 C 时，A 的独占模型释放，正在使用的 B 继续出音，B 的会话未重建，共享声码器保留。冻结导出仍能完成，已取消的 A 不覆盖 C 的结果。

## M4　先查缓存，按需创建推理会话

- `plugins/SVSDiffSinger/CpuModel.cpp` 分离模型签名查询、设备选择和实际会话创建。保留构造输入所需的端口信息，按模型身份复用已验证签名。已有可用签名时，缓存命中无需提前创建 GPU 会话。
- 沿用宿主的整句、分段音频缓存。需要调用插件时，`Synthesis.cpp` 先查 `TensorCache`，阶段未命中才获取对应热会话或创建新会话。保持设备、强制 CPU、模型版本、种子和输入校验。实际回退后按有效设备重新计算写入键，命中记录不携带旧 GPU 执行证据。

**验收**　命中阶段新增 GPU 会话数和推理次数均为零。只改一个分段时，其他分段复用原音频。缓存未命中或损坏时按原策略合成。

## M5　时长预测缓存与随机模型会话优化

- 在 `SVSDiffSinger.cpp`、`Duration.cpp` 和必要的声明文件中复用现有 `TensorCache`，分别缓存 `duration.linguistic` 与 `duration`。按各自实际输入计算键，覆盖音素、语言、词长、音高、说话人嵌入等相关张量及模型、设备和种子。取消或失败时不保存未完成结果。
- `ComputeRuntime.cpp` 原先在创建会话时初始化一次，带随机节点的模型首次执行又会重建。优先复用刚创建且未运行过的会话，区分已执行、取消和失败状态。后续随机推理保留必要的种子重置，避免随机序列漂移。只对已确认不受种子影响的模型，在相同上下文、设备、模型文件及指纹下跨片段种子复用热会话。临时张量和工作区仍会占用显存。

**验收**　仅修改不影响时长输入的参数时，两级时长推理均可跳过。改变音高或说话人输入时，对应阶段正确失效。随机模型首次执行不重复建会话，固定种子结果符合[既有数值验收标准](../../sdk/svs/docs/compute.md#frozen-numerical-acceptance-before-gpu-comparison)，不同种子不误用缓存。

## 定向验证与交付

- 在 `ComputeConformance.cpp` 和 `SVSIntegrationTest.cpp` 中补最小功能用例。使用原生 Windows Qt、两个真实声库和 DirectML 设备分别验证独立进程与同进程。生命周期和压力循环记为 `SKIPPED (Prohibited by user policy)`。
- 2026-12-23 用户确认省去性能数据采集和前后对照。只验证功能、归属、缓存及种子正确性，不要求人工采集，不报告加速比例。
- 编译前检查同工程任务状态。Windows 定向编译统一使用 `buildtools/build.py --window`，遵循仓库前台日志要求。按用户指定顺序完成各阶段及定向测试，将本任务合为一个本地提交，推送并核对 `origin/dev`，再按实际变更生成生产自解压增量 EXE。用 `VerifyOnly` 校验固定目标 `D:\Program Files\LMMS`、清单和哈希，不自动安装。

## 实施与验证记录

| 阶段 | 结果 | 定向验证 |
| --- | --- | --- |
| M1 | PASS | 常驻模式下先等在途渲染结束，再释放旧工程 GPU 会话。GPU 驻留数归零，CPU 驻留数和策略保持不变。真实工程新建后旧轨道失效。 |
| M2～M3 | PASS | 两条 A 轨和一条 B 轨共用确定性模型。第一条 A 轨切换后保留共享模型及 A 的独占模型，最后一条切换后只剩共享会话，B 继续推理。已释放条目优先让出缓存位置。 |
| M4～M5 | PASS | 芙宁娜、纳西妲双声库真实合成与切换通过。修改音色参数后两级时长缓存均命中，声学阶段使用 DirectML。命中记录不含旧运行证据。固定种子可复现，不同种子随机输出分离。 |

- `PASS` 使用 `buildtools/build.py --window` 定向编译主程序、计算模块、Worker、DiffSinger 和测试目标。两种模式的计算测试均覆盖 CPU、AMD Radeon 780M 和 NVIDIA RTX 5060 Laptop。原生 Windows Qt 使用 NVIDIA DirectML，另以示例歌手验证取消、并发预算和冻结导出。
- 首次同进程联测时，两个示例用例取到了真实声库目录的首项，改用示例配置后通过。另发现回收线程持有最后一个 Worker 引用时可能在退出锁内卸载 ONNX Runtime。现由上下文保留引用直到监控线程结束，修复后的真实声库用例正常返回。未放宽断言。
- `SKIPPED` 按用户要求省略人工采集和性能对照。生命周期测试 `SKIPPED (Prohibited by user policy)`。未逐项实测模板拒绝、撤销重做及所有声库参数组合。共享仅限同一上下文、设备、模型路径及指纹。含随机算子或无法确认种子无关的模型按种子隔离。临时张量和驱动缓存仍可占用显存。
- 构建及功能日志在 `build/svs-optimization-*.log`。按指定顺序在唯一提交推送后生成 `build/packages/lmms-svs-optimization-win64.exe`。替换主程序、`plugins/SVSCompute.dll`、`svs/compute/SVSComputeWorker.exe` 和 `svs/SVSDiffSinger/SVSDiffSinger.dll`。校验记录保存在 `build/svs-optimization-package.log`。
