# GPU Encoder Scheduling and Isolation Design

## Status

Target architecture for PR3. This document describes the required design; it is not a claim that the implementation or runtime validation is complete.

## Problem in the current pipeline

The current `obs_core_video_mix` has one GPU encode worker. For each retained frame, that worker invokes every registered GPU texture encoder in sequence. All encoders receive the same shared texture and advance one keyed-mutex ownership key from one encoder to the next.

That design preserves resource ownership, but it couples encoder progress:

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
- wait for a texture to become available;
- perform the per-encoder fan-out copies;
- join or sleep on a worker.

Queue and pool bookkeeping may use short mutex sections. GPU copies already required to publish the source frame remain on the render path; the additional per-encoder copies move off it.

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

A lane that cannot reserve a surface is marked locally saturated. The dispatcher continues to the remaining lanes. It does not wait for the saturated lane and does not fail unrelated lanes.

The dispatcher may use the OBS graphics context for the fan-out copies, but that context must be entered on the dispatcher thread and left on exit. The copy path must not run on the UI or render thread. The implementation must verify the graphics backend's cross-thread context rules rather than assuming that a graphics context can be used from an arbitrary thread.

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

The worker releases a lane surface back to that lane's available pool only after the callback has explicitly returned texture ownership. A surface whose ownership cannot be recovered is retired and never reused. A failure in one lane must not interrupt the dispatch or processing of another lane.

### 4. Backend thread and graphics-context contract

The dispatcher performs graphics copies. Lane workers invoke encoder callbacks.

The callback contract must state that a GPU texture encoder callback is invoked on a dedicated, stable worker thread for that encoder, not on a shared thread used by other encoders.

Backend-specific constraints still apply:

- D3D11 encoder callbacks use their encoder-owned D3D11 device/context. Immediate-context multithread protection must remain enabled where concurrent operations can enter that context.
- OpenGL/CUDA callbacks must run with the correct shared graphics context current. The implementation must use the supported context-enter/leave path and verify resource visibility before enabling lane execution for that backend.
- A backend that cannot safely execute its callback on an encoder-owned worker must remain on an explicitly serialized backend path until it has a valid worker-context implementation. It must not be silently moved to an unsafe thread.

The keyed-mutex handoff is local to one lane. The dispatcher releases the lane surface to that lane's worker; the worker returns ownership to that lane's next key. There is no cross-lane key dependency.

### 5. Bounded memory and queue policy

The existing 256 MiB shared-texture budget must become a mix-wide budget covering:
- source-pool surfaces;
- every per-encoder lane's surfaces;
- any additional retained GPU-side frame storage introduced by this design.

Do not allocate a 256 MiB pool per encoder. That would multiply GPU memory use by the number of encoders.

Reserve a small source pool for dispatcher backlog. Reserve a minimum lane capacity before admitting a new lane, then allocate additional lane surfaces only from the remaining aggregate budget. A lane must have enough capacity to hold an in-flight callback and at least one queued frame; if that cannot be guaranteed, reject that encoder's GPU-lane startup with a clear error rather than starting a lane that cannot isolate transient delay.

All queues and pools are preallocated to their bounded capacity before frame submission. No queue growth or heap allocation is allowed in the render-thread publication path. Lane memory reservations are released only after the worker has exited and every registered texture has been released.

The exact source-pool count, minimum lane depth, maximum lane depth, and aggregate cap must be derived from frame dimensions and format using overflow-checked arithmetic. The defaults should provide useful burst tolerance at the intended 4K60 workload without unbounded GPU-memory growth.

### 6. Backpressure and failure semantics

There are two distinct exhaustion cases.

**Shared source-pool exhaustion**

A source frame could not be retained for any encoder. This is a mix-wide failure. Drain the source queue and report a terminal recording failure to every lane that was active for the affected sequence range. No frame may be silently replaced.

**One lane's pool or queue exhaustion**

That encoder could not retain another frame, while other lanes can still proceed. Transition only that lane to a draining-failure state:

1. Stop dispatching newer frames to that lane.
2. Drain every frame already accepted into its queue in order.
3. Retire surfaces whose ownership is uncertain.
4. Signal an encoder failure with a precise reason.
5. Let the normal deferred failure-stop path disconnect and flush that encoder.
6. Keep dispatching and processing every unaffected lane.

If the backend itself has failed and cannot process queued frames, report that terminal failure explicitly. Do not claim those frames were encoded or silently classify them as successfully drained.

A lane failure must not set the mix-wide source overflow flag.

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

The existing `stop_gpu_encode` synchronous contract must be audited against its callers. Its drain wait must not run on the render thread or Qt UI thread. User-triggered output stop must route the wait through the appropriate output/control worker. If a current caller can be the UI thread, that caller path needs a deferred completion design; moving the wait to a different function without moving the execution context is not a fix.

### 8. Telemetry

Keep shared-source telemetry separate from per-lane telemetry.

Shared dispatcher:
- source queue depth and peak;
- source pool capacity, available, in-use, and retired counts;
- source sequence accepted/dispatched/completed;
- fan-out copy duration and failures.

Per encoder:
- lane queue depth and peak;
- lane pool capacity, available, in-use, and retired counts;
- last source sequence dispatched and completed;
- callback duration average/max;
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
- Shared source retention failure is reported as mix-wide and never silently drops a retained frame.
- Stopping one encoder does not wait for another encoder's callback or worker.
- Total GPU retention stays within the documented per-mix budget.
- No backend is moved to a worker context that it cannot safely use.
- Telemetry distinguishes shared dispatcher pressure from per-encoder lane pressure.
