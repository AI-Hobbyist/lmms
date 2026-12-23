# Shared compute contract (ABI 1.0, B0 freeze)

`svs_compute.h` is a separate optional C ABI. Existing `svs.h` 1.0–1.3
tables and required prefixes remain unchanged. The native shared runtime implements
this contract. Callers need the deployed client library and runtime dependencies.
The default isolated mode also requires the worker executable.
A header alone is not compute support.
All strings are UTF-8, all handles are opaque 64-bit identities; zero is invalid.
Calling convention is cdecl. Consumers negotiate major/minor and table size;
unknown major, larger required table, short descriptors and unknown enum values fail.
Features describe installed capabilities, not whether a particular GPU is usable.

## Ownership and bounds

Descriptor strings and input tensors are borrowed for the synchronous call only.
The library owns result tensors, dimensions, names and execution JSON until
`release_result`. No ORT/COM/STL/Qt objects cross this boundary. Strings returned
through `char**` require `release_string`; `last_error` is thread-local and borrowed
until the next call on that thread. Destroying a parent waits for or cancels its
children; no DLL unload while any context/model/session/run/result remains alive.
`create_run` allocates a cancellable identity before synchronous `run`, enabling
another thread to call `cancel`. A run is single-use. Cancellation never falls back.

Limits: rank 8; one tensor/message/shared buffer at most 512 MiB; aggregate in-flight
buffers per worker at most 1 GiB; at most 256 tensors/message, 1 MiB JSON/control,
32 cached sessions per worker and one active Run per worker. Reject negative
dimensions, overflow, byte mismatch, nonfinite float inputs/outputs and invalid bool
values. Scalars have rank zero and one element. Match all model input names/types/
static dimensions and repeated symbolic dimensions before execution.

Model paths must be relative, resolve within the canonical explicit authorized
root, and exist; external tensor data is validated against that same root,
including symlinks/junctions. No scripts or disk-wide model discovery. Fingerprint
includes model and external data. Within a single context and device, matching
model descriptors share a session across voices. Seeds may differ only when the
ONNX graph is known to be seed independent. Random operators and opaque domains
keep separate seed identities. The first run uses the freshly seeded session.
Subsequent runs of rewritten graphs reset it even after cancellation or failure.
A shared session can still allocate temporary tensors and device workspace.

## Execution mode

The SVS settings page saves `svs.computeMode`. LMMS publishes it once at engine
startup via `SVS_COMPUTE_MODE`. Restart LMMS to apply a change. Each context
captures the mode on creation. Only `inprocess` opts in. The default is
`isolated`. The ABI, device selection, explicit CPU fallback policy and audio
cache identity are unchanged. The host continues to run synthesis on its
background threads. SDK calls remain synchronous.

In-process contexts use the same session limits, per-device serialization,
model residency and input validation as isolated workers. Tensors bypass IPC.
Aligned inputs are borrowed during the call. Results retain their own output
storage. Cancellation targets the active ORT run directly. Closing a parent
waits for the call to return. There is no process kill or hard timeout in this
mode, and a native runtime failure may crash the host. On Windows the client
loads ORT 1.23.0 and, for GPU requests, DirectML from the explicit runtime
directory, independently of DiffSinger's CPU DLL.

`memory_status` and uncached `execution_json` include `executionMode`. Windows
execution reports include the actual inference `processId`. In-process resource
samples describe the host process. The following IPC and process recovery
rules apply only to isolated mode.

## Workers and error classes

One CPU worker plus at most one selected DirectML worker per context; a changed
device retires the previous GPU worker after its requests finish. Protocol 1 uses
request ID, worker epoch, model/session/run identities and validated tensor layout.
Large data uses bounded shared buffers owned by the client until acknowledgement;
worker output ownership transfers only after a complete validated response.
Disconnect, crash or timeout invalidates all handles of that worker epoch, releases
buffers, and returns WORKER_LOST. Discard late replies. Shutdown is bounded: signal
cancel, wait at most 5 seconds, terminate owned worker if needed and reap handles.
Session initialization timeout 120 seconds; run timeout 300 seconds.

CPU worker enables only CPU EP. DML worker disables memory patterns, uses
ORT_SEQUENTIAL and serializes Run. DML device and queue share a D3D12 device. Resolve
the saved DXGI LUID on every initialization, never use a saved enumeration index.
Software adapters are excluded. Availability requires D3D12 + DML + a successful
ORT Add session/run with actual DmlExecutionProvider profile nodes. Real models
have their own compatibility checks; successful Add is not proof for every model.

BACKEND_FAILURE and WORKER_LOST permit one whole-stage retry in the independent CPU
worker when allowed. Unsupported graph, EP initialization, device removal and
device OOM must be classified from backend evidence. INVALID_ARGUMENT (tensor,
model, path or data), cancellation and generic internal errors never retry.
CPU retry failure is final. An ORT partition with CPU nodes is distinct from
whole-stage fallback. Report node providers rather than claiming all-GPU execution.

## Host policy and engine capabilities

An AI engine opts in with `compute: {"protocolVersion":1,
"runtime":"svs-compute-1","supportedBackends":["cpu","directml"],
"stageConstraints":[{"stage":"vocoder/model","effectiveBackend":"cpu",
"effectiveDevice":"cpu","reason":"force_on_cpu"}]}`.
Absent/unknown declarations receive CPU; traditional engines receive CPU and are
not invalidated by GPU policy changes. No mandatory change to the legacy plugin ABI.

Freeze `computePolicy` before cache lookup and submit:
`requestedBackend`, `requestedDevice`, `effectiveBackend`, `effectiveDevice`,
`policyRevision`, `runtimeVersion`, `stageOverrides`, `fallbackReason`.
CPU device is `cpu`; DML device is `dxgi:<HighPart hex8>:<LowPart hex8>`.
Unavailable requested devices remain persisted; effective CPU reports a reason.
Apply increments revision and cancels/invalidates participating AI clips; Cancel
changes nothing. Preview, playback preparation, export and recovery use the same
snapshot. Audio callbacks never probe or create sessions.

Result `execution_json` records actual stage routes, requested/effective device,
fallback reason, worker epoch, runtime version, timing and node-provider evidence.
Cache identity uses effective route, CPU-only overrides, runtime/model/dictionary/
algorithm versions and seed. Revision is a stale-result gate, not an audio content
hash. Display switches do not affect cache. Mid-run fallback rekeys storage using
actual route; never store fallback PCM under a DML-success key. Missing-plugin
cache recovery keeps existing compatibility rules.

DiffSinger reports `feedback.computeStages`, one entry per model stage. Stage IDs
are `duration.linguistic`, `duration`, and `<stage>/<model-role>` for pitch,
variance, acoustic and vocoder. `force_on_cpu=true` from the actual stage
configuration takes priority; an unconstrained vocoder may use DirectML.
An engine using the single-stage example can report `feedback.computeExecution`.
The host records these effective stage routes before storing PCM and updating
retained segment signatures. Diagnostic reason text and override ordering do not
change content identity; different effective stage routes do.

DiffSinger looks up tensors before opening a device session. The context caches
validated port signatures independently of the random seed. The two duration
stages use separate keys derived from the voice fingerprint, route, seed and
actual input tensors. A pitch or speaker edit changes the duration key when it
changes `ph_midi` or `spk_embed`, while identical linguistic inputs can be reused.

Tensor and PCM cache hits set `cacheHit=true` and omit provider evidence and run timing.
Actual worker runs can include
Windows working-set/peak working-set bytes and sampled DXGI local memory usage,
budget and peak observed usage. The observed GPU peak is sampled after runs, not
a continuous driver high-water measurement. A failed GPU stage is retried once on
CPU within its request; the next uncancelled request may try the selected GPU again.

## Frozen numerical acceptance (before GPU comparison)

Same notes/lyrics/tempo/curves and seed, fresh stochastic sessions for CPU and GPU.
All stages require finite values, identical shapes and frame counts. Integer/bool
outputs are exact. Duration: atol 0.05 seconds, rtol 0.02, final layout within one
model frame and no negative durations. Linguistic embeddings: atol 0.002, rtol 0.02.
Pitch: RMS <= 0.25 semitones, maximum <= 1 semitone (voiced frames). Variance:
normalized RMS <= 0.03 and maximum <= 0.15 of the declared range. Acoustic mel:
RMS <= 0.15, maximum <= 1.0 in model log-mel units. Vocoder isolated on identical
mel/F0: PCM RMS error <= 0.02, maximum <= 0.15 (float [-1,1]). Full stochastic
chain: waveform correlation >= 0.80, normalized RMS error <= 0.50 and RMS level
difference <= 3 dB, identical start time and phoneme identities; layout <= one
frame and feedback checked with corresponding stage limits. Silent regions are
excluded only from correlation, not finite/shape checks. CPU-only stages remain
CPU in both chains. Failed tolerance is failure; do not loosen after results.
Profile must contain DML nodes for at least one actual acoustic chain in B3/B4.

Dependency freeze: Microsoft.ML.OnnxRuntime.DirectML 1.23.0 native x64 and its
declared Microsoft.AI.DirectML 1.15.4 package. Extract native files only; no managed
runtime. See `src/core/svs/compute/dependencies.lock.json` for hashes. Non-Windows
builds use native CPU ORT 1.23.0; DML queries return unavailable with a reason.
ORT MIT and DirectML redistributable license/notices accompany deployment.

Sources: [official DML EP options](https://onnxruntime.ai/docs/execution-providers/DirectML-ExecutionProvider.html),
[versioned provider API](https://github.com/microsoft/onnxruntime/blob/v1.23.0/include/onnxruntime/core/providers/dml/dml_provider_factory.h).

## Native C++ consumer (B1)

Include `svs_compute.hpp` and load the deployed client library by absolute path.
The wrapper requires C++17 and the platform dynamic loader; it links neither Qt
nor ORT. Create a context with the explicit worker runtime directory, authorize a
model root plus relative ONNX path, inspect its signature, then create a session
and a single-use Run. Supply tensors matching the signature. `Result::value()`
borrows views for the Result lifetime; copy output bytes before destroying it.
All wrappers retain their parents and library, including while handles are copied.
Use a separate thread to call `Run::cancel()` while synchronous inference runs.

The Windows deployment places the client in `plugins/SVSCompute.dll` and the
worker/native dependencies in `svs/compute` relative to the executable. CPU and
DML workers are independent processes; GPU libraries are optional for CPU use.
`SVSComputeExample` demonstrates a complete minimal AI plugin consuming the ABI
without LMMS or Qt. It deliberately uses a synthetic model, not singing assets.

## Global model memory policy (B4)

The optional ABI 1.0 tail advertises `SVSC_FEATURE_MEMORY_POLICY`. Negotiate
`SVSC_API_REQUIRED_SIZE` for the original required prefix, then check the returned
size and feature bit before calling `set_memory_policy`, `begin_render`,
`end_render`, or `memory_status`. Existing mandatory-prefix consumers remain
compatible. The C++17 wrapper performs these checks automatically.

`Library::setMemoryPolicy("idle", 60)` is the default. `immediate` releases
models when the last complete render finishes; `idle` releases after the chosen
idle time (1–86400 seconds); `resident` keeps loaded models until normal cleanup
or existing cache limits require eviction. This policy is shared by all contexts
and CPU/accelerator workers in the client. CPU releases model RAM; DirectML also
releases the model's GPU session/device resources. Allocator/driver caches may
retain part of their working set; the option does not promise zero process RAM.

Hold `Library::retainModels()` or `Context::retainModels()` across the complete
multi-stage render, including segments and failure/cancellation cleanup. Nested
leases are supported. Individual session initialization and runs are protected
internally, but a whole-render lease prevents immediate or idle eviction between
stages. Destroy the lease to start the idle timer or release immediately. Release
does not invalidate session handles or owned output tensors: a later run lazily
loads the same model and route again. `Context::memoryStatus()` reports policy,
active leases, resident sessions and release errors for diagnostics.

### Project and voice GPU residency

Check the returned API size and feature bits before using the optional tail.
`SVSC_FEATURE_GPU_RELEASE` enables `release_project_gpu`. Calling
`Library::releaseProjectGpu()` schedules a GPU trim after current renders finish.
New outer voice renders wait for the trim. CPU sessions, cached PCM and the memory
policy are preserved. `memory_status` reports `gpuReleasePending` and `releaseError`.

`SVSC_FEATURE_VOICE_RESIDENCY` enables `voice_binding`, `begin_voice_render` and
`end_voice_render`. Keep a `Library::bindVoice(owner)` token for each track and
share it with pending exports. Scope `Library::retainModels(owner)` around the
render on the same thread, releasing nested leases in reverse order. Ordinary
nested leases inherit the current voice. LMMS uses a compact JSON array of the
plugin ID, voice ID and voice version as the owner. It is separate from model
identity. Once the last binding and render end, the monitor removes that owner
from DirectML models, even in resident mode. Shared models remain available.
Active session handles defer unloading until released. Untagged SDK clients
use an anonymous owner and remain subject to the global memory policy.

Destroy contexts and their child handles before unloading the engine library.
On Windows, do this from normal engine cleanup, outside `DllMain` and DLL static
destructors: the last context waits for the residency monitor to exit.

LMMS persists the three choices and custom timeout in global SVS settings.
Changing residency does not change audio/cache identity or invalidate existing
PCM. `examples/compute-consumer` uses only public SDK headers and the platform
loader, with no LMMS, Qt or ORT link dependency.
