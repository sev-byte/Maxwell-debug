#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 OpenAI
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the v2.3 selector audit directly on a binary SPIR-V module.

This wrapper uses the adjacent pure-Python SPIR-V binary reader, then feeds its
numeric-ID assembly to the unchanged v2.3 selector inspector. It records hashes
for the original binary, reader, grammar, baseline inspector, v2.3 inspector and
generated assembly in the audit/provenance outputs.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import sys
from pathlib import Path
from types import ModuleType
from typing import Any

from spirv_binary_to_assembly import (
    READER_VERSION,
    Grammar,
    SpirvDecodeError,
    sha256_file,
    BinaryDisassembler,
)

EXPECTED_V2_3_SHA256 = "af707d76f0fad50b46ba40157a44ff4c2e11b47c9cf4a713a84458257ef9fed1"
EXPECTED_BASELINE_SHA256 = "2f819711b86f566d4d79c6c347a93b5d99832e14386a0f4c4b9fbf4c880cbe14"


def load_module_from_path(path: Path, module_name: str) -> ModuleType:
    spec = importlib.util.spec_from_file_location(module_name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot import inspector module: {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    spec.loader.exec_module(module)
    return module


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path, help="original binary SPIR-V module (.spv)")
    parser.add_argument("--out-dir", type=Path, default=None, help="output directory (default: beside module)")
    parser.add_argument("--expected-size", type=int, default=None, help="optional exact original-binary byte-size assertion")
    parser.add_argument("--expect", type=str, default=None, help='e.g. "0=1176,1200,1216,1240;4096=1304,1328,1344,1368"')
    parser.add_argument("--expect-variable", type=str, default=None, help="source buffer name/ID required for a qualified PASS")
    parser.add_argument("--expect-lane", type=str, default=None, help="explicit lane, auto, or scalar")
    parser.add_argument("--grammar", type=Path, default=Path(__file__).with_name("spirv.core.grammar.json"))
    parser.add_argument("--allow-unknown", action="store_true", help="produce a partial report if a binary opcode is absent from the grammar; disables expectation PASS")
    args = parser.parse_args(argv)

    if args.expect and (not args.expect_variable or args.expect_lane is None):
        parser.error("--expect requires both --expect-variable and --expect-lane")
    if not args.module.is_file():
        print(f"error: input module not found: {args.module}", file=sys.stderr)
        return 2

    folder = Path(__file__).resolve().parent
    baseline_path = folder / "inspect_spirv_module.py"
    v2_3_path = folder / "inspect_spirv_module_v2_3.py"
    reader_path = Path(__file__).resolve().with_name("spirv_binary_to_assembly.py")
    wrapper_path = Path(__file__).resolve()

    try:
        raw = args.module.read_bytes()
        if args.expected_size is not None and len(raw) != args.expected_size:
            raise SpirvDecodeError(
                f"size mismatch: expected {args.expected_size}, got {len(raw)}; refusing to conflate shader artifacts"
            )

        for required in (baseline_path, v2_3_path, reader_path, args.grammar):
            if not required.is_file():
                raise SpirvDecodeError(f"required audit component is missing: {required}")

        baseline_sha = sha256_file(baseline_path)
        inspector_sha = sha256_file(v2_3_path)
        reader_sha = sha256_file(reader_path)
        wrapper_sha = sha256_file(wrapper_path)
        if baseline_sha != EXPECTED_BASELINE_SHA256:
            raise SpirvDecodeError(
                f"baseline inspector hash mismatch: expected {EXPECTED_BASELINE_SHA256}, got {baseline_sha}"
            )
        if inspector_sha != EXPECTED_V2_3_SHA256:
            raise SpirvDecodeError(
                f"v2.3 inspector hash mismatch: expected {EXPECTED_V2_3_SHA256}, got {inspector_sha}"
            )

        grammar = Grammar(args.grammar)
        decoder = BinaryDisassembler(raw, grammar, allow_unknown=args.allow_unknown)
        assembly, decode = decoder.disassemble()
        binary_sha = sha256_bytes(raw)
        assembly_sha = sha256_bytes(assembly.encode("utf-8"))

        # Importing v2.3 (which imports the adjacent baseline by its original
        # module name) preserves its analysis implementation unchanged.
        sys.path.insert(0, str(folder))
        inspector = load_module_from_path(v2_3_path, "inspect_spirv_module_v2_3")
        module = inspector.Module2(assembly)
        disassembler_label = (
            f"pure-Python binary reader {READER_VERSION} (Khronos grammar; numeric IDs preserved)"
        )
        audit_text = module.report(args.module, raw, disassembler_label)
        audit_text += (
            "\nNOTE ON ACCESS-CHAIN OUTPUT\n"
            "The baseline report's ACCESS CHAINS section only resolves literal indices. "
            "A line there saying byte offset unresolved is not the v2.3 range-aware result. "
            "Use the RANGE-AWARE SELECTOR FINDINGS and its qualified expectations below "
            "for computed-index byte offsets.\n"
        )
        if decode["complete"]:
            audit_text += module.selector_report(
                inspector.parse_expect(args.expect) if args.expect else None,
                expect_variable=args.expect_variable,
                expect_lane=args.expect_lane,
            )
        else:
            audit_text += module.selector_report()
            audit_text += (
                "\nQUALIFIED EXPECTATION CHECKS\n"
                "NOT RUN: binary decode is partial because unsupported opcodes were present.\n"
                "Do not interpret any observed selector groups as a complete audit.\n"
            )

        provenance: dict[str, Any] = {
            "input_file": args.module.name,
            "input_bytes": len(raw),
            "input_sha256": binary_sha,
            "binary_reader": reader_path.name,
            "binary_reader_version": READER_VERSION,
            "binary_reader_sha256": reader_sha,
            "audit_driver": wrapper_path.name,
            "audit_driver_sha256": wrapper_sha,
            "grammar_file": args.grammar.name,
            "grammar_sha256": grammar.sha256,
            "baseline_inspector": baseline_path.name,
            "baseline_inspector_sha256": baseline_sha,
            "selector_inspector": v2_3_path.name,
            "selector_inspector_sha256": inspector_sha,
            "assembly_sha256": assembly_sha,
            **decode,
            "expectation_pass_permitted": bool(decode["complete"]),
        }
        audit_text += "\nBINARY / SCRIPT PROVENANCE\n"
        audit_text += f"Original binary: {args.module.name} ({len(raw)} bytes)\n"
        audit_text += f"Original binary SHA-256: {binary_sha}\n"
        audit_text += f"Binary reader: {reader_path.name} {READER_VERSION}\n"
        audit_text += f"Binary reader SHA-256: {reader_sha}\n"
        audit_text += f"Audit driver SHA-256: {wrapper_sha}\n"
        audit_text += f"Grammar: {args.grammar.name}\n"
        audit_text += f"Grammar SHA-256: {grammar.sha256}\n"
        audit_text += f"Baseline inspector SHA-256: {baseline_sha}\n"
        audit_text += f"v2.3 selector inspector SHA-256: {inspector_sha}\n"
        audit_text += f"Generated assembly SHA-256: {assembly_sha}\n"
        audit_text += f"Decode complete: {'YES' if decode['complete'] else 'NO'}\n"

        out_dir = args.out_dir or args.module.parent
        out_dir.mkdir(parents=True, exist_ok=True)
        prefix = f"{args.module.stem}.{binary_sha[:12]}"
        assembly_path = out_dir / f"{prefix}.spvasm"
        report_path = out_dir / f"{prefix}.v2_3.audit.txt"
        provenance_path = out_dir / f"{prefix}.provenance.json"
        assembly_path.write_text(assembly, encoding="utf-8")
        report_path.write_text(audit_text, encoding="utf-8")
        provenance_path.write_text(json.dumps(provenance, indent=2) + "\n", encoding="utf-8")

        print(audit_text)
        print("WROTE:")
        print(f"  {assembly_path}")
        print(f"  {report_path}")
        print(f"  {provenance_path}")
        return 0
    except (OSError, RuntimeError, SpirvDecodeError, UnicodeError, json.JSONDecodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
