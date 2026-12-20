# NVENC SDK 13.1 iterative-encoding implementation

## Scope and immutable boundaries

- Repository: `ImCraftingCode/obs-studio`
- Work branch: `work/nvenc-iterative-encoding`
- Base: `work/nvenc-sdk-13.1`
- Draft PR: #3 — https://github.com/ImCraftingCode/obs-studio/pull/3
- Read-only: `work/nvenc-sdk-13.1`, PR #2, and `master`. Never merge either PR.
- Hardware/gameplay validation belongs to the repository owner after source work is complete.

## Current repository snapshot

- Branch HEAD: `6b76a13dbe5891e5cb4f62bde21cf6be75d047e7`.
- PR #3 is open, draft, based on `work/nvenc-sdk-13.1`, and points at this HEAD.
- PR #2 remains open/draft and unchanged at `07b4d6cef4b0c43d7c6a7ffbf01970d0a036315c`, based on `master`.
- Base `work/nvenc-sdk-13.1` remains `07b4d6cef4b0c43d7c6a7ffbf01970d0a036315c`; `master` remains `8057a2e642bd3700d3ace9dce987e12d3c99b0b8`.
- Compare against the SDK base: 110 commits ahead, 0 behind, 19 changed files. The branch has received concurrent commits; always refresh HEAD and inspect the latest source before each write.
- No local checkout/build environment is available in this execution session. Repository changes use complete GitHub file contents, Git objects, and expected-HEAD updates.
- Latest PR-head check returned no pull-request workflow runs and no combined commit status checks. No CI pass is established.

## Required behavior

1. Preserve normal OBS NVENC behavior when iterative mode is disabled.
2. Use SDK iterative flags, state buffers, reconstructed outputs, and full-state restoration for each candidate.
3. Preserve source-frame identity, PTD reordering, PTS/DTS/duration, delayed output and AV1 display/overlay associations.
4. Integrate external lookahead and UHQ temporal filtering using the SDK submission and EOS sequence.
5. Keep input, bitstream, reconstruction, state-slot, frame-record, packet and callback resources under explicit ownership through success and failure paths.
6. Select deterministically from measured reconstructed luma PSNR and encoded size. The metric is luma PSNR, not a perceptual or full-frame metric.
7. Keep capability discovery, selected-device settings, runtime validation and actual codec configuration consistent.
8. Add hardware-free state/selection tests where possible. Hardware validation is not a prerequisite for source completion.

## Implemented and reviewed

- OBS encoder flush callback is appended to the encoder-info structure; registration/copying is size-aware. Stop disconnects input, repeatedly drains delayed packets while output callbacks remain registered, and only then destroys the encoder context.
- All NVENC texture and soft encoder registrations expose the flush callback. Packet output uses an owned queue plus an encoder-owned current packet; destruction drains without freeing callback packet views, and retained frame records/packet payloads are released during teardown.
- The iterative path deliberately reroutes texture input to the CUDA software-frame encoder so source input can remain retained. Non-iterative D3D11/shared-texture encoding remains unchanged.
- Iterative state capability uses the SDK's positive interpretation of nonzero `NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE`; runtime capability checks are made on the selected codec/device.
- Capability discovery records per-device codec capabilities. Property callbacks reapply selected-device constraints; GPU switching refreshes control enablement and settings-based constraints.
- The PTD scheduler retains source input and luma, tracks frame indices, candidate state slots, output/reconstruction associations, deferred submissions and actual locked outputs. It treats `NV_ENC_ERR_NEED_MORE_INPUT` as a state transition, resolves outputs with `frameIdxDisplay`, measures each candidate's own reconstructed frame, restores the selected full state, and emits selected packets.
- H.264/HEVC reconstruction follows the bitstream ring; AV1 reconstruction follows the candidate-associated reconstruction slot.
- AV1 non-displayable frame fragments and corresponding overlay output have separate tracked associations; restore's additional-output path and EOS are handled in the iterative drain state machine.
- External lookahead is used when iterative lookahead/temporal filtering is requested and for iterative UHQ. Internal lookahead is disabled in iterative mode. Lookahead EOS, queued input submission, encoder EOS and repeated drain callbacks are implemented.
- UHQ can be combined with iterative encoding where the selected device's preset/capabilities satisfy the UHQ frame-structure, lookahead and temporal-filter requirements.
- Quality policy compares actual luma PSNR and encoded size. A target-satisfying candidate wins over any candidate that misses the target; among passing candidates size wins, and unreachable targets fall back to highest measured PSNR. QP-delta proposals use measured feedback; selection never assumes PSNR is monotonic in QP.
- Iterative input is gated to NV12/P010; I444 is explicitly rejected. Reconstructed-frame allocation/registration/mapping/readback is CUDA-backed and released around NVENC session teardown. Source row-span arithmetic is checked before retaining luma.
- H.264, HEVC and AV1 share the iterative path subject to per-codec/per-device support. AV1 B-frame references and HEVC UHQ B-frame-reference settings are retained from the effective configuration; packet priority now consults the effective codec configuration rather than assuming the UI value.
- Hardware-free tests cover candidate selection/ties/target fallback, state-slot ownership, frame-index/deferred bookkeeping, output readiness, DTS arithmetic, reconstruction association, AV1 hidden-frame behavior and invalid iterative settings.

## Active engineering checklist

- [x] Establish branch/PR boundaries and keep PR #2, the SDK base and master read-only.
- [x] Inspect OBS encoder registration, flush/stop callback ordering and shutdown call paths.
- [x] Correct iterative destruction-drain packet ownership and retained-frame cleanup.
- [x] Record and use per-device capability data; refresh selected-device property constraints.
- [x] Preserve effective B-frame-reference configuration for H.264/HEVC/AV1 and derive packet priority from the actual codec configuration.
- [x] Audit supported NV12/P010 source/reconstruction pitch, bit depth, sample range, dimensions and overflow; explicitly reject unsupported iterative I444 rather than silently treating it as supported.
- [ ] Finish the full rate-control/ROI/AQ/temporal-filter/multipass/split-encode/dynamic-update/keyframe compatibility matrix, including every saved-setting/runtime interaction.
- [ ] Finish AV1 hidden/overlay/additional-output buffer accounting and EOS review across repeated NEED_MORE_OUTPUT and multiple deferred frames.
- [ ] Finish per-device capability/UI review for property-dialog initialization and switching across devices with different codec support.
- [ ] Add hardware-free tests for remaining scheduler transitions, packet ownership, output-ring reservation and failure cleanup.
- [ ] Review the complete PR diff for omissions, stale code paths and unrelated changes; update this checklist after each phase.
- [ ] Keep PR #3 draft and refresh PR #2/base/master plus PR-head CI/status before final report.

## Validation record

- SDK 13.1 Programming Guide sections 8.18, 8.19 and 8.22, plus the vendored `nvEncodeAPI.h`, have been checked for iterative PTD behavior, state-buffer limits, frame-index/output association, AV1 non-displayable/overlay behavior, external-lookahead ordering and EOS.
- NVIDIA's `AppEncQual` sample was inspected; its checked-in implementation is not a drop-in iterative-state-selection implementation.
- No local compilation, static analysis, formatter or unit test has run in this session; no PR CI/status checks were returned for the current head. Do not report these as passed.
- No GPU/gameplay hardware tests have been run; those remain for the repository owner after source work is complete.
