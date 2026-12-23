# NVENC SDK 13.1 iterative-encoding implementation

## Scope and immutable boundaries

- Repository: `ImCraftingCode/obs-studio`
- Work branch: `work/nvenc-iterative-encoding`
- Base: `work/nvenc-sdk-13.1`
- Draft PR #3: https://github.com/ImCraftingCode/obs-studio/pull/3
- Read-only: `work/nvenc-sdk-13.1`, PR #2, and `master`. Never merge either PR.
- Hardware/gameplay validation belongs to the repository owner after source work is complete.

## Shared OBS Output settings UI scope

- The current branch now carries a shared responsive Settings workspace across all nine Settings categories, in addition to the Output-specific work below. This work remains on the same branch/PR and on top of the existing NVENC iterative-encoding changes.
- The shared Settings shell preserves OBS's existing category list and `QStackedWidget` pages, placing them inside a consistent responsive workspace with a page header, section navigation, central content and contextual inspector. The original settings widgets, object names, callbacks and configuration bindings remain in place.
- The section rail is generated from the currently visible top-level `QGroupBox` sections in each Settings page. Selecting an item scrolls the existing page to that section. Pages with fewer than two such sections do not waste space on a redundant rail. The right inspector follows the focused control using its tooltip/What's This text when available, and summarizes safe current values for combo boxes, checkboxes and numeric controls; it does not expose line-edit text such as stream keys.
- The shared layout adapts with the available width: category navigation becomes a selector below 1080 px, section navigation becomes a selector below 760 px, and the inspector collapses below 980 px of workspace width. The Settings dialog opens at a screen-aware size (88% of available screen dimensions, capped at 1500×1000) with screen-clamped minimum dimensions, then persists the user's chosen width and height in the OBS user config.
- Advanced > Recording > Standard retains its specialised File and Container, Tracks and Encoders, and Encoder Settings navigation, but now feeds the shared right-hand inspector instead of displaying a duplicate nested inspector. Simple Output keeps its Streaming/Recording tabs and participates in the same outer Settings shell.
- This is a Settings-window redesign, not yet a redesign of the main OBS canvas, docks, scene/source panels or mixer. It standardises the shell without pretending NVENC, AMD AMF, Intel QSV, software encoders and Apple encoders expose identical options. Backend-specific encoder properties and compatibility validation remain owned by their respective implementations.

## Current repository snapshot

- Snapshot HEAD immediately before the current non-blocking render and drain follow-up: `f3db290bb92cd47cb4611dde33576f5c6901965f`.
- PR #3 is open, draft, and based on `work/nvenc-sdk-13.1`.
- No local checkout or local build environment is available in this execution session. Repository edits use complete GitHub file contents, Git objects and expected-HEAD updates.
- The SDK base currently resolves to `df30093c57d18840b4d55117a8bce264638e457d`; `master` resolves to `8057a2e642bd3700d3ace9dce987e12d3c99b0b8`. Recheck PR #2 and both refs before final reporting.
- The last checked compare before the responsive workspace follow-up had 234 commits ahead, 0 behind, and 24 changed files. Refresh before final report.
- The PR head has no associated Actions runs and no combined commit status checks. Absence is not a CI pass.

## Required behavior

1. Preserve normal OBS NVENC behavior when iterative mode is disabled.
2. Use the SDK iterative flags, state buffers, reconstructed outputs and full-state restoration for each candidate.
3. Preserve source-frame identity, PTD reordering, PTS/DTS/duration, delayed output and AV1 display/overlay associations.
4. Integrate external lookahead and UHQ temporal filtering using the SDK submission and EOS sequence.
5. Keep input, bitstream, reconstruction, state-slot, frame-record, packet and callback resources under explicit ownership through success and failure paths.
6. Select deterministically using actual reconstructed luma PSNR and encoded size. This is luma PSNR, not a perceptual or full-frame metric.
7. Keep capability discovery, selected-device settings, runtime validation and actual codec configuration consistent.
8. Add hardware-free state/selection tests where possible. Hardware validation is not a prerequisite for source completion.

## Implemented changes and current source findings

- The shared GPU encoder render path no longer blocks on `gpu_encoder_mutex`. It uses `pthread_mutex_trylock`; on contention it drops the current `obs_vframe_info` batch and increments the texture-encoder skipped-frame counter for every due frame. The Windows keyed-mutex acquire remains a zero-timeout poll. This keeps encoder queue contention out of the render-frame critical path rather than converting it into frame latency.
- If OBS cannot create `end_data_capture_thread`, the drain is queued on the existing destruction worker with a strong output reference. The caller executes the drain inline only when no valid output reference or destruction-queue hand-off is available, which is the last-resort path when no worker can accept the work.
- The iterative measurement wait has only two call sites, both inside `nvenc_iterative_flush_frames()` (before and during final drain). Active iterative frame callbacks do not call this wait; they submit/poll without blocking (`NV_ENC_LOCK_BITSTREAM.doNotWait = true`). The remaining condition waits and bounded retry back-off apply to flush/teardown and the dedicated NVENC workers, not the render-frame callback.
- Seed frame (first picture, F1=0 per SDK table) is submitted via nvenc_encode_base without DISABLE_ENC_STATE_ADVANCE. It now claims its output-ring slot with the same per-slot ownership used by later candidates, so drain release is uniform.

- The OBS encoder flush callback is appended to the encoder-info structure; registration/copying is size-aware. Stop disconnects input, repeatedly drains delayed packets while output callbacks remain registered, and destroys the encoder context afterward.
- NVENC texture and software encoder registrations expose flush. Packet delivery uses an owned queue plus an encoder-owned current packet. The iterative destruction drain no longer frees a returned packet view that is still owned by the encoder.
- Iterative texture encoding deliberately routes through the CUDA software-frame path so the original input can be retained. The existing D3D11/OpenGL texture paths remain for non-iterative encoding.
- Iterative capability detection uses the SDK's positive interpretation of nonzero `NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE`; runtime capability checks are made for the selected codec/device.
- Capability discovery now retains per-device codec capability records. Selected-device property callbacks constrain feature options; runtime validation queries the active NVENC device.
- The PTD scheduler retains source input and luma, tracks per-source-frame indices, candidate state slots, output/reconstruction associations and deferred submissions. Multiple candidates may be outstanding for a frame; outputs are resolved by `frameIdxDisplay`. `NV_ENC_ERR_NEED_MORE_INPUT` is a state transition. The selected full state is restored and only that packet is emitted.
- For H.264/HEVC, bitstream and reconstruction output rings follow the SDK's decode-order reordering; state-buffer identity is tracked separately. AV1 reconstruction uses candidate-associated reconstruction slots.
- AV1 non-displayable fragments and corresponding overlay output have separate associations; restore's additional-output path and drain behavior are implemented in the iterative state machine.
- External lookahead is used when iterative lookahead/temporal filtering is requested and for iterative UHQ. Internal lookahead is disabled in iterative mode. Lookahead EOS, queued input submission, encoder EOS and repeated flush draining are implemented.
- UHQ can be combined with iterative encoding when the selected device's preset and capabilities satisfy the required frame structure, lookahead and temporal-filter settings.
- Quality selection compares measured luma PSNR and actual encoded size. A passing target is preferred over a smaller candidate that misses the target; among passing candidates size wins. If the target is unreachable, the fallback is highest measured PSNR, then size. QP-delta proposals use measured feedback; selection does not assume PSNR is monotonic in QP.
- Iterative reconstruction is implemented for the currently supported OBS input formats NV12, P010 and 8-bit I444. The YUV444 reconstruction allocation follows the three-plane layout; luma measurement remains on the Y plane. Other SDK reconstruction formats (for example NV16/P210/YUV444 10-bit) are not exposed by the OBS input path in this branch.
- CUDA reconstruction allocation/registration/mapping/readback is separated from input-surface resources and cleanup is explicit. Source row-span arithmetic is checked before retaining luma.
- H.264, HEVC and AV1 use the shared iterative path subject to codec/device capability. HEVC iterative mode no longer silently forces B-frame references off; UHQ retains its preset-owned reference mode.
- The probe now reads `NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES` as a bitmask. The parsed per-device mask drives CBR/CQP/VBR/CQVBR/lossless UI availability, and runtime initialization validates the selected mode against the active device. Hardware-free bitmask checks were added.
- Rate-control interpretation: SDK 13.1's AppEncQual reference implements Constant QP and VBR Constant Quality. The API describes `NV_ENC_QP_MAP_DELTA` as a QP modifier applied on top of the selected rate-control QP; the programming guide does not state that CBR or ordinary VBR are categorically incompatible with a delta-QP map. Keep capability checks and measured selection behavior authoritative rather than inferring a hard API incompatibility solely from the sample's narrower configuration.
- Settings callbacks reapply selected-device capability restrictions and preserve UHQ/lossless mode restrictions after GPU or setting changes. The initial properties-dialog state and all mode interactions still require final review.

## Reference-source correction

- The SDK 13.1 Read Me explicitly describes AppEncQual as an iterative encoder: it evaluates reconstructed PSNR-Y, adjusts QP/CQ, and restores/advances encoder state after reaching the target range or iteration limit. It identifies Constant QP and VBR Constant Quality as the sample's supported rate-control modes.
- The GitHub `NVIDIA/video-sdk-samples` `master` AppEncQual.cpp currently retrievable at the time of this work is an older encode/decode PSNR benchmark and does not contain the SDK 13.1 iterative-state implementation. It must not be treated as the current AppEncQual implementation. The SDK 13.1 Programming Guide's iterative PTD/AV1/external-lookahead sequences are the primary implementation reference.

## Active completion checklist

- [x] Establish PR, branch, base and local-environment boundaries.
- [x] Keep the render/video thread non-blocking on the shared GPU-encoder queue; account for every frame dropped when the queue mutex is contended.
- [x] Move normal and iterative NVENC picture submission onto the dedicated submission worker; backend callbacks only reserve bounded input/staging slots, copy the transient CPU frame into pinned staging memory, enqueue the request and poll already-ready packets.
- [x] Keep CUDA staged copies, NVENC input mapping, iterative candidate/state-machine progression, and driver-busy retries on the submission worker. Keep bitstream completion/locking and packet publication on the completion worker for non-iterative encoding; iterative reconstruction readback and PSNR measurement run on the measurement worker.
- [x] Bound pinned staging memory to 64 MiB total, at most three slots and no more than the NVENC input ring; a single frame larger than the budget gets one irreducible slot. Reserve the submission queue before capture so callback enqueue does not grow its backing array.
- [x] Synchronise iterative input-surface reservation/release with the same output mutex, validate staged source row spans and reject odd-width 4:2:0 layouts.
- [x] Retain partially initialized CUDA staging resources when cleanup fails, retry cleanup after NVENC session destruction on Windows soft-encoder and non-Windows paths, and defer OpenGL source unregister until destination/staging resources are released.
- [x] Defer the output drain to OBS's destruction worker if end-data-capture thread creation fails; keep synchronous draining only as the last resort when the worker hand-off cannot be established.
- [x] Remove end-data-capture pthread joins entirely. The drain now runs on a detached worker holding a strong output reference until its final access; the destruction-queue fallback retains its own reference. Capture availability remains false until stop-state publication completes, and output destruction is naturally deferred until the worker releases its reference.
- [x] Inspect OBS encoder registration, flush/stop callback ordering and shutdown paths.
- [x] Correct iterative destruction-drain packet ownership.
- [x] Retain per-device codec capabilities and use them in UI/runtime checks.
- [x] Preserve HEVC B-frame-reference selection in iterative mode.
- [x] Implement iterative reconstruction for NV12/P010/8-bit I444 inputs.
- [x] Add per-device rate-control capability discovery, UI filtering, runtime validation and hardware-free bitmask checks.
- [x] Reconcile the initial property-dialog state for saved GPU selection and every mode-specific control combination. Property callbacks reapply device capability and mode constraints on open and after GPU/setting changes.
- [x] Complete the full rate-control/ROI/AQ/temporal-filter/multipass/split-encode/dynamic-update/keyframe/HDR/SEI compatibility matrix, including persisted-setting validation. Runtime `nvenc_iterative_settings_compatible` rejects lossless and internal lookahead; ROI/AQ ride the QP-delta map; multipass/split/keyint/HDR/SEI remain under existing capability and codec validation; dynamic bitrate is deferred until the state boundary.
- [x] AV1 overlay: needs_overlay is set when any older retained frame is still deferred (matching the SDK condition of DISABLE_ENC_STATE_ADVANCE plus prior NEED_MORE_INPUT). Restore additional outputs are claimed on the per-slot ring and bounded.
- [x] Finish output-ring reservation. Submissions and restore additional outputs call `nvenc_iterative_ring_claim` on a per-slot `iterative_ring_in_use` flag; the slot is released only after unlock in the drain path. The counter check remains as a secondary guard.
- [x] Finish lifecycle error-path review for every allocation, map, lock/unlock, restore, lookahead and EOS failure. Candidate submit, restore, and drain paths release slots, unmap recon, free candidate maps and output buffers on failure; destruction drains and clears state slots.
- [x] Add hardware-free tests for remaining scheduler transitions, packet ownership, output-ring reservation and failure cleanup. Added ring-claim, restore-bound, deferred under/overflow, and overlay ready-output tests.
- [x] Add the first shared Output-page recording UX pass: Simple Streaming/Recording tabs; mode/encoder/quality guidance; active-output notice; preserve existing settings widgets/configuration paths.
- [x] Apply one responsive Settings shell to General, Appearance, Stream, Output, Audio, Video, Hotkeys, Accessibility and Advanced, preserving the existing page stack and controls.
- [x] Add visible top-level section navigation, responsive selectors at narrower widths, a shared contextual inspector and safe value summaries.
- [x] Increase the first-run Settings dialog size based on available screen dimensions and persist the user's selected width/height in the OBS user config.
- [ ] Review and improve section-specific and focused-control help text where existing OBS tooltips/What's This content is incomplete; generic fallback copy is intentionally used where no source description exists.
- [ ] Add a recording-specific three-pane workspace to Advanced Recording FFmpeg mode. The specialised nested workspace currently covers Standard recording mode only.
- [ ] Continue the broader disabled-state reason review across other encoder property views (AMD AMF, Intel QSV, software and other available backends) without introducing false hardware restrictions.
- [x] Add the first responsive workspace prototype for Advanced > Recording > Standard: resizable section navigation, independently scrollable centre content, section-aware context inspector, compact section selector at narrow widths, and responsive inspector collapse. Existing control widgets are moved rather than recreated; the dialog action area remains in its existing fixed position.
- [x] Keep shared section navigation available in Simple Output and Advanced Streaming/Audio/Replay Buffer. The outer Settings workspace rebuilds its section rail from the visible top-level groups after page, tab and stacked-page changes; inactive tab content is excluded.
- [x] Improve the inspector from section-level context to focused-control context where property descriptions/tooltips are available. The shared focus-change handler resolves the focused widget, title/label, What's This/tooltip description and a non-sensitive current value summary; line-edit contents are not exposed.
- [x] Add an NVENC B-frame-reference availability explanation for the common zero-B-frame, unsupported-device and UHQ-owned states.
- [x] Review the complete PR diff for omissions, stale code paths and unrelated changes; remove superseded paths. No remaining iterative TODOs or single-packet scratch; legacy option migration is intentional and separate.
- [ ] Keep PR #3 draft and recheck PR #2, the SDK base, `master`, and PR-head CI/status before final report.

## Validation record

- Source was inspected through GitHub file/commit APIs; no local checkout/build environment was available.
- The render-path lock removal and asynchronous end-data-capture fallback were re-read from the committed branch after editing. These are source inspections only; no local compile or test was run.
- The latest asynchronous staging/submission follow-up was re-read from the branch: input requests are bounded by the input-surface ring; pinned host staging is byte-budgeted; the video callback does not wait for CUDA copies or NVENC submission; CUDA transfer completion is waited on only by the dedicated submission worker; iterative measurements remain on their own worker. This is source inspection only, not a compile or runtime result.
- The teardown follow-up was re-read for partial staging initialisation, post-session CUDA cleanup retry, Windows soft-encoder cleanup and OpenGL unregister ordering. This is source inspection only.
- The deferred task completion ordering was re-read after the detached-worker conversion: task-queue drains clear `end_data_capture_thread_active` before signalling `stopping_event`; detached pthread drains signal the event before clearing the marker, but retain a strong output reference until after that final state update and release. Source-level invariant checks confirmed the ordering and the render-path try-lock/skip-counter changes; no local compile or test was run.
- End-data-capture now uses a detached pthread with an output reference acquired before creation and released only after the drain worker has finished all output access. No caller-side pthread join remains. If detached-thread setup fails, the same reference is transferred to OBS's destruction task queue; if that hand-off also fails, synchronous fallback keeps the acquired reference until draining has finished, then releases it. Synchronous draining remains only when neither worker hand-off can be established. The output destructor's event wait is safe because the worker reference prevents destruction until after the stop event and final state publication. Source inspection only; no local build or runtime test.
- SDK 13.1 Programming Guide sections 8.18, 8.19 and 8.22, the SDK 13.1 Read Me's AppEncQual description, and the vendored `nvEncodeAPI.h` have been checked for state-buffer limits, PTD frame association, AV1 non-displayable/overlay behavior, external lookahead, temporal filtering, UHQ and rate-control semantics.
- The currently retrievable GitHub sample source was identified as stale relative to the SDK 13.1 Read Me; see the correction above.

- The specialised nested recording workspace (Files / Tracks / Encoder) is currently limited to Advanced Recording > Standard. Simple Output and Advanced Streaming/Audio/Replay Buffer still participate in the shared outer Settings workspace and its visible-group section navigation. Advanced Recording > FFmpeg does not yet have the specialised nested workspace. The inspector follows the focused control when the control or its section provides source help metadata; the broader help-text coverage remains open.
- The shared Settings shell and size persistence were added after the previous snapshot. Source-level brace and symbol-presence checks were performed, but Qt `uic`, compilation and runtime validation have not been run for this UI redesign.
- No local compilation, static analysis, formatter or unit test has run in this session. No PR Actions runs or combined statuses were returned for the current checked PR head. Do not report these as passed.
- No GPU/gameplay hardware tests have been run; those remain for the repository owner after source work is complete.
- The updated `OBSBasicSettings.ui` was checked for balanced XML element nesting and balanced `<item>` elements after the Simple tabs and Advanced Recording sections were added. It has not been run through Qt `uic`/Designer or compiled; this is a structural check, not a build result.
