# Build A v6 — dual-gate, single-session capture

## Purpose and scope

Build A v6 replaces the earlier v5 static-comparison candidate. It is one Android arm64 build with two exact graphics-shader gates that operate during the same emulation session. The gates share one rasterizer-frame anchor and one on-screen MARK control.

The investigation keeps two separate findings distinct:

- The 15 November chandelier / wall-sconce comparison used the same shader pair in both scenes: vertex `23b2024b1d37cbf9`, fragment `d51dd8e22a73bdd4`. Its retained trace counts are 4,064 pair draws / 10 VB-IB address pairs for the chandelier and 1,740 / 4 for the wall sconce, with three pairs shared and seven chandelier-only. These counts do not measure the 331f four-slot structure.
- The four-trip, loop-indexed CB5 structure belongs only to the exact `a71664c0a2643d30 / 331f0de4dc79b7ba` pair. Its derived-slot and saturation analysis must be performed on 331f draws, tagged by observed guest geometry identity. The lit rock in the cave is the current 331f test target (approximately 51 draws per frame, from the supplied investigation notes).

The `23b / d51` pair and the `a716 / 331f` pair are never merged into one shader stratum. No four-slot counter is inferred from d51.

## Exact gates and per-draw capture

### Gate A — 331f family

The gate requires both exact shader hashes:

- Vertex: `a71664c0a2643d30`
- Fragment: `331f0de4dc79b7ba`

At each matching draw, capture:

- CB1: bytes 0–31 (the first 32 bytes only)
- CB3: complete bound range
- CB4: complete bound range
- CB5: complete bound range
- CB15: complete bound range
- CB2: the selected raw 32-bit handle words at byte offsets `0x20`, `0x28`, and `0x90`, where those words fit in the bound range
- Pipeline key/layout, shader hashes, draw arguments, vertex/index guest addresses and ranges, stream stride/frequency, and a guest-geometry fingerprint on each direct draw

The raw CB5 payload remains intact. In particular, the 224 bytes at offsets `0x100..0x1df` (vectors 16–29) are captured without modification. The derived logger separately interprets the corrected 16-byte vector stride:

- Iteration `n` reads A vector `16+n` from `0x100 + 16n`, retaining all four raw words (x, y, z, w).
- The same iteration reads B vector `23+n` from `0x170 + 16n`, retaining its three raw words (x, y, z).
- It does not step by four bytes between vectors.

The loop bound is read as raw 32-bit bits from CB5[30].y at byte offset `0x1e4`. The event records those bits, whether the interpreted value is NaN, and the derived iteration count. For the reported ordered-less-than loop, NaN yields zero iterations; a positive bound yields `min(4, ceil(bound))`. The derivation is emitted only under the exact 331f gate and fragment-stage CB5 binding.

### Gate B — d51 family

The gate requires both exact shader hashes:

- Vertex: `23b2024b1d37cbf9`
- Fragment: `d51dd8e22a73bdd4`

At each matching draw, capture:

- CB5: complete bound range
- CB14: complete runtime-bound range
- CB2: the same selected raw 32-bit handle words at byte offsets `0x20`, `0x28`, and `0x90`, where those words fit in the bound range
- The same pipeline key/layout, shader hashes, draw arguments, vertex/index guest addresses and ranges, stream stride/frequency, and guest-geometry fingerprint used for the 331f gate

No 331f loop bound, iteration count, or four-slot saturation metric is attached to d51. The d51 static module audit found no loop merge and no CB5[30].y loop counter; it must be analysed from its own CB5/CB14 and resource-descriptor data.

## Common frame anchor and MARK control

The rasterizer increments a shared `frame_id` at its `TickFrame` boundary. Direct draw, constant-buffer, descriptor/resource and mark events include that identifier. This is an emulator rasterizer frame counter; do not silently relabel it as display-vsync or a measured FPS counter.

When GPU logging is active, the Android input overlay displays a MARK control in the top-right corner. Press and release it to emit a `[SkyrimMark]` event containing:

- monotonically increasing `mark_id`
- current `frame_id`
- most recently logged `draw_seq`

The mark is flushed immediately. It is not mapped to a game/controller button. The button only writes a marker; it does not automatically label the scene. Keep a short external run sheet or video annotation that records which scene/event each mark denotes.

Each draw event remains present. Only repeated raw CB byte payloads are deduplicated by payload identity/hash; every per-draw CB reference is retained.

## Mesh identity and limits

The direct-draw `mesh_key` is a deterministic fingerprint of observed guest VB/IB addresses, register ranges, stream strides/frequencies, and draw parameters. It is a useful per-draw geometry grouping key, not a decoded NIF mesh name and not a host allocation-generation identifier. Map the resulting groups to named meshes using the existing Skyrim asset/data-rip audit and the marked scene/video.

Indirect draws receive a command-level event with indirect argument metadata and an `indirect_argument_stream` label. This first v6 implementation does not expand one indirect command into each individual guest subdraw or assign a separately decoded NIF identity to each one. Do not treat the command-level record as equivalent to per-mesh direct-draw records.

A buffer-binding `generation` is an emulator-side serial incremented when a guest uniform-buffer slot is bound or disabled. It is not a GPU upload ID or a proof of visibility. The guest-memory `ReadBlock` API has no success return; `read=attempted` means a read was issued, not that an independent read-validation check passed. A selected constant-buffer range above the capture safety limit (8 MiB) is marked skipped rather than partially truncated.

## Single-session test protocol

1. Build and install the v6 arm64 APK. Keep Maxwell Issue Tracking / GPU logging enabled. Record the exact APK/build version, Honor 400 Pro / GPU driver, GPU Accuracy and render scale.
2. Use native 1× render scale. Disable selector overrides, shader overrides, emissive overrides, and experimental barrier probes. This is an observational build, not a rendering intervention.
3. Start one continuous Skyrim session and warm the relevant shader cache before the marked windows. Do not split the shader families into separate APKs or separate test builds.
4. Use MARK immediately before and after each stationary scene window. In the companion run sheet/video, identify which mark begins/ends: the chandelier window, the wall-sconce window, and the cave lit-rock window. Mark any movement/transition separately so it is not misclassified as stationary evidence.
5. The chandelier and wall-sconce windows exercise the 23b/d51 gate. The cave lit-rock window exercises the a716/331f gate. Both gates remain enabled for the whole session, so any other occurrences are also retained.
6. Preserve the complete `eden_gpu.log` and the continuous source video. Do not export only selected lines. The analysis joins `frame_id` + `draw_seq` across draw, CB, descriptor/resource and mark records, then groups by exact shader family, pipeline key/layout and guest-geometry fingerprint.
7. For 331f, compare the loop-derived raw A/B tuples and per-mesh draw counts/light-handle sets across the cave lit-rock mesh and any other tagged geometry. For d51, compare CB5, bound CB14 and resource/handle records between the chandelier-only and shared geometry groups, without applying the 331f slot count.
8. Keep the 15-November trace counts as prior evidence and validate provisional scene anchors against their original video before treating the historical timing windows as exact.

## Status

The v6 changes are committed to the investigation branch `skyrim-build-a-v6-dual-gate-capture`. The Android workflow is configured for this branch and names the artifact `eden-build-a-v6-dual-gate-capture-arm64`. No v6 APK has yet been built, no installation has been performed, and no new capture has been run. The workflow must complete successfully before any test result can be claimed.
