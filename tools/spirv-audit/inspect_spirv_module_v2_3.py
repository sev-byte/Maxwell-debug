#!/usr/bin/env python3
"""[v2.3 = v2.2 + SOURCE IDENTITY summary fix; v2.2: OpPhi dependence is flagged only when the resulting byte offset or lane is NOT exactly resolved,
so a loop counter that is clamped/shifted down to a constant index no longer causes a false UNRESOLVED.]
Range-aware selector audit; extends inspect_spirv_module.py (keep both files together).

Why this exists: the original inspector only resolves access-chain byte offsets when every
index is a literal constant, and it never turns `OpIEqual(x + K, C)` into the value of x that
satisfies the comparison. A recompiled Maxwell shader normally computes array indices with
clamps and shifts, so the interesting loads come out as "unresolved". This script adds:

  * unsigned-32 interval evaluation (constants, UClamp/SClamp, UMin/UMax, shifts, add, mul, and)
  * access-chain byte-offset ranges that use those intervals
  * "effective values": for OpIEqual(source + K, C) the source value is (C - K) mod 2^32,
    grouped by the buffer location (variable, byte-offset range, lane) it was loaded from
  * pairwise differences between groups (e.g. a constant +128 between two selector words)
  * source-qualified --expect assertions requiring both --expect-variable and --expect-lane
  * explicit unresolved reporting for OpINotEqual and any index path that depends on OpPhi

Usage:
    python inspect_spirv_module_v2_3.py module.spv --out-dir audit/
    python inspect_spirv_module_v2_3.py module.spvasm \
        --expect "0=1176,1200,1216,1240;4096=1304,1328,1344,1368" \
        --expect-variable c1 --expect-lane 0
"""
from __future__ import annotations

import argparse
import sys
from collections import defaultdict
from pathlib import Path

import inspect_spirv_module as base

U32 = 2 ** 32
FULL = (0, U32 - 1)
CHAIN_OPS = ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain")


def _is_int(v) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


class Module2(base.Module):
    # ---------- interval evaluation ----------
    def rng(self, ident, depth=0):
        if depth > 24:
            return FULL
        if ident in self.constants:
            v = self.constants[ident]
            if not _is_int(v):
                return FULL
            return (v % U32, v % U32)
        ins = self.by_id.get(ident)
        if not ins:
            return FULL
        op, a = ins["op"], ins["operands"]

        def r(x):
            return self.rng(x, depth + 1)

        if op in ("OpCopyObject", "OpBitcast", "OpUConvert", "OpSConvert") and len(a) >= 2:
            return r(a[1])
        if op == "OpExtInst" and len(a) >= 3:
            name, args = a[2], a[3:]
            if name in ("UClamp", "SClamp") and len(args) == 3:
                x, lo, hi = r(args[0]), r(args[1]), r(args[2])
                return (min(max(x[0], lo[0]), hi[1]), max(min(x[1], hi[1]), lo[0]))
            if name in ("UMin", "SMin") and len(args) == 2:
                x, y = r(args[0]), r(args[1])
                return (min(x[0], y[0]), min(x[1], y[1]))
            if name in ("UMax", "SMax") and len(args) == 2:
                x, y = r(args[0]), r(args[1])
                return (max(x[0], y[0]), max(x[1], y[1]))
            return FULL
        if op in ("OpShiftRightLogical", "OpShiftLeftLogical") and len(a) >= 3:
            x, s = r(a[1]), r(a[2])
            if s[0] != s[1]:
                return FULL
            if op == "OpShiftRightLogical":
                return (x[0] >> s[0], x[1] >> s[0])
            lo, hi = x[0] << s[0], x[1] << s[0]
            return (lo, hi) if hi < U32 else FULL
        if op in ("OpIAdd", "OpIMul") and len(a) >= 3:
            x, y = r(a[1]), r(a[2])
            lo, hi = (x[0] + y[0], x[1] + y[1]) if op == "OpIAdd" else (x[0] * y[0], x[1] * y[1])
            return (lo, hi) if hi < U32 else FULL
        if op == "OpBitwiseAnd" and len(a) >= 3:
            x, y = r(a[1]), r(a[2])
            if y[0] == y[1]:
                return (0, min(y[0], x[1]))
            if x[0] == x[1]:
                return (0, min(x[0], y[1]))
            return (0, min(x[1], y[1]))
        return FULL

    # ---------- access chains with ranges ----------
    def chain_range(self, access_id):
        ins = self.by_id.get(access_id)
        if not ins or ins["op"] not in CHAIN_OPS or len(ins["operands"]) < 2:
            return None, None
        a = ins["operands"]
        base_var = self._base_variable(a[1])
        var_ins = self.by_id.get(base_var)
        if not var_ins or var_ins["op"] != "OpVariable":
            return base_var, None
        ptr = self.types.get(var_ins["operands"][0], {})
        cur = ptr.get("operands", [None, None])[1] if ptr.get("op") == "OpTypePointer" else None
        lo = hi = 0
        for idx_id in a[2:]:
            if cur not in self.types:
                return base_var, None
            typ = self.types[cur]
            op, ta = typ["op"], typ["operands"]
            if op == "OpTypeStruct":
                idx = self._literal_index(idx_id)
                off = self.member_offsets.get(cur, {}).get(idx) if idx is not None else None
                if off is None or idx >= len(ta):
                    return base_var, None
                lo += off
                hi += off
                cur = ta[idx]
            elif op in ("OpTypeArray", "OpTypeRuntimeArray") and ta:
                stride = self.decorations.get(cur, {}).get("ArrayStride")
                stride = int(stride, 0) if stride is not None else self._type_size(ta[0])
                if stride is None:
                    return base_var, None
                r = self.rng(idx_id)
                lo += r[0] * stride
                hi += r[1] * stride
                cur = ta[0]
            elif op == "OpTypeVector" and len(ta) >= 2:
                size = self._type_size(ta[0])
                if size is None:
                    return base_var, None
                r = self.rng(idx_id)
                lo += r[0] * size
                hi += r[1] * size
                cur = ta[0]
            else:
                return base_var, None
        return base_var, (lo, hi)

    # ---------- where did a value come from? ----------
    # ---------- bounded dependency tracing for unsupported selector sources ----------
    def depends_on_op(self, ident, target_ops, depth=0, seen=None):
        """Return the first target-op ID reachable through an ID's def-use operands."""
        if depth > 64:
            return None
        if seen is None:
            seen = set()
        if ident in seen:
            return None
        seen.add(ident)
        ins = self.by_id.get(ident)
        if not ins:
            return None
        if ins["op"] in target_ops:
            return ident
        # All true IDs are keyed in by_id; literals and enumerants are ignored.
        for operand in ins["operands"]:
            if operand in self.by_id:
                found = self.depends_on_op(operand, target_ops, depth + 1, seen)
                if found:
                    return found
        return None

    def chain_phi_dependency(self, access_id):
        ins = self.by_id.get(access_id)
        if not ins or ins["op"] not in CHAIN_OPS:
            return None
        # For PtrAccessChain the element operand is included too. This is only a
        # detector; PtrAccessChain offset semantics are still not implemented.
        for index_id in ins["operands"][2:]:
            found = self.depends_on_op(index_id, {"OpPhi"})
            if found:
                return found
        return None

    def source_of(self, ident):
        ins = self.by_id.get(ident)
        if not ins:
            return None
        op, a = ins["op"], ins["operands"]
        if op in ("OpCopyObject", "OpBitcast") and len(a) >= 2:
            return self.source_of(a[1])
        if op == "OpVectorExtractDynamic" and len(a) >= 3:
            vec = self.by_id.get(a[1])
            if vec and vec["op"] == "OpLoad":
                access_id = vec["operands"][1]
                var, off = self.chain_range(access_id)
                lane_rng = self.rng(a[2])
                exact_off = off is not None and off[0] == off[1]
                phi = (None if exact_off else self.chain_phi_dependency(access_id)) or \
                    (None if lane_rng[0] == lane_rng[1] else self.depends_on_op(a[2], {"OpPhi"}))
                issue = f"index/lane depends on OpPhi {phi}" if phi else None
                return (self.name(var) if var else "?", None if phi else off,
                        self.rng(a[2]), var, issue)
        if op == "OpCompositeExtract" and len(a) >= 3:
            vec = self.by_id.get(a[1])
            if vec and vec["op"] == "OpLoad":
                access_id = vec["operands"][1]
                var, off = self.chain_range(access_id)
                phi = None if (off is not None and off[0] == off[1]) else self.chain_phi_dependency(access_id)
                try:
                    lane = int(a[2], 0)
                except ValueError:
                    lane = None
                issue = f"access-chain index depends on OpPhi {phi}" if phi else None
                return (self.name(var) if var else "?", None if phi else off,
                        (lane, lane) if lane is not None else None, var, issue)
        if op == "OpLoad" and len(a) >= 2:
            var, off = self.chain_range(a[1])
            phi = None if (off is not None and off[0] == off[1]) else self.chain_phi_dependency(a[1])
            issue = f"access-chain index depends on OpPhi {phi}" if phi else None
            return (self.name(var) if var else "?", None if phi else off, None, var, issue)
        return None

    # ---------- OpIEqual(source + K, C) -> source == C - K ----------
    def selector_findings(self):
        groups = defaultdict(list)
        unresolved = []
        for ins in self.instructions:
            op, operands = ins["op"], ins["operands"]
            if op == "OpINotEqual":
                lhs = self.expr(operands[1]) if len(operands) > 1 else "?"
                rhs = self.expr(operands[2]) if len(operands) > 2 else "?"
                unresolved.append(("comparison", ins["result"], op,
                                   f"{lhs} != {rhs}; inequality does not identify an exact selector value"))
                continue
            if op != "OpIEqual" or len(operands) < 3:
                continue
            x, y = operands[1], operands[2]
            if _is_int(self.constants.get(y)):
                expr_id, const = x, self.constants[y]
            elif _is_int(self.constants.get(x)):
                expr_id, const = y, self.constants[x]
            else:
                unresolved.append(("comparison", ins["result"], op,
                                   f"{self.expr(x)} == {self.expr(y)}; no integer constant operand"))
                continue
            addend, cur = 0, expr_id
            while True:
                i2 = self.by_id.get(cur)
                if not i2:
                    break
                o2, a2 = i2["op"], i2["operands"]
                if o2 in ("OpIAdd", "OpISub") and len(a2) >= 3:
                    p, q = a2[1], a2[2]
                    if _is_int(self.constants.get(q)):
                        addend += self.constants[q] if o2 == "OpIAdd" else -self.constants[q]
                        cur = p
                        continue
                    if o2 == "OpIAdd" and _is_int(self.constants.get(p)):
                        addend += self.constants[p]
                        cur = q
                        continue
                if o2 in ("OpCopyObject", "OpBitcast") and len(a2) >= 2:
                    cur = a2[1]
                    continue
                break
            effective = (const - addend) % U32
            src = self.source_of(cur)
            if src is None:
                unresolved.append(("source", ins["result"], effective,
                                   f"source could not be traced: {self.expr(cur)}"))
                continue
            var_name, byte_range, lane, var_id, issue = src
            if issue or byte_range is None:
                reason = issue or "byte-offset range unresolved (unsupported or non-constant index path)"
                unresolved.append(("source", ins["result"], effective,
                                   f"{reason}; expression: {self.expr(cur)}"))
                continue
            groups[(var_name, byte_range, lane, var_id)].append((effective, ins["result"], const, addend))
        return groups, unresolved

    @staticmethod
    def _lane_matches(lane, expected):
        if expected.lower() in ("scalar", "none"):
            return lane is None
        if expected.lower() == "auto":
            # Accept exactly one concrete lane per offset; the caller's cross-offset
            # identity check then requires that the same lane is used everywhere.
            return lane is not None and lane[0] == lane[1]
        try:
            n = int(expected, 0)
        except ValueError:
            return False
        return lane == (n, n)

    def selector_report(self, expect=None, expect_variable=None, expect_lane=None):
        groups, unresolved = self.selector_findings()
        out = ["", "RANGE-AWARE SELECTOR FINDINGS (OpIEqual source == constant - addend)"]
        if not groups and not unresolved:
            out.append("(no OpIEqual comparisons against an integer constant found)")
        for (var, off, lane, var_id), items in sorted(
                groups.items(), key=lambda kv: (kv[0][1][0], kv[0][0], str(kv[0][2]))):
            exact = off[0] == off[1]
            off_text = f"byte {off[0]}" if exact else f"bytes {off[0]}..{off[1]}"
            lane_text = "scalar/no vector lane" if lane is None else (
                f"lane {lane[0]}" if lane[0] == lane[1] else f"lanes {lane[0]}..{lane[1]}")
            vals = sorted({v for v, _, _, _ in items})
            out.append(f"{var} ({var_id or '?'}): {off_text}, {lane_text}: required values {vals}")
            for v, rid, const, add in sorted(items):
                out.append(f"    {rid}: compare const {const} - addend {add} = {v} (0x{v:x})")

        # Pairwise differences are meaningful only when both offsets come from the
        # same underlying variable and vector lane.
        identities = defaultdict(dict)
        for (var, off, lane, var_id), items in groups.items():
            if off[0] == off[1]:
                identities[(var_id, var, lane)][off[0]] = {v for v, _, _, _ in items}
        for identity, by_offset in identities.items():
            keys = sorted(by_offset)
            for i in range(len(keys)):
                for j in range(i + 1, len(keys)):
                    a, b = sorted(by_offset[keys[i]]), sorted(by_offset[keys[j]])
                    if len(a) == len(b) and a:
                        diffs = sorted({y - x for x, y in zip(a, b)})
                        out.append(f"same source {identity[1]} lane {identity[2]}: byte {keys[j]} minus byte {keys[i]}: {diffs}"
                                   + ("  <- constant offset" if len(diffs) == 1 else ""))

        for item in unresolved:
            if item[0] == "comparison":
                _, rid, op, detail = item
                out.append(f"UNRESOLVED COMPARISON {rid}: {op}: {detail}")
            else:
                _, rid, effective, detail = item
                out.append(f"UNRESOLVED SOURCE {rid}: effective value {effective}; {detail}")

        if expect:
            out.append("")
            out.append("QUALIFIED EXPECTATION CHECKS")
            if not expect_variable or expect_lane is None:
                out.append("FAIL: --expect requires both --expect-variable and --expect-lane for a qualified PASS")
            else:
                selected_identities = set()
                unresolved_offsets = 0
                for off, want in sorted(expect.items()):
                    candidates = []
                    for (var, byte_range, lane, var_id), items in groups.items():
                        if byte_range != (off, off):
                            continue
                        var_match = expect_variable in (var, var_id, f"%{var_id}" if var_id else "")
                        if not var_match or not self._lane_matches(lane, expect_lane):
                            continue
                        candidates.append(((var, var_id, lane), items))
                    if len(candidates) != 1:
                        why = "no matching source group" if not candidates else f"ambiguous: {len(candidates)} matching source groups"
                        out.append(f"byte {off}: expected {sorted(want)}; {why} for variable={expect_variable}, lane={expect_lane} -> FAIL")
                        unresolved_offsets += 1
                        continue
                    identity, items = candidates[0]
                    selected_identities.add(identity)
                    got = sorted({v for v, _, _, _ in items})
                    value_ok = got == sorted(want)
                    out.append(f"byte {off}: source={identity[0]} ({identity[1]}), lane={identity[2]}, expected {sorted(want)} got {got} -> {'PASS' if value_ok else 'FAIL'}")
                if len(selected_identities) > 1:
                    out.append(f"FAIL: expected offsets resolve to different variable/lane identities: {sorted(map(str, selected_identities))}")
                elif len(selected_identities) == 1 and unresolved_offsets == 0:
                    out.append("SOURCE IDENTITY: same variable and lane across all expected offsets -> PASS")
        return "\n".join(out) + "\n"


def parse_expect(text):
    result = {}
    for part in text.split(";"):
        if not part.strip():
            continue
        off, vals = part.split("=")
        result[int(off)] = {int(v) for v in vals.split(",") if v.strip()}
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("module", type=Path)
    p.add_argument("--out-dir", type=Path, default=None)
    p.add_argument("--expected-size", type=int, default=None)
    p.add_argument("--expect", type=str, default=None, help='e.g. "0=1176,1200;4096=1304,1328"')
    p.add_argument("--expect-variable", type=str, default=None,
                   help="required source variable name (e.g. c1) when using --expect")
    p.add_argument("--expect-lane", type=str, default=None,
                   help="required vector lane (integer), auto (one unique concrete lane), or scalar when using --expect")
    args = p.parse_args()
    if args.expect and (not args.expect_variable or args.expect_lane is None):
        p.error("--expect requires both --expect-variable and --expect-lane (use a lane number, auto, or scalar)")
    if not args.module.is_file():
        print(f"error: module not found: {args.module}", file=sys.stderr)
        return 2
    try:
        raw, assembly, fmt, version = base.load_module(args.module)
        if args.expected_size is not None and len(raw) != args.expected_size:
            raise RuntimeError(f"size mismatch: expected {args.expected_size}, got {len(raw)}")
        module = Module2(assembly)
        text = module.report(args.module, raw, version) + module.selector_report(
            parse_expect(args.expect) if args.expect else None,
            expect_variable=args.expect_variable,
            expect_lane=args.expect_lane,
        )
        out_dir = args.out_dir or args.module.parent
        out_dir.mkdir(parents=True, exist_ok=True)
        digest = base.sha256(raw)
        path = out_dir / f"{args.module.stem}.{digest[:12]}.v2_3.audit.txt"
        path.write_text(text, encoding="utf-8")
        print(text)
        print(f"WROTE: {path}")
        return 0
    except (OSError, RuntimeError, UnicodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
