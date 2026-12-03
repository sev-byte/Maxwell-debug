#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 OpenAI
# SPDX-License-Identifier: GPL-3.0-or-later
"""Decode a SPIR-V binary into numeric-ID assembly using the vendored Khronos grammar.

This is a small, dependency-free SPIR-V binary reader/disassembler intended to feed
inspect_spirv_module_v2_3.py. It is not a SPIR-V validator. Unsupported opcodes are
reported and, by default, make the conversion fail rather than silently produce an
incomplete disassembly.

The adjacent spirv.core.grammar.json is derived from KhronosGroup/SPIRV-Headers and
is distributed under the MIT license; see that file's copyright field.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Any

READER_VERSION = "1.0.0"
SPIRV_MAGIC = 0x07230203
DEFAULT_GRAMMAR = Path(__file__).with_name("spirv.core.grammar.json")

# GLSL.std.450 instruction numbers. Other extended instruction sets are retained
# numerically; they are not guessed or mapped to GLSL names.
GLSL_STD_450 = {
    1: "Round", 2: "RoundEven", 3: "Trunc", 4: "FAbs", 5: "SAbs",
    6: "FSign", 7: "SSign", 8: "Floor", 9: "Ceil", 10: "Fract",
    11: "Radians", 12: "Degrees", 13: "Sin", 14: "Cos", 15: "Tan",
    16: "Asin", 17: "Acos", 18: "Atan", 19: "Sinh", 20: "Cosh",
    21: "Tanh", 22: "Asinh", 23: "Acosh", 24: "Atanh", 25: "Atan2",
    26: "Pow", 27: "Exp", 28: "Log", 29: "Exp2", 30: "Log2",
    31: "Sqrt", 32: "InverseSqrt", 33: "Determinant", 34: "MatrixInverse",
    35: "Modf", 36: "ModfStruct", 37: "FMin", 38: "UMin", 39: "SMin",
    40: "FMax", 41: "UMax", 42: "SMax", 43: "FClamp", 44: "UClamp",
    45: "SClamp", 46: "FMix", 47: "IMix", 48: "Step", 49: "SmoothStep",
    50: "Fma", 51: "Frexp", 52: "FrexpStruct", 53: "Ldexp",
    54: "PackSnorm4x8", 55: "PackUnorm4x8", 56: "PackSnorm2x16",
    57: "PackUnorm2x16", 58: "PackHalf2x16", 59: "PackDouble2x32",
    60: "UnpackSnorm2x16", 61: "UnpackUnorm2x16", 62: "UnpackHalf2x16",
    63: "UnpackSnorm4x8", 64: "UnpackUnorm4x8", 65: "UnpackDouble2x32",
    66: "Length", 67: "Distance", 68: "Cross", 69: "Normalize",
    70: "FaceForward", 71: "Reflect", 72: "Refract", 73: "FindILsb",
    74: "FindSMsb", 75: "FindUMsb", 76: "InterpolateAtCentroid",
    77: "InterpolateAtSample", 78: "InterpolateAtOffset", 79: "NMin",
    80: "NMax", 81: "NClamp",
}


class SpirvDecodeError(ValueError):
    """Malformed or unsupported SPIR-V input."""


@dataclass(frozen=True)
class Header:
    endian: str
    version_word: int
    generator: int
    bound: int
    schema: int

    @property
    def version(self) -> str:
        major = (self.version_word >> 16) & 0xFF
        minor = (self.version_word >> 8) & 0xFF
        patch = self.version_word & 0xFF
        return f"{major}.{minor}.{patch}"


class Grammar:
    def __init__(self, path: Path = DEFAULT_GRAMMAR):
        if not path.is_file():
            raise SpirvDecodeError(f"SPIR-V grammar file not found: {path}")
        try:
            self.raw = path.read_bytes()
            self.data = json.loads(self.raw.decode("utf-8"))
        except (OSError, UnicodeError, json.JSONDecodeError) as exc:
            raise SpirvDecodeError(f"cannot load SPIR-V grammar {path}: {exc}") from exc
        self.path = path
        self.sha256 = hashlib.sha256(self.raw).hexdigest()
        self.major_version = int(self.data.get("major_version", 0))
        self.minor_version = int(self.data.get("minor_version", 0))
        self.instructions = {
            int(item["opcode"]): item for item in self.data.get("instructions", [])
        }
        self.opcodes_by_name = {
            item["opname"]: int(item["opcode"])
            for item in self.data.get("instructions", [])
        }
        self.kinds = {item["kind"]: item for item in self.data.get("operand_kinds", [])}
        if not self.instructions or not self.kinds:
            raise SpirvDecodeError(f"grammar file has no usable instruction/operand tables: {path}")

    @staticmethod
    def _value(value: Any) -> int:
        if isinstance(value, int):
            return value
        if isinstance(value, str):
            return int(value, 0)
        raise SpirvDecodeError(f"invalid grammar enumerant value: {value!r}")

    def enumerant(self, kind: str, value: int) -> dict[str, Any] | None:
        spec = self.kinds.get(kind, {})
        for item in spec.get("enumerants", []):
            try:
                if self._value(item["value"]) == value:
                    return item
            except (KeyError, ValueError):
                continue
        return None


class BinaryDisassembler:
    def __init__(self, data: bytes, grammar: Grammar, allow_unknown: bool = False):
        self.data = data
        self.grammar = grammar
        self.allow_unknown = allow_unknown
        self.header, self.words = self._read_words(data)
        major = (self.header.version_word >> 16) & 0xFF
        minor = (self.header.version_word >> 8) & 0xFF
        if major != grammar.major_version or minor > grammar.minor_version:
            raise SpirvDecodeError(
                f"SPIR-V version {major}.{minor} is newer than the vendored grammar "
                f"{grammar.major_version}.{grammar.minor_version}"
            )
        self.type_info: dict[int, tuple[str, int, bool]] = {}
        self.ext_inst_imports: dict[int, str] = {}
        self.unknown_opcodes: Counter[int] = Counter()
        self.instruction_count = 0
        self.lines: list[str] = []

    @staticmethod
    def _read_words(data: bytes) -> tuple[Header, list[int]]:
        if len(data) < 20:
            raise SpirvDecodeError(f"SPIR-V binary is only {len(data)} bytes; header needs 20")
        if len(data) % 4:
            raise SpirvDecodeError(f"SPIR-V binary size {len(data)} is not a multiple of 4 bytes")
        magic_le = struct.unpack_from("<I", data, 0)[0]
        if magic_le == SPIRV_MAGIC:
            endian = "<"
        elif magic_le == 0x03022307:
            endian = ">"
        else:
            raise SpirvDecodeError(
                f"invalid SPIR-V magic 0x{magic_le:08x}; refusing to parse a non-SPIR-V blob"
            )
        all_words = list(struct.unpack(endian + f"{len(data) // 4}I", data))
        header = Header(endian, all_words[1], all_words[2], all_words[3], all_words[4])
        if header.bound == 0:
            raise SpirvDecodeError("SPIR-V ID bound is zero")
        if header.schema != 0:
            raise SpirvDecodeError(f"unsupported non-zero SPIR-V schema value: {header.schema}")
        major = (header.version_word >> 16) & 0xFF
        minor = (header.version_word >> 8) & 0xFF
        if major == 0:
            raise SpirvDecodeError(f"invalid SPIR-V major version: {major}")
        return header, all_words[5:]

    def _type_width(self, type_id: int) -> tuple[str, int, bool]:
        info = self.type_info.get(type_id)
        if not info:
            raise SpirvDecodeError(
                f"context-dependent literal uses type %{type_id} before a supported OpTypeInt/OpTypeFloat"
            )
        return info

    def _literal_context_number(self, type_id: int, words: list[int], pos: int) -> tuple[str, int, int]:
        scalar_kind, width, signed = self._type_width(type_id)
        if width <= 0 or width > 128:
            raise SpirvDecodeError(f"unsupported context-dependent scalar width: {width}")
        nwords = max(1, (width + 31) // 32)
        if pos + nwords > len(words):
            raise SpirvDecodeError("truncated context-dependent literal")
        # SPIR-V stores the least-significant 32-bit word first, regardless of
        # the file's byte order. Byte order only affects each 32-bit word.
        value = 0
        for i in range(nwords):
            value |= words[pos + i] << (32 * i)
        mask = (1 << width) - 1
        value &= mask
        if scalar_kind == "float" and width == 16:
            # The downstream v2.3 parser handles decimal half-float literals,
            # but its baseline hex-bit parser only knows 32/64-bit floats.
            half_value = struct.unpack("<e", struct.pack("<H", value & 0xFFFF))[0]
            return repr(float(half_value)), pos + nwords, value
        digits = max(8, (width + 3) // 4)
        return f"0x{value:0{digits}x}", pos + nwords, value

    def _decode_string(self, words: list[int], pos: int) -> tuple[str, int, str]:
        out = bytearray()
        cursor = pos
        found_nul = False
        while cursor < len(words):
            chunk = struct.pack(self.header.endian + "I", words[cursor])
            cursor += 1
            nul = chunk.find(b"\0")
            if nul >= 0:
                out.extend(chunk[:nul])
                found_nul = True
                break
            out.extend(chunk)
        if not found_nul:
            raise SpirvDecodeError("unterminated LiteralString operand")
        value = out.decode("utf-8", errors="replace")
        return json.dumps(value, ensure_ascii=False), cursor, value

    @staticmethod
    def _min_words_for_kind(grammar: Grammar, kind: str) -> int:
        spec = grammar.kinds.get(kind)
        if not spec:
            return 1
        category = spec.get("category")
        if category in ("Id", "Literal", "ValueEnum", "BitEnum"):
            if kind == "LiteralContextDependentNumber":
                return 1
            return 1
        if category == "Composite":
            return sum(BinaryDisassembler._min_words_for_kind(grammar, base) for base in spec.get("bases", []))
        return 1

    def _decode_kind(
        self,
        kind: str,
        words: list[int],
        pos: int,
        context: dict[str, Any],
        label: str | None = None,
    ) -> tuple[list[str], int, Any]:
        kind_spec = self.grammar.kinds.get(kind)
        if not kind_spec:
            raise SpirvDecodeError(f"operand kind {kind!r} is absent from grammar")
        category = kind_spec.get("category")

        if category == "Id":
            if pos >= len(words):
                raise SpirvDecodeError(f"truncated {kind} operand")
            value = words[pos]
            if value == 0 or value >= self.header.bound:
                raise SpirvDecodeError(f"invalid ID %{value} for bound {self.header.bound}")
            if kind == "IdResultType":
                context["result_type"] = value
            elif kind == "IdResult":
                context["result_id"] = value
                return [], pos + 1, value
            elif context.get("opname") == "OpExtInst" and label == "Set":
                context["ext_set"] = self.ext_inst_imports.get(value)
            return [f"%{value}"], pos + 1, value

        if category == "Literal":
            if kind == "LiteralString":
                token, nxt, value = self._decode_string(words, pos)
                return [token], nxt, value
            if pos >= len(words):
                raise SpirvDecodeError(f"truncated {kind} operand")
            value = words[pos]
            if kind == "LiteralContextDependentNumber":
                type_id = context.get("result_type")
                if type_id is None:
                    raise SpirvDecodeError("LiteralContextDependentNumber has no preceding result type")
                token, nxt, raw_value = self._literal_context_number(type_id, words, pos)
                return [token], nxt, raw_value
            if kind == "LiteralFloat":
                # Preserve raw IEEE-754 bits so a downstream disassembler/parser can
                # interpret the value using the declared type without decimal drift.
                return [f"0x{value:08x}"], pos + 1, value
            if kind == "LiteralExtInstInteger":
                ext_set = context.get("ext_set")
                if ext_set == "GLSL.std.450":
                    token = GLSL_STD_450.get(value, str(value))
                else:
                    token = str(value)
                return [token], pos + 1, value
            if kind == "LiteralSpecConstantOpInteger":
                token = self.grammar.instructions.get(value, {}).get("opname", str(value))
                return [token], pos + 1, value
            return [str(value)], pos + 1, value

        if category == "Composite":
            tokens: list[str] = []
            values: list[Any] = []
            cursor = pos
            for base in kind_spec.get("bases", []):
                sub_tokens, cursor, sub_value = self._decode_kind(base, words, cursor, context)
                tokens.extend(sub_tokens)
                values.append(sub_value)
            return tokens, cursor, values

        if category in ("ValueEnum", "BitEnum"):
            if pos >= len(words):
                raise SpirvDecodeError(f"truncated enum {kind}")
            value = words[pos]
            cursor = pos + 1
            enumerants = kind_spec.get("enumerants", [])
            selected: list[dict[str, Any]] = []
            if category == "ValueEnum":
                enum_item = self.grammar.enumerant(kind, value)
                if enum_item:
                    selected.append(enum_item)
                else:
                    return [str(value)], cursor, value
            else:
                if value == 0:
                    zero = next((e for e in enumerants if Grammar._value(e.get("value", 1)) == 0), None)
                    return ([zero["enumerant"]] if zero else ["None"], cursor, value)
                remaining = value
                for enum_item in sorted(
                    enumerants,
                    key=lambda e: Grammar._value(e.get("value", 0)),
                ):
                    enum_value = Grammar._value(enum_item.get("value", 0))
                    if enum_value and (remaining & enum_value) == enum_value:
                        selected.append(enum_item)
                        remaining &= ~enum_value
                if remaining:
                    selected.append({"enumerant": f"0x{remaining:x}", "parameters": []})

            tokens: list[str] = []
            for enum_item in selected:
                tokens.append(enum_item["enumerant"])
                for parameter in (enum_item.get("parameters") or []):
                    parameter_tokens, cursor, _ = self._decode_kind(
                        parameter["kind"], words, cursor, context, parameter.get("name")
                    )
                    tokens.extend(parameter_tokens)
            return tokens, cursor, value

        raise SpirvDecodeError(f"unsupported operand category {category!r} for {kind}")

    def _decode_instruction(self, opcode: int, opname: str, operands: list[int]) -> tuple[str, int | None, dict[str, Any]]:
        instruction = self.grammar.instructions[opcode]
        specs = list(instruction.get("operands", []))
        if opname == "OpSpecConstantOp":
            if len(operands) < 3:
                raise SpirvDecodeError("truncated OpSpecConstantOp")
            nested_opcode = operands[2]
            nested = self.grammar.instructions.get(nested_opcode)
            if nested is None:
                raise SpirvDecodeError(
                    f"OpSpecConstantOp references opcode {nested_opcode} absent from grammar"
                )
            # The embedded operation contributes its operands after the nested
            # instruction's result type and result ID.
            specs.extend(nested.get("operands", [])[2:])
        context: dict[str, Any] = {"opname": opname}
        tokens: list[str] = []
        cursor = 0

        def parse_from(
            spec_index: int, word_pos: int, ctx: dict[str, Any]
        ) -> tuple[list[tuple[str, Any]], int, dict[str, Any]] | None:
            if spec_index == len(specs):
                return ([], word_pos, ctx) if word_pos == len(operands) else None
            spec = specs[spec_index]
            kind = spec["kind"]
            quantifier = spec.get("quantifier")
            label = spec.get("name")
            rest_min = sum(
                0 if s.get("quantifier") in ("?", "*") else self._min_words_for_kind(self.grammar, s["kind"])
                for s in specs[spec_index + 1 :]
            )

            if quantifier == "?":
                # Prefer consuming the optional operand only when enough words
                # remain for all following required operands. Parse on a copied
                # context so a failed alternative cannot leak ID/type state.
                if word_pos + rest_min < len(operands):
                    trial_context = dict(ctx)
                    try:
                        sub_tokens, next_pos, sub_value = self._decode_kind(
                            kind, operands, word_pos, trial_context, label
                        )
                        tail = parse_from(spec_index + 1, next_pos, trial_context)
                        if tail is not None:
                            return ([(" ".join(sub_tokens), sub_value)] + tail[0], tail[1], tail[2])
                    except SpirvDecodeError:
                        pass
                return parse_from(spec_index + 1, word_pos, dict(ctx))

            if quantifier in ("*", "+"):
                min_count = 1 if quantifier == "+" else 0
                cursor_local = word_pos
                repeated: list[tuple[str, Any]] = []
                repeat_context = dict(ctx)
                count = 0
                while True:
                    if count >= min_count and cursor_local + rest_min <= len(operands):
                        tail = parse_from(spec_index + 1, cursor_local, dict(repeat_context))
                        if tail is not None:
                            return (repeated + tail[0], tail[1], tail[2])
                    if cursor_local + rest_min >= len(operands):
                        break
                    try:
                        sub_tokens, next_pos, sub_value = self._decode_kind(
                            kind, operands, cursor_local, repeat_context, label
                        )
                    except SpirvDecodeError:
                        break
                    if next_pos <= cursor_local:
                        break
                    repeated.append((" ".join(sub_tokens), sub_value))
                    cursor_local = next_pos
                    count += 1
                return None

            next_context = dict(ctx)
            sub_tokens, next_pos, sub_value = self._decode_kind(
                kind, operands, word_pos, next_context, label
            )
            tail = parse_from(spec_index + 1, next_pos, next_context)
            if tail is None:
                return None
            return ([(" ".join(sub_tokens), sub_value)] + tail[0], tail[1], tail[2])

        parsed = parse_from(0, 0, context)
        if parsed is None or parsed[1] != len(operands):
            raise SpirvDecodeError(
                f"could not decode operands for {opname} (opcode {opcode}); "
                f"consumed {parsed[1] if parsed else 'unknown'} of {len(operands)} words"
            )
        parsed_operands = parsed[0]
        context = parsed[2]
        result_id = context.get("result_id")
        result_type = context.get("result_type")
        tokens = [token for token, _ in parsed_operands if token]

        # Keep the decoder's metadata synchronized with declarations and imports.
        if opname == "OpTypeInt" and result_id is not None and len(parsed_operands) >= 3:
            width = int(parsed_operands[1][1])
            signed = bool(int(parsed_operands[2][1]))
            self.type_info[result_id] = ("int", width, signed)
        elif opname == "OpTypeFloat" and result_id is not None and len(parsed_operands) >= 2:
            width = int(parsed_operands[1][1])
            self.type_info[result_id] = ("float", width, False)
        elif opname == "OpExtInstImport" and result_id is not None and parsed_operands:
            import_name = parsed_operands[-1][1]
            if isinstance(import_name, str):
                self.ext_inst_imports[result_id] = import_name

        lhs = f"%{result_id} = " if result_id is not None else ""
        suffix = (" " + " ".join(tokens)) if tokens else ""
        return f"{lhs}{opname}{suffix}", result_id, context

    def disassemble(self) -> tuple[str, dict[str, Any]]:
        version = self.header.version
        lines = [
            f"; SPIR-V version {version}",
            f"; Generator: {self.header.generator}",
            f"; Bound: {self.header.bound}",
            f"; Schema: {self.header.schema}",
            "; Numeric IDs preserved (equivalent to spirv-dis --raw-id)",
        ]
        cursor = 0
        while cursor < len(self.words):
            first = self.words[cursor]
            word_count = first >> 16
            opcode = first & 0xFFFF
            if word_count == 0:
                raise SpirvDecodeError(f"instruction at word {cursor + 5} has word-count zero")
            end = cursor + word_count
            if end > len(self.words):
                raise SpirvDecodeError(
                    f"instruction at word {cursor + 5} declares {word_count} words beyond module end"
                )
            op_words = self.words[cursor + 1 : end]
            spec = self.grammar.instructions.get(opcode)
            if spec is None:
                self.unknown_opcodes[opcode] += 1
                lines.append(
                    f"; UNSUPPORTED opcode={opcode} word_count={word_count} raw="
                    + ",".join(f"0x{x:08x}" for x in op_words)
                )
            else:
                line, _, _ = self._decode_instruction(opcode, spec["opname"], op_words)
                lines.append(line)
            self.instruction_count += 1
            cursor = end

        if cursor != len(self.words):
            raise SpirvDecodeError("internal decoder error: instruction cursor did not end at module boundary")
        unknown_summary = {str(k): v for k, v in sorted(self.unknown_opcodes.items())}
        report = {
            "reader_version": READER_VERSION,
            "spirv_version": version,
            "generator": self.header.generator,
            "id_bound": self.header.bound,
            "schema": self.header.schema,
            "instruction_count": self.instruction_count,
            "unknown_opcode_counts": unknown_summary,
            "complete": not bool(self.unknown_opcodes),
            "grammar_sha256": self.grammar.sha256,
        }
        if self.unknown_opcodes and not self.allow_unknown:
            details = ", ".join(f"{op} ({count}x)" for op, count in sorted(self.unknown_opcodes.items()))
            raise SpirvDecodeError(
                "module contains opcodes absent from the vendored grammar: " + details +
                ". No assembly was emitted. Review/update the Khronos grammar before auditing this module."
            )
        return "\n".join(lines) + "\n", report


def disassemble_binary(data: bytes, grammar_path: Path = DEFAULT_GRAMMAR, allow_unknown: bool = False) -> tuple[str, dict[str, Any]]:
    grammar = Grammar(grammar_path)
    return BinaryDisassembler(data, grammar, allow_unknown=allow_unknown).disassemble()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path, help="input binary SPIR-V module (.spv)")
    parser.add_argument("--out-dir", type=Path, default=None, help="output directory (default: beside module)")
    parser.add_argument("--expected-size", type=int, default=None, help="optional exact input-size assertion")
    parser.add_argument("--grammar", type=Path, default=DEFAULT_GRAMMAR, help="Khronos core grammar JSON")
    parser.add_argument("--allow-unknown", action="store_true", help="emit a partial assembly with explicit unknown-opcode comments")
    args = parser.parse_args(argv)

    if not args.module.is_file():
        print(f"error: module not found: {args.module}", file=sys.stderr)
        return 2
    try:
        raw = args.module.read_bytes()
        if args.expected_size is not None and len(raw) != args.expected_size:
            raise SpirvDecodeError(f"size mismatch: expected {args.expected_size}, got {len(raw)}")
        grammar = Grammar(args.grammar)
        decoder = BinaryDisassembler(raw, grammar, allow_unknown=args.allow_unknown)
        assembly, decode_report = decoder.disassemble()
        binary_sha = hashlib.sha256(raw).hexdigest()
        reader_sha = sha256_file(Path(__file__).resolve())
        out_dir = args.out_dir or args.module.parent
        out_dir.mkdir(parents=True, exist_ok=True)
        stem = args.module.stem
        prefix = f"{stem}.{binary_sha[:12]}"
        assembly_path = out_dir / f"{prefix}.spvasm"
        report_path = out_dir / f"{prefix}.reader.txt"
        provenance_path = out_dir / f"{prefix}.provenance.json"
        assembly_sha = hashlib.sha256(assembly.encode("utf-8")).hexdigest()
        assembly_path.write_text(assembly, encoding="utf-8")
        provenance = {
            "input_file": args.module.name,
            "input_bytes": len(raw),
            "input_sha256": binary_sha,
            "binary_reader": Path(__file__).name,
            "binary_reader_version": READER_VERSION,
            "binary_reader_sha256": reader_sha,
            "grammar_file": args.grammar.name,
            "grammar_sha256": grammar.sha256,
            "assembly_file": assembly_path.name,
            "assembly_sha256": assembly_sha,
            **decode_report,
        }
        provenance_path.write_text(json.dumps(provenance, indent=2) + "\n", encoding="utf-8")
        report_lines = [
            "PURE-PYTHON SPIR-V BINARY READER",
            f"Input: {args.module}",
            f"Bytes: {len(raw)}",
            f"Binary SHA-256: {binary_sha}",
            f"Reader: {Path(__file__).name} {READER_VERSION}",
            f"Reader SHA-256: {reader_sha}",
            f"Grammar: {args.grammar.name}",
            f"Grammar SHA-256: {grammar.sha256}",
            f"SPIR-V version: {decode_report['spirv_version']}",
            f"Generator: {decode_report['generator']}",
            f"ID bound: {decode_report['id_bound']}",
            f"Instructions decoded: {decode_report['instruction_count']}",
            f"Complete decode: {'YES' if decode_report['complete'] else 'NO — unknown opcodes present'}",
            f"Assembly: {assembly_path.name}",
            f"Assembly SHA-256: {assembly_sha}",
            f"Provenance: {provenance_path.name}",
            "",
        ]
        if decode_report["unknown_opcode_counts"]:
            report_lines.append("UNKNOWN OPCODES (assembly contains explicit comments for these):")
            for opcode, count in decode_report["unknown_opcode_counts"].items():
                report_lines.append(f"  opcode {opcode}: {count}")
        else:
            report_lines.append("Unknown opcodes: none")
        report_path.write_text("\n".join(report_lines) + "\n", encoding="utf-8")
        print("\n".join(report_lines))
        return 0
    except (OSError, SpirvDecodeError, UnicodeError, json.JSONDecodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
