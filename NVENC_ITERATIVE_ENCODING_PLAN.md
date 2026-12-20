# NVENC SDK 13.1 iterative-encoding implementation

## Scope and immutable boundaries

- Repository: `ImCraftingCode/obs-studio`
- Work branch: `work/nvenc-iterative-encoding`
- Base: `work/nvenc-sdk-13.1`
- Draft PR: #3 — https://github.com/ImCraftingCode/obs-studio/pull/3
- Read-only: `work/nvenc-sdk-13.1`, PR #2, and `master`. Never merge either PR.
- Hardware/gameplay validation belongs to the repository owner after source work is complete.

## Current baseline

- Inspected PR #3 at HEAD `6784a3d9109510471258217353a9729ab6b1e6e9`.
- PR #3 is open, draft, and based on `work/nvenc-sdk-13.1`.
- No local checkout or build environment is available in this execution session. Repository changes use GitHub Git objects and expected-HEAD updates.
- Current compare against the SDK base: 98 commits ahead, 0 behind, 18 changed files.
- The current PR head has no associated pull-request Actions runs and no combined commit status checks. No CI pass is established.

## Required behavior

1. Preserve OBS's normal NVENC behavior when iterative mode is disabled.
2. Use the SDK iterative flags, state buffers, reconstruction outputs, and full state restore for each candidate.
3. Preserve source-frame identity, PTD reordering, PTS/DTS/duration, delayed output and AV1 display/overlay associations.
4. Integrate external lookahead and UHQ temporal filtering using the SDK's submission and EOS sequence.
5. Keep every input, bitstream, reconstruction, state slot, frame record, packet and callback under explicit ownership through all error and teardown paths.
6. Select deterministically from measured reconstructed luma PSNR and encoded size. The metric remains luma PSNR; it is not a perceptual or full-frame metric.
7. Make capabilities, settings UI, selected-device behavior and runtime validation agree.
8. Add hardware-free state/selection tests where possible. Hardware validation is not a prerequisite for source completion.

## Reviewed baseline behavior

- Iterative capability detection treats nonzero `NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE` as support, matching the vendored SDK header.
- The PTD scheduler retains frames and candidate state, handles `NEED_MORE_INPUT`, uses `frameIdxDisplay`, and restores selected state. A suspected deferred-frame mismatch was traced through candidate accounting and was a false alarm; do not regress this path.
- Iterative mode deliberately reroutes the texture encoder to the CUDA software-frame path. D3D11 remains the normal non-iterative path.
- Reconstruction currently supports NV12 and P010 only; iterative I444 is explicitly rejected.
- The hardware-free test target covers selection and several state helpers, but no local build/test execution is possible here.

## Active engineering checklist

- [x] Establish baseline HEAD, PR state, branch/base boundaries, and absence of local build environment.
- [x] Inspect OBS encoder registration size handling and stop/flush callback ordering.
- [ ] Correct packet ownership during iterative destruction drain.
- [ ] Reconcile per-device capability reporting with settings UI and selected GPU.
- [ ] Resolve codec-specific B-frame reference configuration for iterative and UHQ modes without silent setting overrides.
- [ ] Complete reconstruction-format, pitch, crop, bit-depth and sample-range audit; implement or explicitly gate supported formats.
- [ ] Complete rate-control, ROI/AQ, temporal-filter, multipass, split-encode, dynamic-update and keyframe/GOP compatibility matrix.
- [ ] Complete AV1 hidden/overlay and restore-additional-output review, including output accounting and EOS.
- [ ] Harden OBS flush failure reporting and verify stop/restart/group/shutdown paths.
- [ ] Add hardware-free tests for missing state-machine transitions and ownership paths.
- [ ] Review full diffs and resulting branch state after each logical commit.
- [ ] Update PR #3 while keeping it draft; recheck PR #2 and the SDK base remain unchanged.

## Validation record

- Source was inspected through the current branch's GitHub file and commit APIs.
- SDK 13.1 behavior was checked against the official programming guide and vendored `nvEncodeAPI.h` where implementation details were uncertain.
- NVIDIA's `AppEncQual` sample inspected is a decode-and-PSNR sample, not by itself an iterative-state-selection implementation.
- No local compilation, static analysis, formatter, unit test or GPU test has been run. Do not report any of these as passed unless actually executed.
