# Build A v5 static-comparison capture — implementation notes

## Purpose

This branch adds an observational capture for the already-confirmed 15-November shared shader pair:

- Vertex: `23b2024b1d37cbf9`
- Fragment: `d51dd8e22a73bdd4`

It also retains the separate legacy `a71664c0a2643d30 / 331f0de4dc79b7ba` and `a71664c0a2643d30 / 58484bdeb060359c` trace paths. Those are separate shader strata. No four-trip/CB5[30].y metric is applied to `d51`.

## New log events

- `[SkyrimDraw]`: one record per actual direct draw emitted by the rasterizer, with a monotonic draw sequence, shader hashes, raw graphics-pipeline cache-key bytes and hash, Vulkan pipeline/layout/descriptor-layout handles, descriptor-buffer mode/generation/offset/chunk, topology, draw parameters, and guest VB/IB addresses and ranges. Vertex stream stride and frequency are retained.
- `[SkyrimCBDraw]`: one event for each captured bound CB slot on each target draw. Captured slots are CB1, CB3, CB4, CB5, CB14 and CB15, for every graphics stage slot tracked by the rasterizer. CB1 captures its first 32 bytes; the other selected slots capture the full bound range.
- `[SkyrimCBPayload]`: unique raw byte payload records, referenced by the `payload_id` in every per-draw CB event. Payload storage is deduplicated by stage, slot, guest address, bound/capture range, binding generation and content hash. Draw and CB bind events are never deduplicated.
- `[SkyrimGraphicsResource]`: descriptor-source and resolved image/view/resource identity records now include `draw_seq` and are emitted for every target draw rather than only when a descriptor signature changes.

## Important limits of this first implementation

The per-buffer `binding_generation` is an emulator-side serial incremented when the guest binds or disables a constant-buffer slot. It is **not** a GPU allocation-generation counter, an upload ID, or proof of upload visibility. The capture does not yet include a joined CB1 upload-source timeline, frame ID, camera state, render-scale metadata, or explicit test-segment marker; those are marked unavailable/unmarked in the draw record and must be supplied by the test notes/video.

Vertex records include guest address, register limit/range, stride and frequency. The code does not yet retain a separately verified host allocation generation for each VB/IB; do not treat guest addresses as allocation IDs. Draw parameters and topology are logged so submesh/range differences are not collapsed into a bare address pair.

The selected CB set preserves the v5 base payloads and adds full CB14. CB2 descriptor words are not blindly sampled: the existing shader-derived graphics-resource trace records descriptor source CB slot/offset/guest handle and the resolved image/view identity when that descriptor is actually consumed. A new capture still needs offline verification that the `fs_tex2_20` mapping is represented as expected for the active d51 layout.

Reads use the guest-memory `ReadBlock` API, which has no success return. `read=attempted` means a read was issued; it is not an independent validity check. Payloads larger than 1 MiB are marked skipped rather than partially truncated.

## Test protocol

1. Install the arm64 APK artifact from the `Build A v5 Static Comparison APK` workflow. Keep Maxwell Issue Tracking / GPU logging enabled.
2. Disable experimental selector overrides, shader overrides, emissive overrides and barrier probes. Record the exact emulator build, GPU driver, GPU Accuracy and render scale.
3. Warm the shader cache, then capture a stationary chandelier at native 1×. Keep the camera and player still; mark the video/log start and end.
4. Capture a stationary wall sconce at the same native 1× settings. Use the same camera/movement discipline and mark the video/log interval. A visible flash is not required.
5. Keep any movement between the two captures as a separately marked interval. Do not mix it into either static segment.
6. Preserve the original video and complete `eden_gpu.log`; do not extract only selected lines. The analysis must join each `SkyrimDraw.draw_seq` to its CB and graphics-resource events and group by shader pair, pipeline key/layout and full draw range.
7. Run the native 1× no-override baseline separately before any selector intervention.

## Interpretation constraints

This is instrumentation, not a rendering fix. It does not change shader inputs, descriptors, synchronization, lighting or composition. A changed CB payload is a per-draw data observation, not proof that its fields represent lights. The `331f` loop analysis remains restricted to exact fragment hash `331f0de4dc79b7ba`. Stable inputs during a future visible flash would move the investigation downstream; changing inputs in chandelier-only geometry while the sconce remains stable would support, but not prove, a per-geometry data-selection explanation.
