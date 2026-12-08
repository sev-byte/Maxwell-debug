# Build A v6 — complete observational capture contract

Status: specification only. This branch is a hand-off for the next implementation; it does not yet contain the v6 C++ capture implementation or a v6 APK.

Base: `skyrim-build-a-v6-capture-contract`, created from Build A v5 candidate commit `b503df5e3dc18987962a0107c4a60f310c98581f`.

## Purpose and evidence separation

One observational build must cover two shader families in one game session, using one capture window, one mark button, and one shared GPU-thread frame anchor:

- **331f family:** per-mesh CB5 loop-trip and indexed-slot/tuple analysis. This is the path for the cave lit-rock saturation test.
- **d51 family:** static chandelier-versus-wall-sconce geometry and raw shader-input comparison for the 15-November pair. New 8-December static evidence makes this an **alpha-tested, zero-colour-output raster-pass candidate**, plausibly a depth prepass or shadow-caster pass rather than a lighting pass. Capture render-pass/framebuffer attachment roles and depth-target metadata so the pass role can be proven, not inferred.

These are separate evidence strata. Never apply the 331f loop, CB5[30].y, or per-slot tuple interpretation to d51. Do not require a flash to run the static geometry comparison.

## Verified shader identities

The exact local SPIR-V files were re-hashed during this review:

| Module | Size | SHA-256 | Verified structure |
|---|---:|---|---|
| `01000a10041ea000_23b2024b1d37cbf9.spv` | 15,668 B | `b8e559fc0f437c5c45da96e903c48cf5be22b27f468d4ed573856e0c17dbaede` | 836 instructions; no `OpLoopMerge` |
| `01000a10041ea000_d51dd8e22a73bdd4.spv` | 2,408 B | `6bf0636ac0503c9e846ca2144f10c5f15932b5c07ae33d354fee9067ff893491` | 155 instructions; no `OpLoopMerge`; two `OpSelectionMerge` |

The d51 fragment module declares CB5 at descriptor set 0/binding 3, CB14 at set 0/binding 4, and sampled image `fs_tex2_20` at set 0/binding 5. Its static accesses include CB5 array vector 2 component x and CB14 vector 0 component x. It has no read of CB5 vector 30 and no four-slot loop. Preserve these as static access facts, not semantic light labels.

## 8-December static reclassification lead: d51 is alpha-tested, likely non-lighting

A raw parse of the archived 2,408-byte d51 fragment module found:

- One fragment `Output` variable, `frag_color0`, at Location 0. No `FragDepth` output.
- One `OpImageSampleImplicitLod` from `fs_tex2_20`; the shader extracts the sampled alpha component (component 3).
- It multiplies sampled alpha by the interpolated `in_attr1.x` value, then performs two ordered float-less-than checks against CB5 vector 2 component x and CB14 vector 0 component x. Each failing branch executes `OpDemoteToHelperInvocationEXT`. There are two demote instructions, no `OpKill`, and no `OpDemote`-equivalent inference is needed: the demote operations are explicit in the binary.
- It writes `frag_color0`, but the runtime pipeline log reports no colour attachment for the associated d51/23b creation sequence and Vulkan validation says Location 0 is not consumed because there is no subpass colour attachment 0.

The 23b vertex entry point writes built-in `Position` plus two user varyings: `out_attr0` and `out_attr1`, both vec4 at Locations 0 and 1. The d51 fragment takes vec4 inputs at those locations; it uses `in_attr0.zw` as the sampled texture coordinates and `in_attr1.x` as the per-vertex alpha factor. This is a compact alpha-test interface, although it is two user varying slots rather than exactly one texture-coordinate vector.

The 3A cross-scene pipeline CSV row at 08:49:00.786 identifies pipeline key `0x63bd2d0a6680efdb` with VS `23b2024b1d37cbf9` and FS `d51dd8e22a73bdd4`; its recorded counts are 2 stable-chandelier binds, 579 chandelier-flicker binds, and 664 fireplace-flicker binds, classified as active in both flickering scenes. A separate GPU log records d51 fragment compilation and a `GraphicsPipeline created: stages=2, attachments=0` event after a 23b/d51 compile pair, together with the Vulkan warning that the fragment Location 0 output is unused because no colour attachment 0 exists.

Important qualifications:

1. In the inspected source, the logged `attachments` field is `color_blend_ci.attachmentCount`. Zero therefore means **zero colour attachments**, not zero total subpass attachments and not proof that a depth attachment exists. The exact depth attachment role/format/extent/layers remain unverified.
2. The GPU log does not print pipeline key `0x63bd2d0a6680efdb` on its pipeline-creation line. The key-to-shader pair is grounded by the CSV; the exact key-to-`attachments=0` association is not yet a direct joined record.
3. The archived SPIR-V files inspected here are 15,668 B (23b) and 2,408 B (d51), while the GPU log reports runtime compiled SPIR-V sizes of 11,372 B and 2,376 B for those same shader-hash names. The guest shader identities match, but the archived modules are not byte-identical to the runtime translation sizes. Treat semantic carry-over as a strong lead pending a raw dump from the exact runtime session/build.

Current classification: **high-confidence alpha-tested fragment behaviour; probable zero-colour-output depth-related pass; shadow-caster identity is a hypothesis, not yet proven.** Do not call d51 a lighting shader. Do not yet label the target image a shadow map without depth attachment/resource evidence.


The separate 331f analysis remains restricted to exact fragment hash `331f0de4dc79b7ba`. Its loop-indexed CB5 access stride is 16 bytes, not 4 bytes.

## Exact fragment-stage gates

Gate by the **fragment-stage hash**, not by a vertex/fragment pair:

- Gate A selects every draw whose fragment-stage hash is exactly `0x331f0de4dc79b7ba`, regardless of vertex shader. This is required because the cave capture contains 331f draws across multiple vertex shaders and pipeline keys; only 3 of the 51 draws per frame use the a71664c0 vertex pair.
- Gate B selects every draw whose fragment-stage hash is exactly `0xd51dd8e22a73bdd4`, regardless of vertex shader.

Every selected draw must record all active shader-stage hashes, including the vertex hash, and the full pipeline key/hash and layout identity. Keep differing vertex shaders, pipeline keys, and layouts in separate analysis strata. The known `a71664c0a2643d30 / 331f` pair is only a subset of the 331f family, not the family gate.

## Payload ranges

Capture buffers in their bound shader stage, preserving stage, slot, guest address, bound range, allocation/binding generation, and read status.

### Gate A — exact fragment hash 331f

- CB1 bytes `[0, 32)` only.
- CB3 in full.
- CB4 in full.
- CB5 in full (512 bytes for the known layout).
- CB15 in full (736 bytes for the known layout).
- CB2 raw 64-bit handle words at byte offsets `0x20`, `0x28`, and `0x90` (24 bytes total).

Known full-buffer sizes from the agreed capture layout are CB3 48 B, CB4 144 B, CB5 512 B, and CB15 736 B. Together with CB1[0..32), the buffer payload is 1,472 bytes per draw; the three CB2 words add 24 bytes, for 1,496 raw bytes per draw before metadata.

### Gate B — exact fragment hash d51

- CB5 in full (512 bytes for the known bound layout; vector 2 alone is an access-focused fallback only if full capture is impossible, and the log must say it is incomplete).
- The **entire runtime-bound CB14 range**, using the actual bound size for that draw. Do not substitute an inferred/fixed prefix.
- CB2 raw 64-bit handle words at byte offsets `0x20`, `0x28`, and `0x90` (24 bytes total).

Keep d51 CB5 and CB14 as raw shader inputs. Do not give them 331f field names or loop semantics.

For all slots, log `bound_size`, `capture_size`, whether the read was attempted, and whether it was skipped/unavailable. A payload cap must never silently become a truncated capture: either capture the whole requested bound range or emit an explicit incomplete/skip reason and increment the corresponding counter.

### Additional d51 raster-pass context — mandatory

Because d51 is now a likely alpha-tested depth-related pass, every selected d51 draw must also record:

- Render-pass and framebuffer identity, subpass index, and the complete attachment list for that draw. For every attachment, log role (colour/depth/stencil), image and image-view identity, format, width/height/depth, sample count, mip level, base array layer and layer count, and load/store/clear information where exposed.
- The active depth-stencil state: depth-test enable, depth-write enable, compare op, depth-bias state, stencil state, rasterizer discard and cull/front-face state.
- All active viewport and scissor rectangles, including index, x/y, width/height, min/max depth, and the effective dynamic/static source.
- Per-frame d51 draw count, per-pipeline-key d51 draw count, and per-caster draw count. Counts must use the explicit GPU-thread frame anchor and count actual draw markers, not pipeline binds.
- The allocation-aware caster identity per draw: vertex/index buffer resource identity and generation, binding offsets/ranges/strides, index format, first index, index count, base vertex and instance count.

The aim is to determine whether the flash coincides with a changed caster set, depth target identity/format/extent/layers, or viewport/scissor/depth state. This is attachment/state metadata only; it is not image-writer tracking and does not add thumbnails or resource-write instrumentation to this build.

Do not infer a depth target from `attachments=0`: in the inspected logger that number is the count of colour-blend attachments only. Capture and report the full render-pass attachment list to distinguish a depth-only shadow-map pass from a no-colour render pass with a different purpose.

## CB2 raw handle identity

Read the three raw 64-bit CB2 words at offsets `0x20`, `0x28`, and `0x90` from the exact bound CB2 guest range. Preserve the raw integer values and the source buffer address/range/generation on every draw. Resolve each handle through the descriptor/TIC path where possible and log the resulting image/view/resource identity separately.

In particular, retain the raw word at `0x90` and join it to the actual resolved image identity associated with `fs_tex2_90`. This replaces the earlier positional texture-mapping assumption. Never infer the image identity from descriptor ordering alone. If a word cannot be resolved, retain the raw value and say unresolved.

## Frame anchor, event order, and draw identity

Use one authoritative **explicit GPU-thread frame counter** as the shared frame anchor. Increment it at a confirmed GPU-thread frame boundary, and write its value on every selected draw and every related CB/resource record. Do not use the `FRAME_METRICS` record's position as a draw-frame identifier. The historical stable interval had 274 FRAME_METRICS entries versus 273 shader-4577 dispatches; therefore do not assume one 4577 dispatch equals one frame.

Also record the monotonic shader-4577 dispatch sequence when it can be identified, as a secondary correlation field. Do not substitute its parity for a proven frame ID or assume a one-to-one relationship.

Each selected draw needs a monotonic global event ID and a unique draw sequence. Record an explicit **actual draw marker** tied to that sequence: `vkCmdDrawIndexed` or `vkCmdDraw`. A pipeline-bind record or an optional generic Vulkan-call logger entry is not a draw marker.

Per-draw identity must include, at minimum:

- fragment hash and all active stage hashes, especially vertex and fragment;
- raw pipeline cache key bytes and hash, Vulkan pipeline handle, pipeline-layout handle, and descriptor-set-layout identity;
- vertex-buffer addresses and index-buffer address, plus allocation/resource identity and generation where available;
- each vertex binding's offset, range, stride, and frequency;
- index format, first index, **index count**, vertex/base offset, and instance count;
- direct draw command marker and monotonic timestamp;
- GPU-thread frame anchor and scheduler/submission tick.

Do not use a guest VB/IB address alone as a mesh identity. Do not merge submeshes or distinct pipeline/layout strata just because they reuse a VB/IB pair.

## 331f corrected loop and derived fields

For each executed iteration (n = 0..3), the byte address uses (n << 4):

- A.x/y: `0x100 + 16n`;
- A.z/w: `0x108 + 16n`;
- B.x/y: `0x170 + 16n`;
- B.z: `0x178 + 16n`.

A uses all four words of its 16-byte vector. B uses three words (x/y/z) at a 16-byte slot stride; B.w is not loaded and must be marked `not_read`, not filled or packed from the next slot. Preserve the raw 224-byte CB5 capture of vectors 16–29 unchanged. Derived A/B records must retain their 16-byte slot boundaries.

Record the raw u32 bits of CB5[30].y, its float interpretation, and the derived `shader_loop_trip_count` together. The loop condition is ordered float less-than: a NaN bound runs zero iterations; for a positive bound the iteration count is `min(4, ceil(bound))`. Keep the separate index sanitisation/conversion distinct: NaN index becomes 0, then clamp to 3. Do not rename the bound `light_count` without independent semantic proof.

Run per-mesh slot-count and tuple-set/saturation analysis only on exact 331f draws, tagged by allocation-aware mesh identity. The cave target is the lit rock (reported at approximately 51 draws per frame). Keep this analysis separate from the 15-November d51 chandelier/sconce geometry comparison.

Retain the previously agreed CB1 derived annotations as well: for each of the four first-stage CB1 lane values, record membership in `{1176, 1200, 1216, 1240}`; where the shader lookup resolves the second-stage value, record membership in `{1304, 1328, 1344, 1368}`; and emit a compact per-draw number-of-slots-matched field. Preserve raw CB1 words and use `unresolved/not-derived` where the second stage is not known.

## CB1 cache/upload integrity check — CB1 only

CB1 is the buffer identified as taking the cached path. For each selected 331f draw:

1. Read the bound guest CB1 bytes `[0,32)` twice, as two separate samples, and log both raw payloads/hashes and read timestamps.
2. Capture the most recent uploaded copy of the same CB1 range from the actual buffer-cache upload path, not from a guessed host pointer or the binding-generation counter.
3. Record whether a CB1 upload occurred since the previous selected draw; include upload event/sequence, source and destination resource identity/generation, range/offset, and uploaded payload hash.
4. Record the cache-sync outcome where the underlying operation exposes one. Compare guest-read A vs guest-read B, each guest read vs the last uploaded copy, and report exact byte/hash equality.
5. Distinguish `upload_observed`, `no_upload_since_previous_draw`, `upload_not_observed`, `read_attempted_no_status_return`, and actual failure/unavailable states. Do not label a void `ReadBlock` call as a successful read merely because it was attempted.

Do not apply this extra cache/upload instrumentation to CB3/CB4/CB5/CB14/CB15. The CB1 checks must not modify the guest buffer or renderer behaviour.

## Configuration snapshot

Emit one immutable session configuration record and reference its `config_id` on every draw. Include:

- build ID and Git commit SHA;
- emulator/device/Android build and GPU driver identity;
- configured resolution setup/scale and effective resolution scale;
- for every resolved sampled image, whether the image/view is flagged as rescaled (record actual image identity and extent too);
- `use_optimized_vertex_buffers`;
- `use_asynchronous_gpu_emulation` (async GPU);
- `gpu_fence_behavior`;
- `gpu_accuracy` and the effective/current GPU Accuracy value.

The on-device run must use native 1× resolution. Do not assume the configured resolution label proves the sampled image is not rescaled; log the actual per-image rescaled flag.

## Positive control — verify the logger reads the right bytes

On candle-coloured draws, inspect the three CB5 floats at byte offsets `80`, `84`, and `88` (range `[80,92)`). Their captured values must reproduce the known candle-colour ratios, approximately `1.0 : 0.804 : 0.463`, multiplied by the active emissive multiplier.

This is a capture-integrity control, not a claim that the emissive data causes the flicker. If the expected ratios/multiplier relationship is absent on a known candle-coloured draw, flag the capture as failing its positive control: the logger may be reading the wrong stage, slot, range, or bytes. Do not interpret the rest of that dataset as valid until this is resolved.

## Rolling capture, payload de-duplication, counters, and overhead

- Maintain a rolling window of **600 GPU-thread frames before the mark**.
- When the user presses the mark button, preserve that pre-mark window and continue capturing **60 frames after the mark**. Write the mark event, event ID, frame anchor, monotonic timestamp, and wall-clock timestamp.
- Preserve every ordered draw, CB event, resource-resolution event, and mark event. Never deduplicate event records.
- Store raw payload bytes once per unique content hash (include payload size in the hash input). Every draw/CB event must still carry its own payload hash, stage, slot, resource identity/generation, bound/capture range, and timestamp.
- Emit counters for dropped/skipped draw records, CB events, payloads, resource events, and mark/window events, with explicit reasons. Zero is a valid logged count; absence of a counter is not.
- Include a quick capture-on versus capture-off timing comparison under the same warmed scene/workload. Report frame-time distribution (at least median and p95), observed frame rate, and capture throughput/drop counts. Do not claim overhead is negligible without this comparison.

## Explicit scope exclusions

This is an **observational capture build only**. Do not include:

- shader or selector overrides;
- selector pinning;
- mask neutralisation;
- thumbnails;
- image-writer tracking;
- emissive or lighting overrides;
- barrier/synchronisation probes unrelated to the requested observational fields.

Do not combine a second-stage CB1 override with this build. If a later separate test APK ever combines an override with capture, it must be default-off and must include Off and Passthrough controls that demonstrate stock-equivalent timing and payloads before any forced value is tested.

## Device test protocol

1. Install only an APK whose source commit and build ID are recorded. Warm the title/shader cache before the measurement window.
2. Set native 1× resolution. Record and verify the full configuration snapshot, including GPU Accuracy, async GPU and fence behaviour.
3. Use the same stationary camera/player position for the stable and flickering portions. Keep the chandelier and wall sconce in the same view if practical. Do not move the camera during the capture window.
4. Record stable and flickering behaviour in the **same game session**. Keep an on-screen clock visible in the video and preserve the original unedited video.
5. Press the capture mark when the visible flash occurs. The rolling buffer must retain the preceding 600 frames and the following 60.
6. If both objects cannot be seen in one stationary view, keep the same session and explicitly mark any unavoidable scene transition; do not present separate-view data as same-frame co-visibility.
7. Preserve the complete `eden_gpu.log`, the original video, build ID, settings snapshot, and capture counters. Do not send only extracted lines.

## v5 build found during this review — not the completed Build A

GitHub Actions run #172 for v5 commit `b503df5e3dc18987962a0107c4a60f310c98581f` completed successfully (run ID `47903943070`). Artifact `eden-build-a-v5-static-capture-arm64` was uploaded (23,447,091-byte ZIP; SHA-256 `a34c9a13e75a8bed7f05659fb626a32372e640a20af57d611ab3db476235beb1`). The ZIP contains `app-mainline-release.apk` (28,477,889 bytes; SHA-256 `01a2e3838684a4f2a061103426d0b9b62deda577b0b0728f009250b60c886108`).

This verifies that the v5 source compiled and an APK artifact exists. It does **not** make v5 compliant with this v6 contract. Source review found v5 still has pair-based gates, no CB2 raw-window capture, unavailable frame ID/segment fields, no required configuration snapshot, no CB1 guest/upload integrity comparison, no positive-control validation, no 600+60 mark window, no event-drop counters, and no capture-on/off timing measurement. The generic draw marker also depends on the optional Vulkan-call logger rather than being an unconditional per-target-draw marker.

Use v5 only as a compile smoke-test if desired. Do not use its logs as the complete Build A evidence dataset.

## Acceptance gate for a v6 APK

Do not call an APK the completed Build A test until the source implements all mandatory sections above, code review confirms the exact fragment-hash gates and payload scopes, CI succeeds for the v6 source commit, and the built APK artifact is downloaded and hash-verified. Installation/device testing remains a separate status from compilation. No v6 source implementation, successful v6 CI build, v6 APK, installation, or capture is claimed by this document.
