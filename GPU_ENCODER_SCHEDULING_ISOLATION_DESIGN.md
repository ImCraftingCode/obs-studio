# GPU Encoder Scheduling and Isolation Design

## Status

The per-encoder lane architecture is implemented in source on `work/nvenc-iterative-encoding`. Windows D3D11/NVENC uses a mix-owned preallocated lane pool and a separate D3D11 fan-out device/context. The non-Windows implementation retains the backend's shared OBS graphics context for its fan-out copies. This document records the implemented design and its outstanding verification requirements; it does not claim a successful build or hardware validation.

## Original problem

Before this change, `obs_core_video_mix` had one GPU encode worker. For each retained frame, that worker invoked every registered GPU texture encoder in sequence. All encoders received the same shared texture and advanced one keyed-mutex ownership key from one encoder to the next.

That design preserved resource ownership, but coupled encoder progress:

- A slow or blocked texture callback prevents every later encoder from receiving that frame.
- A callback waiting for a resource in one encoder can hold up otherwise-ready encoders.
- Adding more workers around the existing callback does not remove the dependency. Every callback still needs the same texture ownership key in order.
- Stopping one encoder currently waits on the shared dispatch sequence. The worker remains a shared scheduling and lifecycle dependency.

The correction must remove the shared-texture ownership chain between encoders. It must not merely add threads around the existing callback loop.

## Target architecture

Use a two-stage GPU pipeline with independent per-encoder lanes.

```text
OBS composition / render thread
       |
       | one bounded source-frame publication
       v
Shared source-texture pool and queue
       |
       v
GPU fan-out dispatcher
       |
       +---- GPU copy ---> Encoder lane A texture pool ---> Lane A worker
       |
       +---- GPU copy ---> Encoder lane B texture pool ---> Lane B worker
       |
       +---- GPU copy ---> Encoder lane C texture pool ---> Lane C worker
```

### 1. Composition producer

The render path continues to compose the frame once. It reserves a source texture from the shared source pool, copies the composed output into it, assigns a monotonically increasing source sequence, and publishes it to the dispatcher.

The producer must not:
- invoke encoder callbacks;
- wait for a lane worker or lane queue;
- block waiting for a texture to become available;
- perform the per-encoder fan-out copies;
- join or sleep on a worker.

Queue and pool bookkeeping use short mutex sections. Publishing a source frame can require a copy from the current conversion target into a retained source surface on the render path. On Windows this copy is deliberately retained instead of swapping GS texture pointers: the source GS wrapper, shared handle, and dispatcher-opened D3D11 resource must remain the same underlying texture. Source-surface acquisition is non-blocking; if no source surface is immediately available, the mix reports bounded retention exhaustion. The additional per-encoder copies run on the dispatcher.

The source pool remains bounded. If the dispatcher cannot retain a newly composed source frame, the system cannot preserve that frame for any lane. That is a mix-wide retention failure: drain all already accepted source frames, report the failure, and stop the affected GPU recordings explicitly. Do not silently overwrite or skip an accepted source frame.

### 2. GPU fan-out dispatcher

Keep one dispatcher per video mix. Its only responsibilities are:

1. Dequeue source frames in source-sequence order.
2. Snapshot eligible encoder lanes without holding the scheduler mutex across GPU work.
3. For each eligible lane, reserve one of that lane's independent surfaces.
4. Copy the source frame into the lane's surface.
5. publish the copied frame and its source sequence to that lane's bounded queue.
6. Return the source surface after all copies for that source frame have been submitted.

The dispatcher must never invoke a plugin encoder callback and must never wait for a lane worker.

Each lane has its own texture resources and keyed-mutex key sequence. The source texture is no longer passed from encoder A to encoder B. Each encoder owns only its lane's surface and cannot hold another encoder's surface hostage.

A lane that cannot reserve a surface is marked locally saturated. The dispatcher continues to the remaining lanes. It does not wait for the saturated lane and does not fail unrelated lanes. A dispatcher-owned surface remains counted as leased until the copy is published, returned, or retired; a lane may shrink its burst allocation only when its queue is empty and no dispatcher copy owns a lane surface.

On Windows D3D11, the dispatcher opens the retained shared source and lane resources on a separate D3D11 device created on the OBS adapter. Fan-out uses that device's immediate context and does not enter OBS's global graphics context. On non-Windows, the dispatcher currently uses the supported OBS graphics-context entry/leave path for the copy. That is worker-thread graphics work, not render/UI-thread work; the non-Windows backend still has shared-context serialization and is not equivalent to the Windows D3D11 isolation path.

### 3. Per-encoder lane

Each active GPU texture encoder receives a lane with:

- a strong reference to its encoder for the lane lifetime;
- an independent bounded texture pool;
- an ordered frame queue;
- one serial worker thread;
- independent source-sequence, dispatch, completion, and stop boundaries;
- independent overflow/failure state;
- independent queue and service-time telemetry.

One worker per encoder is intentional. A shared worker pool would only provide partial isolation: enough blocked callbacks could occupy every worker and starve unrelated lanes. A dedicated lane means a callback can block only its own encoder. The number of lanes is naturally limited by the active GPU encoder count and the aggregate resource budget.

The worker is the sole owner of that encoder's GPU texture callback sequence and mutable per-frame encoder state, including:
- `cur_pts` and frame-rate divisor progression;
- `start_ts` and pause decisions;
- encoder-group readiness/reconfiguration handling;
- packet timing records;
- the lane's keyed-mutex key progression.

Frames within one lane remain strictly ordered. Parallelism is between independent encoders, not between frames of one encoder.

The worker returns a lane surface to the available pool only after the callback explicitly returns texture ownership. A surface whose ownership cannot be recovered is retired and never reused. Frames still queued but not yet handed to the callback have a known ownership boundary and can be returned to the available pool during failure cleanup. A failure in one lane must not interrupt the dispatch or processing of another lane.

### 4. Backend thread and graphics-context contract

The dispatcher performs graphics copies. Lane workers invoke encoder callbacks.

The callback contract must state that a GPU texture encoder callback is invoked on a dedicated, stable worker thread for that encoder, not on a shared thread used by other encoders.

Backend-specific constraints still apply:

- D3D11 NVENC callbacks use their encoder-owned D3D11 device/context. Immediate-context multithread protection remains enabled because NVENC's internal submit/completion workers can enter that context. The NVENC callback consumes the shared handle; its plugin descriptor explicitly declares that it does not need GS texture wrappers.
- OpenGL/CUDA callbacks must run with the correct shared graphics context current. The implementation must use the supported context-enter/leave path and verify resource visibility before enabling lane execution for that backend.
- A backend that cannot safely execute its callback on an encoder-owned worker must remain on an explicitly serialized backend path until it has a valid worker-context implementation. It must not be silently moved to an unsafe thread.

The keyed-mutex handoff is local to one lane. The dispatcher releases the lane surface to that lane's worker; the worker returns ownership to that lane's next key. There is no cross-lane key dependency.

### 5. Bounded memory and queue policy

The 256 MiB GPU texture budget is mix-wide and covers the source pool plus all lane surfaces. It is never multiplied by encoder count.

On Windows the mix uses the full bounded surface budget during video-mix initialization: it reserves up to sixteen surfaces for encoder lanes and assigns the remaining capacity to the shared source pool, while preserving a minimum of two source surfaces and two lane surfaces. With the current 64-surface cap, 1920x1200 NV12 reserves 48 source surfaces plus 16 lane surfaces; 4K NV12 reserves five source surfaces plus 16 lane surfaces. Each active encoder initially leases up to four independent lane surfaces. When that lane has no available surface, the dispatcher may non-blockingly lease another already-created surface from the shared lane reserve, up to sixteen surfaces for one lane. This lets an otherwise idle reserve absorb a transient backlog without creating D3D11 resources, growing queues, waiting for the worker, or entering OBS's graphics context. When a lane's accepted queue drains, the worker returns any available burst-only surfaces beyond its initial allotment to the shared reserve. Thus a short burst does not permanently monopolize the mix-wide reserve. If simultaneous lanes consume the entire reserve with accepted/in-flight frames, a later lane can only be admitted when its minimum capacity is available; surfaces are never taken away from work already accepted by another lane. A lane is saturated only when it has no available surface, has reached its sixteen-surface lease limit or the shared lane reserve is empty, and there is no already-returning surface available. This moves driver texture allocation out of the synchronous recording-start path. The reserve is capped by frame dimensions, format, `MAX_ENCODE_TEXTURES`, and the aggregate 256 MiB budget; if fewer than two surfaces can be prepared for either pool, the texture-encoder path is unavailable for that mix. A new lane is not admitted unless its minimum capacity can be leased.

On non-Windows the current implementation reserves the lane's share from the aggregate budget and allocates that lane's surfaces during lane startup under the backend graphics context. This path is not equivalent to Windows' preallocated start path and still needs platform-specific performance validation.

Queues are reserved to their bounded lane/source capacities before frame submission. The render-thread publication path does not grow queues or allocate heap memory. Lane reservations are returned only after the worker has exited and the backend has released its references to every leased surface. On Windows, safe preallocated surfaces return to the shared reserve at output stop. Surfaces with uncertain keyed-mutex ownership are retained in a separate mix-level retired queue and destroyed only during video-mix teardown, after rendering has stopped. This keeps D3D11 output stop and failed-lane cleanup out of the OBS graphics lock, but retired surfaces reduce the reserve until the mix is recreated.

The exact source-pool count, minimum lane depth, maximum lane depth, and aggregate cap must be derived from frame dimensions and format using overflow-checked arithmetic. The defaults should provide useful burst tolerance at the intended 4K60 workload without unbounded GPU-memory growth.

### 6. Backpressure and failure semantics

There are three distinct cases.

**Source-pool admission pressure**

When no source surface is available, the producer rejects the new interval before it enters the shared queue. It increments the shared-source admission-drop counter and normal skipped-frame accounting, with periodic diagnostics. The dispatcher and existing accepted source descriptors continue running. This is an explicit loss of an unaccepted interval, not silent loss of an accepted frame and not, by itself, a terminal mix failure.

**Lane-pool admission pressure**

When a lane has no available surface credit, the dispatcher rejects that frame for that lane before publishing it to the lane queue. It increments that lane's backpressure-drop counter and records the source sequence. Other lanes continue, and the lane resumes as soon as a completion returns a surface. No accepted lane descriptor is evicted.

**Terminal resource or backend failure**

A non-timeout keyed-mutex failure, abandoned mutex, device removal/reset/hang, failed dispatcher copy, or failed encoder callback is a terminal ownership/backend failure. The affected lane (or the shared scheduler, if the source resource itself is damaged) closes to new input, drains accepted work it can still process, retires resources whose ownership cannot be proven, and reports a precise failure. Unrelated lanes remain active unless the shared source/device path itself is no longer usable.

The general invariant is: admission pressure may reject new work, but accepted work is not silently discarded. Any accepted frame that cannot be encoded is accounted as a terminal failure, and its resource is retired rather than reused speculatively.

### 7. Start, stop, and teardown

Lane lifecycle is independent of dispatcher lifecycle.

Suggested lane states:

`STARTING -> ACTIVE -> DRAINING -> STOPPED`

or

`ACTIVE -> DRAINING_FAILED -> FAILED`

Startup is transactional:
- reserve its share of the aggregate memory budget;
- create the lane texture pool;
- initialize its queue and synchronization primitives;
- register the encoder reference;
- start its worker;
- only then activate the lane for frame dispatch.

If any step fails, roll back only resources that were successfully initialized and leave existing lanes running.

Stopping one encoder:
1. Disable new input for that encoder.
2. Wait for producer reservations already in progress to publish or fail.
3. Capture the source-sequence stop boundary.
4. Let the dispatcher finish fan-out through that boundary.
5. Close the lane queue to new frames and drain its accepted queue.
6. Join only that lane's worker and run that encoder's texture-registration cleanup.
7. Release its lane resources and memory reservation.

Stopping one lane must not wait for unrelated lane workers. The shared dispatcher is stopped only when the final lane is removed, after the shared source queue and all producer reservations have drained.

Do not hold the global lifecycle mutex while waiting for a lane worker, the dispatcher, a graphics operation, a plugin callback, or a thread join. Use explicit lane state and references to keep objects alive while waits occur. Lock ordering must be documented and consistent.

The existing `stop_gpu_encode` drain remains synchronous, but the ordinary output shutdown route runs it on OBS's detached end-of-data-capture worker. Stop requests made from any GPU lane worker are deferred through OBS's destroy-task queue so a callback from lane A cannot synchronously join or wait for lane B. Direct API callers outside the ordinary output path still require thread-affinity verification; the API itself does not currently make every arbitrary caller asynchronous.

### 8. Telemetry

Keep shared-source telemetry separate from per-lane telemetry.

Shared dispatcher:
- source queue depth and peak;
- source pool capacity, available, in-use, and retired counts;
- source sequence accepted/dispatched/completed;
- fan-out copy duration and failures.

Per encoder:
- lane queue depth and peak;
- lane pool capacity, available, dispatcher-owned, worker-queued/in-use, and retired counts;
- last source sequence dispatched and completed;
- encoder callback duration average/max;
- full lane-worker service duration average/max, including packet delivery;
- worker active/blocked state;
- lane-local saturation, overflow, and terminal failure state.

The Stats dock should identify the actual bottleneck: shared source retention, dispatcher copy work, or a specific encoder lane. A saturated lane must not be reported as shared GPU pool exhaustion.

All stats reads from UI code must remain non-blocking snapshots.

## Implementation order

1. Add the lane model and its lifecycle state to the internal video-mix structures.
2. Keep the existing shared source pool and dispatcher, but change the dispatcher from sequential encoder-callback invocation to per-lane fan-out publication.
3. Add one worker and bounded independent texture pool per encoder lane; move the existing callback, PTS, pause, group, and packet-timing logic into that worker.
4. Refactor start/stop and failure handling around lane-local sequence barriers. Keep waits outside global lifecycle and scheduler mutexes.
5. Add per-lane telemetry and update the Stats dock.
6. Audit OpenGL/CUDA and any non-NVENC GPU texture encoders for callback thread/context compatibility. Do not enable a backend until its context contract is satisfied.
7. Add deterministic tests with a deliberately stalled encoder lane, a healthy second lane, queue saturation, failed texture ownership return, and start/stop during in-flight dispatch.
8. Build on Windows and run multi-encoder GPU tests before treating the implementation as complete.

## Required acceptance criteria

- A deliberately slow encoder does not increase the callback latency or queue delay of a healthy encoder beyond shared GPU fan-out cost.
- The render and UI threads never wait for lane availability, lane completion, or lane worker joins.
- Each lane preserves frame order and never reuses a surface before ownership is returned.
- A lane-local overflow stops only that lane after draining its accepted frames.
- A frame rejected before a source/lane credit is reserved is counted as an admission drop; an accepted frame is never silently discarded.
- A terminal shared-resource/device failure is reported as mix-wide; a lane-local backend failure is isolated to that lane.
- Stopping one encoder does not wait for another encoder's callback or worker.
- Total GPU retention stays within the documented per-mix budget.
- No backend is moved to a worker context that it cannot safely use.
- Telemetry distinguishes shared dispatcher pressure from per-encoder lane pressure.


## Implemented PR3 details

The current source tree implements the design as follows:

- `gpu_encode_thread` is the mix-wide fan-out dispatcher. It does not call encoder plugin callbacks.
- Each `obs_gpu_encoder_lane` owns an ordered frame queue, a leased set of independent surfaces, a worker thread, a stop boundary, and lane-local failure/retention state.
- Lane snapshots carry explicit dispatch references. A lane cannot be destroyed while the dispatcher has a reference to it.
- Encoder callback state such as PTS progression, frame-rate divisor, pause handling, encoder-group reconfiguration, and packet timing remains serial within each lane.
- Windows D3D11 fan-out copies use a second device/context on the OBS adapter and keyed-mutex ownership local to each lane. The composition producer retains a stable source texture identity and performs a bounded source-pool copy; it never performs the lane fan-out copies.
- The Windows source and lane pools are prepared with the video mix. A lane initially leases up to four surfaces and can grow non-blockingly from the shared preallocated reserve up to sixteen; all lane deques are pre-reserved to that maximum. NVENC's D3D11 encoder descriptors declare `texture_handle_only`, so output start only leases existing lane surfaces and starts a worker; it does not allocate a new D3D11 texture pool. Safe lane surfaces return to the shared reserve at output stop. Surfaces with uncertain ownership are retained for destruction at mix teardown, keeping output stop out of the OBS graphics lock.
- All built-in Windows D3D11 texture encoders (NVENC, AMF, and QSV) declare that they consume the shared handle and do not require GS texture wrappers. This keeps output start/stop away from the OBS graphics mutex for those backends.
- The NVENC lane stop hook releases cached shared-handle COM references before returning the lane's surfaces to the mix-wide pool. Internal NVENC input/bitstream resources are flushed and destroyed later through the encoder's normal teardown sequence.
- QSV has a per-instance encode mutex. Its update callback only publishes the latest bitrate snapshot under a separate short mutex; the lane worker applies it after the current frame's packet extraction using that session's `MFXVideoENCODE::Reset`. The process-wide lock is limited to oneVPL session open/close and shared allocator reference accounting. The common D3D11 context enables multithread protection, and the keyed-mutex copy handoff returns texture ownership before oneVPL submission.
- AMF update callbacks only publish the latest pending bitrate/quality snapshot under a short mutex. The encoder's own lane worker applies AMF component property changes and any required Flush/ReInit after the current input has been submitted and the current packet extracted. A settings update therefore does not wait behind AMF's bounded SubmitInput retry loop on the control/UI thread; a failed deferred update signals lane failure without suppressing the already-produced packet.
- Source and lane credit exhaustion are non-terminal admission-pressure events: the unaccepted interval is counted, and existing accepted work continues. A Windows lane-dispatcher `WAIT_TIMEOUT` is also treated as a transient poll miss: the exact surface descriptor and key are rotated to the back of that lane's available queue, the current interval is counted as unaccepted backpressure, and later source frames retry it without blocking other lanes. A surface that remains unavailable for five seconds is retired and fails only its lane. Abandoned mutex, device removal/reset/hang, invalid ownership state, and other non-timeout keyed-mutex failures remain terminal. Shared source-resource failure is mix-wide; lane-local encoder failure remains isolated.
- The Windows scheduler samples the OBS adapter's DXGI local-memory budget at mix initialization, subtracts current process usage and a 64 MiB reserve, and applies the result to the existing 256 MiB/64-surface hard cap. If DXGI budget querying is unavailable, it logs the fallback and retains the configured cap. The budget is sampled at initialization; it is not yet monitored continuously for mid-session budget changes.
- NVENC's compatible NV12/P010 lane surfaces are registered once as external D3D11 inputs. The lane texture lease remains held across NVENC mapping/submission and is returned only after the completion worker unlocks the output bitstream and successfully unmaps the input. Iterative encoding keeps the private retained-input path because one source frame can be evaluated across multiple candidates.
- The normal output shutdown route drains on OBS's detached end-of-data-capture worker. The lane worker never joins itself. A stop requested from any GPU lane packet callback is deferred through OBS's task queue, including a request to stop a different encoder's lane. A new callback can reattach to a still-active lane while that deferred stop is pending; it cannot create a second lane for the same active encoder. UI/render-thread stop affinity still requires verification for non-standard direct API callers.

## Verification status and remaining work

The architecture and lifecycle changes are committed to the branch. Source-level call-path reviews have been performed, and the GPU budget-selection helper was separately compiled and exercised with strict compiler warnings. The repository CMocka target, Windows build, and GPU hardware tests have not been run in this environment.

Before treating the implementation as complete, verify:
1. Windows PowerShell build with the branch's configured CMake preset.
2. NVENC H.264/HEVC/AV1 single- and multi-encoder capture at 4K60, with one deliberately delayed encoder and one healthy encoder.
3. Repeated start/stop, encoder failure during dispatch, lane saturation, source-pool saturation, and device/driver failure.
4. That a healthy lane's callback/queue latency remains independent of a deliberately blocked lane, except for measured shared fan-out copy cost.
5. That the OBS render and Qt UI threads never wait for lane availability, lane completion, or lane worker joins.
6. That aggregate GPU retention remains within the documented mix-wide cap and that stop/restart returns every safe preallocated surface to the shared lane reserve.
7. OpenGL/CUDA and other third-party GPU texture encoders on their supported platforms; the D3D11 NVENC path is the only path with a separate fan-out D3D11 context in the current implementation. Non-Windows lane allocation and fan-out still use the shared OBS graphics context and can serialize with rendering; they are not yet equivalent to the isolated Windows path.


## Related recording-output implementation

The in-process FFmpeg MOV/MP4 muxer, asynchronous recording packet worker, custom AVIO writer integration, empty-recording finalisation workaround, fragmentation bounds and dependency limitation are documented in [PR3_RECORDING_PIPELINE_IMPLEMENTATION.md](PR3_RECORDING_PIPELINE_IMPLEMENTATION.md).
