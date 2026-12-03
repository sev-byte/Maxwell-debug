#!/usr/bin/env python3
"""Inspect a SPIR-V shader module and emit a reproducible selector audit.

The script records the input size/SHA-256, disassembly, uniform/storage-buffer
variables, access-chain indices, comparison expression trees, integer addends,
and float constants equal to 1.0. It deliberately reports candidates rather
than guessing which comparison implements the game's selector.

Requirements for binary modules: SPIRV-Tools `spirv-dis` on PATH.
No third-party Python packages are required.

Usage:
    python inspect_spirv_module.py module.spv
    python inspect_spirv_module.py module.spvasm
    python inspect_spirv_module.py module.spv --out-dir audit/ --expected-size 28760
"""

from __future__ import annotations

import argparse
import hashlib
import math
import re
import shlex
import shutil
import struct
import subprocess
import sys
from collections import defaultdict
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SPIRV_MAGIC_LE = b"\x03\x02\x23\x07"
SPIRV_MAGIC_BE = b"\x07\x23\x02\x03"
CANDIDATE_SELECTOR_WORDS = (1176, 1200, 1216, 1240)

COMPARE_OPS = {
    "OpAny", "OpAll", "OpIsNan", "OpIsInf", "OpIsFinite", "OpIsNormal",
    "OpSignBitSet", "OpLessOrGreater", "OpOrdered", "OpUnordered",
    "OpIEqual", "OpINotEqual", "OpUGreaterThan", "OpSGreaterThan",
    "OpUGreaterThanEqual", "OpSGreaterThanEqual", "OpULessThan",
    "OpSLessThan", "OpULessThanEqual", "OpSLessThanEqual",
    "OpFOrdEqual", "OpFUnordEqual", "OpFOrdNotEqual", "OpFUnordNotEqual",
    "OpFOrdLessThan", "OpFUnordLessThan", "OpFOrdGreaterThan",
    "OpFUnordGreaterThan", "OpFOrdLessThanEqual", "OpFUnordLessThanEqual",
    "OpFOrdGreaterThanEqual", "OpFUnordGreaterThanEqual",
}

ARITHMETIC_OPS = {
    "OpIAdd", "OpFAdd", "OpISub", "OpFSub", "OpIMul", "OpFMul",
    "OpUDiv", "OpSDiv", "OpFDiv", "OpUMod", "OpSRem", "OpSMod",
    "OpShiftLeftLogical", "OpShiftRightLogical", "OpShiftRightArithmetic",
    "OpBitwiseOr", "OpBitwiseXor", "OpBitwiseAnd", "OpLogicalAnd",
    "OpLogicalOr", "OpLogicalNotEqual", "OpIEqual", "OpINotEqual",
}

CONVERSION_OPS = {
    "OpUConvert", "OpSConvert", "OpFConvert", "OpConvertFToU",
    "OpConvertFToS", "OpConvertSToF", "OpConvertUToF", "OpBitcast",
    "OpSatConvertSToU", "OpSatConvertUToS",
}


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def run_disassembler(path: Path) -> Tuple[str, str]:
    tool = shutil.which("spirv-dis")
    if not tool:
        raise RuntimeError(
            "This is a binary SPIR-V module, but `spirv-dis` was not found on PATH. "
            "Install SPIRV-Tools, or provide a text disassembly (.spvasm) instead."
        )
    proc = subprocess.run(
        [tool, "--raw-id", str(path)],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if proc.returncode != 0:
        raise RuntimeError(f"spirv-dis failed ({proc.returncode}): {proc.stderr.strip()}")
    try:
        ver = subprocess.run([tool, "--version"], check=False, capture_output=True, text=True)
        version = (ver.stdout or ver.stderr).strip().splitlines()[0]
    except Exception:
        version = "version unavailable"
    return proc.stdout, version


class Module:
    def __init__(self, assembly: str):
        self.assembly = assembly
        self.instructions: List[dict] = []
        self.by_id: Dict[str, dict] = {}
        self.names: Dict[str, str] = {}
        self.types: Dict[str, dict] = {}
        self.constants: Dict[str, object] = {}
        self.constant_type: Dict[str, str] = {}
        self.decorations: Dict[str, Dict[str, str]] = defaultdict(dict)
        self.member_offsets: Dict[str, Dict[int, int]] = defaultdict(dict)
        self.uses: Dict[str, List[str]] = defaultdict(list)
        self._parse()

    @staticmethod
    def _tokens(rhs: str) -> List[str]:
        # shlex preserves quoted OpName strings as one token.
        try:
            return shlex.split(rhs, posix=False)
        except ValueError:
            return rhs.split()

    def _parse(self) -> None:
        for raw in self.assembly.splitlines():
            line = raw.partition(";")[0].strip()
            if not line:
                continue
            result_id = None
            rhs = line
            if "=" in line:
                left, rhs = line.split("=", 1)
                result_id = left.strip()
            tok = self._tokens(rhs.strip())
            if not tok:
                continue
            op = tok[0]
            operands = tok[1:]
            ins = {"result": result_id, "op": op, "operands": operands, "line": raw.strip()}
            self.instructions.append(ins)
            if result_id:
                self.by_id[result_id] = ins
            if op == "OpName" and len(operands) >= 2:
                self.names[operands[0]] = operands[1].strip('"')
            elif op.startswith("OpType") and result_id:
                self.types[result_id] = {"op": op, "operands": operands}
            elif op in ("OpConstant", "OpSpecConstant") and result_id and len(operands) >= 2:
                ty, literal = operands[0], operands[1]
                self.constant_type[result_id] = ty
                self.constants[result_id] = self._parse_literal(ty, literal)
            elif op in ("OpConstantTrue", "OpSpecConstantTrue") and result_id and operands:
                self.constant_type[result_id] = operands[0]
                self.constants[result_id] = True
            elif op in ("OpConstantFalse", "OpSpecConstantFalse") and result_id and operands:
                self.constant_type[result_id] = operands[0]
                self.constants[result_id] = False
            elif op == "OpDecorate" and len(operands) >= 2:
                self.decorations[operands[0]][operands[1]] = " ".join(operands[2:])
            elif op == "OpMemberDecorate" and len(operands) >= 4:
                target, member, decoration, value = operands[:4]
                if decoration == "Offset":
                    try:
                        self.member_offsets[target][int(member, 0)] = int(value, 0)
                    except ValueError:
                        pass

        # Build simple use lists after the full ID table exists.
        id_pattern = re.compile(r"^%[-A-Za-z0-9_.$]+$")
        for ins in self.instructions:
            for operand in ins["operands"]:
                if id_pattern.match(operand):
                    self.uses[operand].append(ins["line"])

    def _parse_literal(self, ty: str, literal: str):
        t = self.types.get(ty, {})
        type_op = t.get("op")
        try:
            if type_op == "OpTypeFloat":
                # spirv-dis normally prints decimal floats; some tool versions use hex bits.
                if literal.lower().startswith("0x"):
                    bits = int(literal, 16)
                    width = int(t.get("operands", [None, "32"])[0])
                    if width == 32:
                        return struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]
                    if width == 64:
                        return struct.unpack("<d", struct.pack("<Q", bits & 0xFFFFFFFFFFFFFFFF))[0]
                return float(literal)
            if literal.lower().startswith("0x"):
                value = int(literal, 16)
                if type_op == "OpTypeInt" and len(t.get("operands", [])) >= 2:
                    width, signed = int(t["operands"][0]), int(t["operands"][1])
                    if signed and width and value & (1 << (width - 1)):
                        value -= 1 << width
                return value
            return int(literal, 10)
        except (ValueError, OverflowError, struct.error):
            return literal

    def name(self, ident: str) -> str:
        return self.names.get(ident, ident)

    def const_text(self, ident: str) -> Optional[str]:
        if ident not in self.constants:
            return None
        value = self.constants[ident]
        if isinstance(value, bool):
            return str(value).lower()
        if isinstance(value, float):
            return f"{value:g}"
        return str(value)

    def is_float_type(self, type_id: str) -> bool:
        return self.types.get(type_id, {}).get("op") == "OpTypeFloat"

    def _type_name(self, type_id: str, depth: int = 0) -> str:
        if depth > 8:
            return type_id
        t = self.types.get(type_id)
        if not t:
            return self.name(type_id)
        op, a = t["op"], t["operands"]
        if op == "OpTypePointer" and len(a) >= 2:
            return f"ptr<{a[0]}, {self._type_name(a[1], depth+1)}>"
        if op == "OpTypeStruct":
            return "struct " + self.name(type_id) + " {" + ", ".join(self._type_name(x, depth+1) for x in a) + "}"
        if op == "OpTypeArray" and len(a) >= 2:
            length = self.const_text(a[1]) or a[1]
            return f"array[{length}]<{self._type_name(a[0], depth+1)}>"
        if op == "OpTypeRuntimeArray" and a:
            return f"runtime-array<{self._type_name(a[0], depth+1)}>"
        if op == "OpTypeFloat" and a:
            return f"f{a[0]}"
        if op == "OpTypeInt" and len(a) >= 2:
            return f"{'i' if a[1] == '1' else 'u'}{a[0]}"
        if op == "OpTypeVector" and len(a) >= 2:
            return f"vec{a[1]}<{self._type_name(a[0], depth+1)}>"
        return op.replace("OpType", "") + "(" + ", ".join(a) + ")"

    def _base_variable(self, ident: str) -> str:
        seen = set()
        current = ident
        while current not in seen:
            seen.add(current)
            ins = self.by_id.get(current)
            if not ins:
                return current
            if ins["op"] in ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain", "OpCopyObject"):
                ops = ins["operands"]
                if len(ops) >= 2:
                    current = ops[1]
                    continue
            if ins["op"] == "OpVariable":
                return current
            return current
        return current

    def expr(self, ident: str, depth: int = 0, seen=None) -> str:
        if seen is None:
            seen = set()
        if depth > 7 or ident in seen:
            return self.name(ident)
        seen = set(seen)
        seen.add(ident)
        if ident in self.constants:
            return self.const_text(ident) or ident
        ins = self.by_id.get(ident)
        if not ins:
            return self.name(ident)
        op, a = ins["op"], ins["operands"]
        if op == "OpLoad" and len(a) >= 2:
            return f"load({self.access_path(a[1])})"
        if op in ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain"):
            return self.access_path(ident)
        if op in ARITHMETIC_OPS and len(a) >= 3:
            return f"{op}({self.expr(a[1], depth+1, seen)}, {self.expr(a[2], depth+1, seen)})"
        if op in CONVERSION_OPS and len(a) >= 2:
            return f"{op}({self.expr(a[1], depth+1, seen)})"
        if op == "OpSelect" and len(a) >= 4:
            return f"select(cond={self.expr(a[1], depth+1, seen)}, true={self.expr(a[2], depth+1, seen)}, false={self.expr(a[3], depth+1, seen)})"
        return f"{op}({', '.join(self.name(x) for x in a[1:])})"

    def const_eval(self, ident: str, depth: int = 0):
        if depth > 10:
            return None
        if ident in self.constants:
            return self.constants[ident]
        ins = self.by_id.get(ident)
        if not ins:
            return None
        op, a = ins["op"], ins["operands"]
        if op in ("OpIAdd", "OpFAdd", "OpISub", "OpFSub", "OpIMul", "OpFMul") and len(a) >= 3:
            x, y = self.const_eval(a[1], depth+1), self.const_eval(a[2], depth+1)
            if isinstance(x, (int, float)) and isinstance(y, (int, float)):
                return {"OpIAdd": lambda: x+y, "OpFAdd": lambda: x+y,
                        "OpISub": lambda: x-y, "OpFSub": lambda: x-y,
                        "OpIMul": lambda: x*y, "OpFMul": lambda: x*y}[op]()
        if op in CONVERSION_OPS and len(a) >= 2:
            return self.const_eval(a[1], depth+1)
        return None

    def _literal_index(self, ident: str) -> Optional[int]:
        value = self.constants.get(ident)
        return value if isinstance(value, int) and not isinstance(value, bool) else None

    def _type_size(self, type_id: str, depth: int = 0) -> Optional[int]:
        if depth > 8:
            return None
        t = self.types.get(type_id)
        if not t:
            return None
        op, a = t["op"], t["operands"]
        if op in ("OpTypeInt", "OpTypeFloat") and a:
            return int(a[0]) // 8
        if op == "OpTypeVector" and len(a) >= 2:
            size = self._type_size(a[0], depth+1)
            return size * int(a[1]) if size is not None else None
        if op == "OpTypeArray" and len(a) >= 2:
            stride = self.decorations.get(type_id, {}).get("ArrayStride")
            if stride is not None:
                try:
                    return int(stride, 0) * int(self.const_eval(a[1]))
                except (TypeError, ValueError):
                    return None
            elem = self._type_size(a[0], depth+1)
            length = self.const_eval(a[1])
            return elem * int(length) if elem is not None and isinstance(length, int) else None
        if op == "OpTypeMatrix" and len(a) >= 2:
            col = self._type_size(a[0], depth+1)
            return col * int(a[1]) if col is not None else None
        return None

    def access_chain_detail(self, access_id: str):
        """Return (base variable id, indices, byte offset or None) for an access chain."""
        ins = self.by_id.get(access_id)
        if not ins or ins["op"] not in ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain"):
            return None, [], None
        a = ins["operands"]
        if len(a) < 2:
            return None, [], None
        base_id = a[1]
        base_var = self._base_variable(base_id)
        var_ins = self.by_id.get(base_var)
        ptr_id = var_ins["operands"][0] if var_ins and var_ins["op"] == "OpVariable" and var_ins["operands"] else None
        ptr = self.types.get(ptr_id, {}) if ptr_id else {}
        current_type = ptr.get("operands", [None, None])[1] if ptr.get("op") == "OpTypePointer" else None
        indices = a[2:]
        total = 0
        resolved = current_type is not None
        for idx_id in indices:
            idx = self._literal_index(idx_id)
            if idx is None or current_type not in self.types:
                resolved = False
                break
            typ = self.types[current_type]
            op, ta = typ["op"], typ["operands"]
            if op == "OpTypeStruct":
                if idx < 0 or idx >= len(ta):
                    resolved = False
                    break
                member_offset = self.member_offsets.get(current_type, {}).get(idx)
                if member_offset is None:
                    resolved = False
                    break
                total += member_offset
                current_type = ta[idx]
            elif op in ("OpTypeArray", "OpTypeRuntimeArray") and ta:
                stride = self.decorations.get(current_type, {}).get("ArrayStride")
                if stride is None:
                    stride_n = self._type_size(ta[0])
                else:
                    try:
                        stride_n = int(stride, 0)
                    except ValueError:
                        stride_n = None
                if stride_n is None:
                    resolved = False
                    break
                total += idx * stride_n
                current_type = ta[0]
            elif op == "OpTypeVector" and len(ta) >= 2:
                size = self._type_size(ta[0])
                if size is None:
                    resolved = False
                    break
                total += idx * size
                current_type = ta[0]
            else:
                resolved = False
                break
        return base_var, indices, total if resolved else None

    def loaded_from(self, value_id: str):
        ins = self.by_id.get(value_id)
        if ins and ins["op"] == "OpLoad" and len(ins["operands"]) >= 2:
            return ins["operands"][1]
        return None

    def selector_pair_pattern(self, compare_ins: dict) -> Optional[str]:
        """Recognize a loaded CB1 word compared with another loaded word + constant."""
        a = compare_ins["operands"]
        if len(a) < 3:
            return None
        left, right = a[1], a[2]
        pairs = [(left, right), (right, left)]
        for direct_id, add_id in pairs:
            direct_ptr = self.loaded_from(direct_id)
            add_ins = self.by_id.get(add_id)
            if not direct_ptr or not add_ins or add_ins["op"] != "OpIAdd" or len(add_ins["operands"]) < 3:
                continue
            x, y = add_ins["operands"][1:3]
            for load_id, const_id in ((x, y), (y, x)):
                add_ptr = self.loaded_from(load_id)
                add_value = self.const_eval(const_id)
                if not add_ptr or not isinstance(add_value, int):
                    continue
                direct_base, direct_idxs, direct_off = self.access_chain_detail(direct_ptr)
                add_base, add_idxs, add_off = self.access_chain_detail(add_ptr)
                if direct_base != add_base or direct_off is None or add_off is None:
                    continue
                # The byte-offset pair is deliberately checked, not inferred from index literals.
                if {direct_off, add_off} == {0, 4096}:
                    lines = [f"    CB1 selector-pair candidate: byte offsets {direct_off} and {add_off}; addend={add_value}"]
                    for candidate in CANDIDATE_SELECTOR_WORDS:
                        lines.append(f"      word@0={candidate} -> word@4096 expected={candidate + add_value}")
                    return "\n".join(lines)
        return None

    def access_path(self, access_id: str) -> str:
        ins = self.by_id.get(access_id)
        if not ins:
            return self.name(access_id)
        op, a = ins["op"], ins["operands"]
        if op not in ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain") or len(a) < 2:
            return self.name(access_id)
        base = a[1]
        base_var = self._base_variable(base)
        pieces = [self.name(base_var)]
        for idx in a[2:]:
            if idx in self.constants:
                pieces.append(f"[{self.const_text(idx)}]")
            else:
                pieces.append(f"[{self.expr(idx, 1)}]")
        return "".join(pieces)

    def uniform_buffers(self) -> List[str]:
        lines = []
        for ins in self.instructions:
            if ins["op"] != "OpVariable" or len(ins["operands"]) < 2:
                continue
            ptr_id, storage = ins["operands"][:2]
            if storage not in ("Uniform", "StorageBuffer"):
                continue
            ptr = self.types.get(ptr_id, {})
            pointee = ptr.get("operands", [None, "?"])[1] if ptr.get("op") == "OpTypePointer" else "?"
            dec = self.decorations.get(ins["result"], {})
            set_id = dec.get("DescriptorSet", "?")
            binding = dec.get("Binding", "?")
            block = " Block" if "Block" in self.decorations.get(pointee, {}) else ""
            lines.append(
                f"{self.name(ins['result'])} ({ins['result']}): storage={storage}, "
                f"set={set_id}, binding={binding}, pointee={self._type_name(pointee)}{block}"
            )
            if pointee in self.member_offsets:
                for member, offset in sorted(self.member_offsets[pointee].items()):
                    lines.append(f"    member[{member}] offset={offset}")
        return lines

    def report(self, module_path: Path, module_bytes: bytes, disassembler_version: str) -> str:
        out = []
        out.append("SPIR-V SELECTOR AUDIT")
        out.append(f"Input: {module_path}")
        out.append(f"Bytes: {len(module_bytes)}")
        out.append(f"SHA-256: {sha256(module_bytes)}")
        out.append(f"Disassembler: {disassembler_version}")
        out.append("")

        out.append("DECLARED UNIFORM / STORAGE BUFFERS")
        ub = self.uniform_buffers()
        out.extend(ub or ["(none identified)"])
        out.append("")

        out.append("ACCESS CHAINS (indices shown as literal values where resolvable)")
        chains = [i for i in self.instructions if i["op"] in ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain")]
        for i in chains:
            rid = i["result"] or "?"
            base, indices, byte_offset = self.access_chain_detail(rid)
            idx_text = ", ".join(self.const_text(x) or self.expr(x) for x in indices)
            offset_text = f"; resolved byte offset={byte_offset}" if byte_offset is not None else "; byte offset unresolved from type/layout metadata"
            out.append(f"{rid}: {self.access_path(rid)}; array/member indices=({idx_text}){offset_text}    ; {i['line']}")
        if not chains:
            out.append("(none identified)")
        out.append("")

        out.append("COMPARISON CHAINS / EXPRESSION TREES")
        compares = [i for i in self.instructions if i["op"] in COMPARE_OPS]
        for i in compares:
            a = i["operands"]
            args = a[1:] if len(a) >= 3 else a
            exprs = [self.expr(x) for x in args]
            evals = [self.const_eval(x) for x in args]
            out.append(f"{i['result'] or '?'}: {i['op']}: " + "  VS  ".join(exprs))
            out.append(f"    constant-evaluated operands: {evals}")
            out.append(f"    source: {i['line']}")
            pair_note = self.selector_pair_pattern(i)
            if pair_note:
                out.append(pair_note)
        if not compares:
            out.append("(none identified)")
        out.append("")

        out.append("ADD / OFFSET EXPRESSIONS")
        adds = [i for i in self.instructions if i["op"] in ("OpIAdd", "OpFAdd", "OpISub", "OpFSub")]
        for i in adds:
            a = i["operands"]
            if len(a) >= 3:
                x, y = a[1], a[2]
                symbol = "+" if i["op"] in ("OpIAdd", "OpFAdd") else "-"
                out.append(
                    f"{i['result']}: {i['op']} {self.expr(x)} {symbol} {self.expr(y)} "
                    f"=> {self.const_eval(i['result'])} (constant result if resolvable)"
                )
                out.append(f"    source: {i['line']}")
        if not adds:
            out.append("(none identified)")
        out.append("")

        out.append("FLOAT CONSTANTS EQUAL TO 1.0 (FALLBACK CANDIDATES)")
        ones = []
        for ident, value in self.constants.items():
            ty = self.constant_type.get(ident, "")
            if self.is_float_type(ty) and isinstance(value, (int, float)) and math.isclose(float(value), 1.0, rel_tol=0.0, abs_tol=1e-7):
                ones.append((ident, value, self.uses.get(ident, [])))
        for ident, value, uses in ones:
            out.append(f"{ident} ({self.name(ident)}): {value}; use-count={len(uses)}")
            for use in uses[:8]:
                out.append(f"    used by: {use}")
        if not ones:
            out.append("(no float 1.0 constant found; check packed/bitcast fallback and inspect the expression tree)")
        out.append("")

        out.append("SELECT / PHI NODES (to connect comparisons to chosen values)")
        selects = [i for i in self.instructions if i["op"] in ("OpSelect", "OpPhi")]
        for i in selects:
            out.append(i["line"])
            if i["op"] == "OpSelect" and len(i["operands"]) >= 4:
                a = i["operands"]
                out.append(f"    condition: {self.expr(a[1])}")
                out.append(f"    true value: {self.expr(a[2])}")
                out.append(f"    false value: {self.expr(a[3])}")
        if not selects:
            out.append("(none identified)")
        out.append("")

        out.append("INTERPRETATION GUARDRAILS")
        out.append("- This is a structural inventory, not a semantic proof that any buffer is a light mask.")
        out.append("- Comparison output is exhaustive for the listed SPIR-V comparison opcodes; inspect nearby control-flow and OpSelect/OpPhi nodes.")
        out.append("- A float 1.0 literal is only a fallback candidate until its def-use path reaches the relevant output.")
        out.append("- Preserve the module hash, disassembly, script version and exact input artifact together.")
        return "\n".join(out) + "\n"


def load_module(path: Path) -> Tuple[bytes, str, str, str]:
    data = path.read_bytes()
    if path.suffix.lower() in (".spvasm", ".asm", ".txt"):
        return data, data.decode("utf-8", errors="replace"), "text SPIR-V assembly", "input supplied as assembly"
    if data.startswith(SPIRV_MAGIC_LE) or data.startswith(SPIRV_MAGIC_BE):
        assembly, version = run_disassembler(path)
        return data, assembly, "binary SPIR-V", version
    # If it is not magic but the content looks like assembly, accept it.
    sample = data[:300].decode("utf-8", errors="ignore")
    if "OpEntryPoint" in sample or "OpMemoryModel" in sample or "OpType" in sample:
        return data, data.decode("utf-8", errors="replace"), "text SPIR-V assembly", "input supplied as assembly"
    raise RuntimeError(
        f"{path} is {len(data)} bytes but does not have the SPIR-V magic number. "
        "Do not silently feed a Maxwell/native shader blob into a SPIR-V parser; identify its format and use the matching disassembler."
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path, help="binary SPIR-V module or text .spvasm")
    parser.add_argument("--out-dir", type=Path, default=None, help="output directory (default: alongside module)")
    parser.add_argument("--expected-size", type=int, default=None, help="optional byte-size assertion for artifact identity")
    args = parser.parse_args()

    if not args.module.is_file():
        print(f"error: module not found: {args.module}", file=sys.stderr)
        return 2
    try:
        raw, assembly, fmt, dis_version = load_module(args.module)
        if args.expected_size is not None and len(raw) != args.expected_size:
            raise RuntimeError(f"size mismatch: expected {args.expected_size}, got {len(raw)}; refusing to conflate artifacts")
        module = Module(assembly)
        report = module.report(args.module, raw, dis_version)
        out_dir = args.out_dir or args.module.parent
        out_dir.mkdir(parents=True, exist_ok=True)
        stem = args.module.stem
        digest = sha256(raw)
        asm_path = out_dir / f"{stem}.{digest[:12]}.spvasm"
        report_path = out_dir / f"{stem}.{digest[:12]}.audit.txt"
        sha_path = out_dir / f"{stem}.{digest[:12]}.sha256"
        asm_path.write_text(assembly, encoding="utf-8")
        report_path.write_text(report, encoding="utf-8")
        sha_path.write_text(f"{digest}  {args.module.name}\nbytes={len(raw)}\nformat={fmt}\n", encoding="utf-8")
        print(report)
        print("WROTE:")
        print(f"  {asm_path}")
        print(f"  {report_path}")
        print(f"  {sha_path}")
        return 0
    except (OSError, RuntimeError, UnicodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
