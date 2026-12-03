# Binary SPIR-V selector audit (v2.3)

This directory contains a dependency-free binary SPIR-V reader and a driver that sends the resulting **numeric-ID assembly** into the unchanged `inspect_spirv_module_v2_3.py` selector inspector.

It is intended as a fallback for the archived 28,292-byte Skyrim shader when `spirv-dis` / SPIRV-Tools is unavailable. It is not a SPIR-V validator and does not replace the Khronos tools when those are available.

## Run the archived module

Keep these files together:

- `spirv_binary_to_assembly.py`
- `inspect_spirv_binary_v2_3.py`
- `inspect_spirv_module.py` (baseline dependency)
- `inspect_spirv_module_v2_3.py` (the selected, hash-pinned selector inspector)
- `spirv.core.grammar.json`

Run from this directory, or give the full path to the script:

```sh
python inspect_spirv_binary_v2_3.py archived_28292.spv \
  --expected-size 28292 \
  --expect "0=1176,1200,1216,1240;4096=1304,1328,1344,1368" \
  --expect-variable c1 --expect-lane auto
```

Then rerun using the explicit lane number shown by the first report, for example `--expect-lane 0`. Keep the original module filename and its SHA-256 with the report. The tool records the binary hash, grammar hash, binary-reader hash, audit-driver hash, baseline-inspector hash, v2.3-inspector hash, and generated assembly hash in the provenance JSON and report.

The driver verifies the exact known SHA-256 values of the baseline and v2.3 inspectors. It refuses to run if either file was changed, replaced, or is missing.

## Outputs

For an input named `archived_28292.spv`, the output directory receives three files with a prefix containing the first 12 characters of the original binary SHA-256:

- `.spvasm` — numeric IDs preserved, equivalent to the ID naming intent of `spirv-dis --raw-id`.
- `.v2_3.audit.txt` — v2.3 selector report, including qualified expectations and all script / binary hashes.
- `.provenance.json` — machine-readable input identity, tool identities, grammar identity, decoder version and completeness status.

The baseline inspector's `ACCESS CHAINS` section only resolves literal indices. The driver labels this limitation in the report: for computed-index offsets, use the v2.3 `RANGE-AWARE SELECTOR FINDINGS` and qualified expectation results.

## Decoder safety behaviour

- The reader accepts little- and big-endian SPIR-V binaries and checks the five-word header, magic, byte alignment, ID bound, schema, version and instruction word counts.
- It uses the vendored Khronos SPIR-V core grammar (1.6) to decode instruction layouts and operand kinds. Numeric IDs are retained rather than renumbered.
- An opcode absent from the vendored grammar makes the default run fail closed. Review the grammar and update it before trusting the analysis.
- `--allow-unknown` is an exploratory mode only. Unknown instructions are retained as explicit comments, the report is marked incomplete, and qualified selector expectations are **not run**. An incomplete decode must never be treated as a PASS.
- The reader is a syntax decoder, not a validator. It does not prove module validity, control-flow validity, or shader semantics.

## Analysis limits

The v2.3 selector inspector is intentionally unchanged and hash-pinned. Its established limits still apply: unsigned interval arithmetic, no `OpSwitch` selector recognition, incomplete `OpPtrAccessChain` semantics, and no def-use trace from comparison results to texture-channel extracts. A selector PASS is structural only; it does not prove that the comparisons feed the texture channels or that the buffer is semantically a light mask.

## Tests

Run the standard-library-only synthetic tests:

```sh
python -m unittest discover -s tests -v
```

The fixtures exercise little- and big-endian decoding, numeric ID preservation, types and constants, GLSL.std.450 `UClamp`, computed-index `OpPhi`/shift chains, access chains, selector values at byte offsets 0 and 4096, the +128 relation, qualified `c1` / lane checks, `OpINotEqual` reporting, malformed input, and unknown-opcode fail-closed behaviour.

**Important:** these are synthetic regression tests. No real 28,292-byte Skyrim module has been supplied or decoded yet. The binary reader must be run on that exact artifact before any real-module conclusion is made. Do not substitute the 26,776-byte log entry or the 28,760-byte Build 3A runtime module.

## Licensing

The Python tooling in this directory is marked GPL-3.0-or-later to match the repository. `spirv.core.grammar.json` is derived from KhronosGroup/SPIRV-Headers and carries the Khronos copyright and MIT license notice in its `copyright` field.
