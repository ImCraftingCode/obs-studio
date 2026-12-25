# PR3 recording pipeline implementation

**Branch:** `work/nvenc-iterative-encoding`  
**PR:** [#3](https://github.com/ImCraftingCode/obs-studio/pull/3)  
**Implementation snapshot:** 24 December 2026  
**Verification:** source changes are committed; Windows build and hardware tests remain outstanding.

This note records the implementation currently on PR3 and explicitly separates source-level behavior from unverified runtime behavior.

## GPU capture and scheduling

The Windows capture and encoder path remains WGC/D3D11. The video mix owns a bounded shared source pool and independent per-encoder lane surfaces. A mix-wide dispatcher publishes source frames to serial lane workers; it does not call encoder plugin callbacks. Each lane owns its queue, surface credits, in-flight leases, worker and failure state.

The aggregate texture pool is limited by frame dimensions/format, a maximum of 64 surfaces and the existing 256 MiB configured cap. On Windows, mix initialization queries `IDXGIAdapter3::QueryVideoMemoryInfo` on the adapter backing OBS's D3D11 device. The selected budget is:

`usable = min(256 MiB, max(0, DXGI local budget - process local usage - 64 MiB reserve))`

The number of surfaces is derived from `usable / frame_bytes`. The reserve protects the rest of OBS rendering and other local-memory allocations. If DXGI budget querying is unavailable, the scheduler logs a warning and falls back to the fixed cap. The query is currently sampled at mix initialization; there is no mid-session DXGI budget-change notification or dynamic pool trimming yet.

### Admission and overload

A frame is accepted into a stage only after that stage has reserved a backing surface.

- If the shared source pool has no available credit, the new interval is rejected before publication, counted in `gpu_encoder_source_backpressure_drops`, and included in skipped-frame accounting. The dispatcher and already accepted descriptors continue running.
- If an accepted shared-source descriptor loses its keyed-mutex ownership during fan-out, the mix records `gpu_encoder_source_fanout_failures` and counts any intervals that did not reach the lanes as `gpu_encoder_source_frames_abandoned`, with the source sequence range in the terminal log. A current interval already offered to lanes is not counted twice; per-lane admission/abandonment is accounted separately.
- If the dispatcher cannot deliver a lane's final accepted sequence boundary, queued descriptors that never entered the encoder callback are returned to the pool and counted separately as `accepted_frames_abandoned`, with first/last source sequence in the stop log. This exceptional terminal path is not reported as ordinary unaccepted backpressure.
- If an encoder lane has no available surface credit, that source interval is rejected for that lane before it enters the lane queue. The lane increments `backpressure_drops` and records the last affected sequence. Other lanes continue; the lane resumes as soon as a completion returns a surface.
- On Windows, a zero-timeout dispatcher `AcquireSync` returning `WAIT_TIMEOUT` no longer immediately retires the lane. The unchanged surface descriptor/key is rotated to the back of the lane's available queue and retried on later source frames; the current interval is counted as unaccepted backpressure. A continuous five-second timeout retires that surface and fails the affected lane. Non-timeout keyed-mutex errors remain terminal.
- On Windows, every newly started lane first reserves two baseline surfaces. Any additional surfaces are leased from the mix-wide preallocated reserve, and the dispatcher rotates the first growth opportunity by source sequence so a lane earlier in registration order cannot always consume shared credits first.
- A non-timeout keyed-mutex failure, abandoned mutex, D3D11 device removal/reset/hang, failed dispatcher resource handoff or fatal encoder callback uses a terminal failure path. The affected lane or shared scheduler stops admitting new work, drains work it can still process, retires resources with uncertain ownership and reports the failure.

Admission drops are explicit and unaccepted. They are not represented as successfully encoded frames. A frame already in a queue or held by a completion-backed texture lease is accepted work and is not silently removed to make room for newer input.

## NVENC D3D11 input ownership

The Windows NVENC texture encoders opt into the appended `async_texture_release` capability. libobs assigns a lease ID and records it in the lane's in-flight registry before entering the plugin callback. Pre-registering the lease makes an immediate completion safe: completion cannot race ahead of core ownership bookkeeping.

The GPU dispatcher owns one D3D11 device per video mix, and Windows NVENC texture encoders now retain that same device rather than creating a second D3D11 device on the same adapter. The mix-owned immediate context has D3D11 multithread protection enabled before it is exposed to plugins. The core passes the dispatcher's already-opened `ID3D11Texture2D` and corresponding `IDXGIKeyedMutex` interfaces through the encoder-texture callback. NVENC takes its own COM references to this exact interface pair rather than independently reopening the shared handle. This keeps dispatcher copies, keyed-mutex acquisitions/releases, and NVENC registration on the same device and resource-interface identity while retaining the independent OBS rendering device and per-encoder serial lanes.

For compatible ordinary NVENC input, the existing lane D3D11 texture is registered directly with NVENC. The path requires matching encoder dimensions and native NV12 or P010 format. It removes the additional lane-to-private-input GPU copy. If the resource is incompatible, the previous copy/deferred-input path remains available. Iterative encoding deliberately retains its private input path because one source frame can be submitted repeatedly across candidate states.

For D3D11 hand-off diagnosis, launching OBS with OBS_NVENC_FORCE_COPY_INPUT=1 bypasses direct registration and forces the existing private-input GPU-copy path. This is a temporary comparison switch, not the default or a performance recommendation. The first two keyed-mutex returns also log a same-device AcquireSync/ReleaseSync probe using the just-published key; compare that result with the dispatcher-side acquisition immediately afterwards.

The ownership sequence is:

1. The lane worker acquires the texture's keyed mutex and queues an input request to the NVENC submission worker.
2. The submission worker maps the registered external D3D11 resource and submits it to NVENC.
3. A transient `NV_ENC_ERR_ENCODER_BUSY` leaves the input mapped and leased while the submission worker retries. Each completed output resets a 20-second no-progress timer; steady completion progress can therefore continue beyond 100 retries, while a continuous stall remains a terminal encoder failure. Busy retry policy tests cover the timeout boundary and progress reset. It is not treated as a successful submission. If a terminal failure stops the submission worker with requests still queued, those unsubmitted requests are counted separately as `unsubmitted_requests_abandoned` in the final pipeline summary.
4. The completion worker waits for the output event, locks/copies/unlocks the bitstream, unmaps the external input, releases the keyed mutex and completes the libobs lease.
5. Only after that completion does libobs make the lane texture reusable. Failed unmap or uncertain ownership retires the texture; it is not speculatively reused.

Keyed-mutex timeout is distinguished from abandonment and device-loss errors. Timeout receives bounded retries on the isolated lane worker. Abandoned mutex and device removal/reset/hang are terminal and include HRESULT/removed-reason diagnostics.

Shutdown has a pre-join drain callback. libobs closes lane admission and waits for callbacks already admitted to reach their submission boundary, then invokes the encoder drain hook before joining the lane worker. On a normal stop, NVENC submits EOS and waits for outstanding submissions/completions. On a terminal failure, the drain hook stops and joins the NVENC submission worker first, then the completion worker, and only then retires remaining external inputs through the normal cancellation path. That path attempts NVENC unmap and keyed-mutex release before returning the core lease as non-reusable; an uncertain D3D11 ownership boundary remains retained. The normal destroy path uses the same post-join retirement boundary. This avoids racing a completion callback while releasing a registered input lease. If either worker cannot be proven exited, or the backend reports drain success while any completion-backed core lease remains in `lane->inflight`, cleanup retains the lane/encoder resource rather than freeing it under a live registration. Texture unregistration is attempted only after the core confirms that all async leases have been returned. NVENC private D3D11 input and deferred-texture cleanup is attempted before session teardown, then retried after `nvEncDestroyEncoder` if registrations or mappings could not be released. A failed post-session retry retains the backend context and COM references rather than freeing resources whose ownership is uncertain. The MP4 output destructor likewise retains its serializer/output state if writer-thread join fails and `serializer.data` remains non-null; an ordinary storage error still frees the serializer after a successful join. If libobs retains the encoder lane after its drain hook fails, a detached NVENC cleanup worker retries after both NVENC workers have stopped; it releases the retained core lane only after D3D11 mappings, keyed-mutex ownership and source leases have reached a known terminal state. The retry worker backs off to a five-second interval if the driver continues to reject cleanup. The core cleanup API reports whether it actually released the retained lane; the worker keeps the backend alive and retries that handshake if the lane worker has not yet crossed its join boundary or stop teardown is still pending. The retry worker also holds its own strong OBS encoder reference, independent of the lane reference, so a simultaneous stop-thread clear cannot destroy the backend just before the worker enters the cleanup API. Direct-input completion snapshots the lease ID and next key before returning keyed-mutex ownership, and serializes `ReleaseSync` with the per-handle key-state update. Copy-path source leases retain their own next-key value, so a later acquisition cannot overwrite the key needed to retire an earlier lease. Core GPU lease release is idempotent for an already-retired lease and resolves the mix through the retained lane when the encoder's media association has already been detached. CUDA input surfaces now use the same checked cleanup path when stream creation or NVENC registration fails during initialization; any partially-created array/stream that cannot be released immediately is retained in the surface inventory for teardown retries. CUDA/OpenGL Y and UV image registrations are likewise retained as cleanup entries when the second registration fails, so a partially-created interop pair is not lost before `cuda_opengl_free` and final CUDA-context cleanup.

## Recording output and fragmented MP4

The existing asynchronous output architecture remains around the muxer:

- encoder callbacks take packet references and enqueue them into a bounded recording queue;
- one recording worker owns muxing, split-file state and chapter handling;
- the existing asynchronous buffered-file serializer owns sequential file writing;
- the configured storage profile continues to select the writer's buffering behavior.

The packet queue is bounded at 8,192 slots and 32 MiB. The total retained packet-reference budget remains 256 MiB. These limits apply to queued/worker-owned packet references; FFmpeg's current fragment sample cluster is separately bounded by MOV muxer options. Packet PTS/DTS values remain in source-frame ticks when a frame-rate divisor is active; the packet time-base numerator stays `fps_den`, and the timestamp step advances by the divisor. NVENC's per-picture input duration and normal-mode B-frame reorder offset use that same full source-tick interval. The MOV stream advertises the effective divided frame rate and assigns each video sample a duration that rescales the full divisor interval into the negotiated stream time base. Microsecond conversion uses both rational components, including fractional frame rates such as 30000/1001.

The custom MP4 box writer has been replaced by an in-process FFmpeg `libavformat` MOV muxer. It does not use an FFmpeg subprocess or FIFO. A custom AVIO context maps FFmpeg writes and seeks onto the existing serializer.

The muxer creates all configured video/audio streams, including sparse encoder slots. It sets codec IDs, video extradata/configuration records, dimensions, color range/primaries/transfer/matrix, audio sample rate/channel layout and priming samples. OBS H.264 AVCC, HEVC HVCC and AV1 configuration/packet representations are converted to the forms expected by MOV. Audio channel layouts preserve OBS-specific 2.1, 4.1 and ALAC 7.1 mappings.

Packet PTS and DTS are passed independently and rescaled from each OBS packet time base to the stream time base, preserving B-frame decode order. The OBS output interleaver releases a packet only after every other active audio and video track has reported a strictly later decode timestamp. High-water marks are maintained per track and rebuilt after each track's startup timestamp offset is applied. After every encoder completes its terminal drain, the output flushes the remaining already-sorted packets so the look-ahead rule cannot strand the final packet of a track. The shared interleaver is bounded at 16,384 retained packets and 256 MiB of packet payload. If a track stalls long enough to exhaust either limit, OBS stops that output asynchronously, preserves and drains packets already retained, and counts/logs each packet that could not be retained. The muxer therefore calls `av_write_frame` directly instead of `av_interleaved_write_frame`, which would add an internal per-stream queue outside OBS's byte-based admission accounting.

The muxer writes with `hybrid_fragmented+empty_moov+frag_keyframe`, a two-second fragment-duration target and a 128 MiB fragment-size ceiling. AVIO output is routed to the bounded asynchronous serializer. Header creation only enqueues the initial `empty_moov` bytes; it does not wait for storage on the output-start caller. The dedicated recording worker commits the initial header of the first file and every split segment through a writer barrier before consuming media packets for that file. Subsequent keyframe and two-second fragment boundaries use the same barrier, and clean zero-packet finalisation flushes the initial header and trailer. If the initial barrier fails, the worker waits for data-capture startup to resolve, then requests the normal coordinated output stop; it does not block the output-start caller on storage I/O. Each writer barrier drains earlier queued blocks and calls `fflush` on the writer thread, moving complete preceding fragments out of the process's stdio buffer and into the OS file cache. This improves application-crash recovery; it is not an `fsync`/`FlushFileBuffers` durability guarantee. A storage write/flush failure or any earlier packet-muxing failure latches the muxer into a failed state. Packet admission and chapter mutation are then rejected, including packets still held across a split boundary. Finalisation skips `av_write_trailer` and flushes only bytes already handed to the asynchronous writer, without pushing a potentially partial AVIO packet/trailer buffer. The last complete fragments at earlier recovery barriers remain the recovery points; a clean empty or non-empty stop still writes the trailer.

### Empty recording finalisation and FFmpeg dependency

The MOV muxer must run `av_write_trailer` on every clean stop, including a recording that wrote no packets. The underlying FFmpeg bug was fixed upstream in the 8.1 release line and is present in FFmpeg 8.1.3 and later: fragment flush now checks whether the lazily allocated `mdat_buf` exists before resetting it (upstream fix `9f35e220ffbba21c88356eb2bbfa3679ede93793`). PR3 requires FFmpeg 8.1.3 or newer, and `FindFFmpeg.cmake` parses the complete major.minor.patch version.

`mp4_mux_finalise` writes the trailer on clean stop regardless of whether packets were submitted. The explicit `MP4_SKIP_FINALISATION` mode intentionally leaves the output fragmented. Error cleanup still avoids writing a speculative trailer after an earlier muxing or storage failure.

The upstream `obsproject/obs-deps` 2026-10-23 bundle still pins FFmpeg 8.1.2 at commit `38b88335f99e76ed89ff3c93f877fdefce736c13`, so it cannot satisfy this minimum. To keep the normal CMake preset buildable, PR3's `prebuilt` and `qt6` dependency entries now use the compatible `obs-rust/obs-deps` release [2026-10-25](https://github.com/obs-rust/obs-deps/releases/tag/2026-10-25). Its FFmpeg build script pins version 8.1.3 at commit `1041abdc962f4cc4f394aa8de9dc5236c0c3b9e7`; the prebuilt assets are pinned by their published SHA-256 digests in `CMakePresets.json`. CEF and other tool dependencies are unchanged. This is an explicit downstream dependency-source change: builds now consume the `obs-rust` prebuilt bundles rather than the `obsproject` 2026-10-23 release.

The new `test_mp4_empty_finalisation` CMocka regression test creates an MP4 stream over seekable custom AVIO, writes the `hybrid_fragmented+empty_moov` header, submits no packets, and verifies that `av_write_trailer` and the final AVIO flush succeed.

## Preview

The preview display is capped at 60 FPS in normal operation. Recording-start changes the cap to 30 FPS; recording-stop restores 60 FPS. These changes are attached to the recording state transitions, not only to display creation.

This reduces preview work, but does not prove that every possible graphics-driver or UI stall is isolated from composition. The D3D11 encoder fan-out and NVENC submission/completion callbacks do not run on the Qt preview draw callback; end-to-end graphics contention still requires hardware validation.

## Tests and verification

Committed deterministic logic checks include:

- keyed-mutex result classification, bounded-timeout retry, encoder-busy no-progress policy, and divisor-aware NVENC frame-duration/initial B-frame DTS checks in `obs-nvenc-test`;
- GPU memory-budget selection and rotating lane-credit fairness tests in `test_gpu_encode_budget`;
- per-track decode-timestamp ordering, inactive-track handling and bounded interleaver-retention tests in `test_output_interleaver`;
- recording packet-admission budget and divisor-aware MOV track/sample timing tests in `test_mp4_record_budget`;
- buffered-file writer partial-block flush/readback and failed-serializer propagation coverage in `test_serializer`;
- signed rational encoder timestamp conversion, fractional-FPS and frame-rate-divisor coverage in `test_packet_timebase`;
- a zero-packet hybrid-fragmented MP4 trailer regression test in `test_mp4_empty_finalisation`.

The GPU budget selection helper, output-interleaver helper, NVENC busy-timeout policy, and rational packet-timebase conversion helper were separately compiled as standalone C checks with the available compiler using `-std=c11 -Wall -Wextra -Werror -pedantic`; their boundary assertions passed. The timestamp helper check covered 14 cases, including 30000/1001 and 60000/1001 rates, frame-rate-divisor steps, negative DTS, invalid rational values and signed saturation. These checks used standalone harnesses with the corresponding helper logic. They did not build or run the repository's CMocka or NVENC plugin targets.

Not verified in this environment:

- the full Windows/MSVC build or Qt/UIC build;
- the actual CMake/CMocka tests;
- NVENC registration, completion, keyed-mutex and EOS behavior on D3D11 hardware;
- WGC/game capture at 4K60, multi-encoder fairness or overload recovery;
- MP4 playback, B-frame timing, chapters, clean finalisation, process-crash recovery, zero-packet output and storage-error injection;
- runtime preview-stall isolation.

This environment has no local OBS checkout, no CMocka package and no FFmpeg development headers. A shallow clone failed because GitHub DNS resolution was unavailable. No CI workflow run or combined commit status was reported for the checked PR head. Source review and the standalone helper check are not a successful application build or integration test.

The buffered writer reports explicit `fflush` count/time at recovery barriers, and the recording diagnostics dock displays average/peak write-call time separately from average/peak flush time. These barriers move data from the C stdio buffer into the OS-managed file cache; they do not establish durable-media or power-loss guarantees because no `fsync`/`FlushFileBuffers` policy is enabled.
