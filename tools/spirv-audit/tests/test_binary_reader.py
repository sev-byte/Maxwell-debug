#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 OpenAI
# SPDX-License-Identifier: GPL-3.0-or-later

import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

TOOL_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOL_DIR))

from spirv_binary_to_assembly import (  # noqa: E402
    BinaryDisassembler,
    Grammar,
    SpirvDecodeError,
    disassemble_binary,
)
import inspect_spirv_module_v2_3 as selector_inspector  # noqa: E402
import inspect_spirv_binary_v2_3 as binary_audit  # noqa: E402


VALUE_ENUMS = {
    "Capability": [("Shader", 1, None)],
    "AddressingModel": [("Logical", 0, None)],
    "MemoryModel": [("GLSL450", 1, None)],
    "ExecutionModel": [("GLCompute", 5, None)],
    "StorageClass": [("Function", 7, None), ("StorageBuffer", 12, None)],
    "Decoration": [
        ("Block", 2, None),
        ("ArrayStride", 6, [{"kind": "LiteralInteger"}]),
        ("Binding", 33, [{"kind": "LiteralInteger"}]),
        ("DescriptorSet", 34, [{"kind": "LiteralInteger"}]),
        ("Offset", 35, [{"kind": "LiteralInteger"}]),
    ],
}


def make_grammar(path: Path) -> None:
    kinds = [
        {"category": "Id", "kind": "IdResultType"},
        {"category": "Id", "kind": "IdResult"},
        {"category": "Id", "kind": "IdRef"},
        {"category": "Literal", "kind": "LiteralInteger"},
        {"category": "Literal", "kind": "LiteralString"},
        {"category": "Literal", "kind": "LiteralContextDependentNumber"},
        {"category": "Literal", "kind": "LiteralExtInstInteger"},
        {
            "category": "Composite",
            "kind": "PairIdRefIdRef",
            "bases": ["IdRef", "IdRef"],
        },
    ]
    for kind, entries in VALUE_ENUMS.items():
        kinds.append({
            "category": "ValueEnum",
            "kind": kind,
            "enumerants": [
                {"enumerant": name, "value": value, "parameters": params}
                for name, value, params in entries
            ],
        })
    kinds.append({
        "category": "BitEnum",
        "kind": "FunctionControl",
        "enumerants": [{"enumerant": "None", "value": 0}],
    })

    def op(name, number, operands=()):
        return {"opname": name, "opcode": number, "operands": list(operands)}

    I = {"kind": "LiteralInteger"}
    ID = {"kind": "IdRef"}
    instructions = [
        op("OpCapability", 17, [{"kind": "Capability"}]),
        op("OpMemoryModel", 14, [{"kind": "AddressingModel"}, {"kind": "MemoryModel"}]),
        op("OpEntryPoint", 15, [
            {"kind": "ExecutionModel"}, ID, {"kind": "LiteralString"}, {"kind": "IdRef", "quantifier": "*"}
        ]),
        op("OpName", 5, [ID, {"kind": "LiteralString"}]),
        op("OpDecorate", 71, [ID, {"kind": "Decoration"}]),
        op("OpMemberDecorate", 72, [ID, I, {"kind": "Decoration"}]),
        op("OpExtInstImport", 11, [{"kind": "IdResult"}, {"kind": "LiteralString"}]),
        op("OpTypeVoid", 19, [{"kind": "IdResult"}]),
        op("OpTypeBool", 20, [{"kind": "IdResult"}]),
        op("OpTypeInt", 21, [{"kind": "IdResult"}, I, I]),
        op("OpTypeVector", 23, [{"kind": "IdResult"}, ID, I]),
        op("OpTypeRuntimeArray", 29, [{"kind": "IdResult"}, ID]),
        op("OpTypeStruct", 30, [{"kind": "IdResult"}, {"kind": "IdRef", "quantifier": "*"}]),
        op("OpTypePointer", 32, [{"kind": "IdResult"}, {"kind": "StorageClass"}, ID]),
        op("OpTypeFunction", 33, [{"kind": "IdResult"}, ID, {"kind": "IdRef", "quantifier": "*"}]),
        op("OpConstant", 43, [{"kind": "IdResultType"}, {"kind": "IdResult"}, {"kind": "LiteralContextDependentNumber"}]),
        op("OpVariable", 59, [{"kind": "IdResultType"}, {"kind": "IdResult"}, {"kind": "StorageClass"}, {"kind": "IdRef", "quantifier": "?"}]),
        op("OpFunction", 54, [{"kind": "IdResultType"}, {"kind": "IdResult"}, {"kind": "FunctionControl"}, ID]),
        op("OpFunctionEnd", 56),
        op("OpLabel", 248, [{"kind": "IdResult"}]),
        op("OpPhi", 245, [
            {"kind": "IdResultType"}, {"kind": "IdResult"},
            {"kind": "PairIdRefIdRef", "quantifier": "*"}
        ]),
        op("OpExtInst", 12, [
            {"kind": "IdResultType"}, {"kind": "IdResult"}, {"kind": "IdRef", "name": "Set"},
            {"kind": "LiteralExtInstInteger"}, {"kind": "IdRef", "quantifier": "*"}
        ]),
        op("OpShiftRightLogical", 194, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID, ID]),
        op("OpShiftLeftLogical", 196, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID, ID]),
        op("OpAccessChain", 65, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID, {"kind": "IdRef", "quantifier": "*"}]),
        op("OpLoad", 61, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID]),
        op("OpCompositeExtract", 81, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID, {"kind": "LiteralInteger", "quantifier": "*"}]),
        op("OpIAdd", 128, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID, ID]),
        op("OpIEqual", 170, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID, ID]),
        op("OpINotEqual", 171, [{"kind": "IdResultType"}, {"kind": "IdResult"}, ID, ID]),
        op("OpReturn", 253),
    ]
    path.write_text(json.dumps({
        "major_version": 1,
        "minor_version": 6,
        "instructions": instructions,
        "operand_kinds": kinds,
    }, indent=2) + "\n", encoding="utf-8")


def instruction(opcode: int, *operands: int) -> list[int]:
    return [((len(operands) + 1) << 16) | opcode, *operands]


def literal_string(text: str, endian: str = "<") -> list[int]:
    raw = text.encode("utf-8") + b"\0"
    raw += b"\0" * ((-len(raw)) % 4)
    return list(struct.unpack(endian + f"{len(raw) // 4}I", raw))


def build_selector_module(endian: str = "<") -> bytes:
    # IDs intentionally retain raw numeric numbering; %40 is a loop-phi value.
    words: list[int] = [
        0x07230203, 0x00010000, 0, 1000, 0,
    ]
    ins = []
    ins += [instruction(17, 1)]  # OpCapability Shader
    ins += [instruction(14, 0, 1)]  # Logical GLSL450
    ins += [instruction(11, 50, *literal_string("GLSL.std.450", endian))]
    ins += [instruction(15, 5, 200, *literal_string("main", endian))]
    ins += [instruction(5, 22, *literal_string("c1", endian))]

    # Types and storage-buffer layout.
    ins += [instruction(21, 1, 32, 0)]  # %1 = uint
    ins += [instruction(20, 2)]  # %2 = bool
    ins += [instruction(23, 3, 1, 4)]  # %3 = uvec4
    ins += [instruction(29, 4, 3)]  # runtime array of uvec4
    ins += [instruction(30, 5, 4)]  # struct { runtime array }
    ins += [instruction(32, 6, 12, 5)]  # ptr StorageBuffer struct
    ins += [instruction(32, 7, 12, 3)]  # ptr StorageBuffer uvec4
    ins += [instruction(32, 8, 12, 1)]  # ptr StorageBuffer uint
    ins += [instruction(19, 9)]  # void
    ins += [instruction(33, 10, 9)]  # function void()
    ins += [instruction(71, 4, 6, 16)]  # ArrayStride 16
    ins += [instruction(71, 5, 2)]  # Block
    ins += [instruction(72, 5, 0, 35, 0)]  # member 0 Offset 0
    ins += [instruction(71, 22, 34, 0)]  # DescriptorSet 0
    ins += [instruction(71, 22, 33, 3)]  # Binding 3
    ins += [instruction(59, 6, 22, 12)]  # storage buffer variable

    # Constants used by the index and comparison paths.
    constants = {
        11: 0, 12: 2, 13: 3, 14: 256, 15: 0,
        16: 4, 17: 1,
    }
    for ident, value in constants.items():
        ins += [instruction(43, 1, ident, value)]
    # Four candidate selector values at byte 0, and the +128 group at byte 4096.
    for ident, value in enumerate((1180, 1204, 1220, 1244, 1308, 1332, 1348, 1372), start=60):
        ins += [instruction(43, 1, ident, value)]

    # Main function; deliberately simple block layout for the audit parser.
    ins += [instruction(54, 9, 200, 0, 10)]
    ins += [instruction(248, 201)]
    # Clamped Phi -> logical right shift -> left shift. The first path resolves to 0.
    ins += [instruction(245, 1, 40, 11, 201, 13, 201)]
    ins += [instruction(12, 1, 41, 50, 44, 40, 11, 13)]  # UClamp(phi, 0, 3)
    ins += [instruction(194, 1, 42, 41, 12)]
    ins += [instruction(196, 1, 43, 42, 12)]
    # Second path is clamped to 256 and resolves to byte offset 4096.
    ins += [instruction(245, 1, 44, 14, 201, 14, 201)]
    ins += [instruction(12, 1, 45, 50, 44, 44, 14, 14)]
    ins += [instruction(194, 1, 46, 45, 15)]
    ins += [instruction(196, 1, 47, 46, 15)]

    # Load uvec4 from c1 at byte offsets 0 and 4096, extract lane 0.
    ins += [instruction(65, 7, 70, 22, 11, 43)]
    ins += [instruction(61, 3, 71, 70)]
    ins += [instruction(81, 1, 72, 71, 0)]
    ins += [instruction(65, 7, 73, 22, 11, 47)]
    ins += [instruction(61, 3, 74, 73)]
    ins += [instruction(81, 1, 75, 74, 0)]

    compare_ids = list(range(60, 68))
    for i, const_id in enumerate(compare_ids[:4]):
        add_id = 80 + i
        cmp_id = 90 + i
        ins += [instruction(128, 1, add_id, 72, 16)]  # source + 4
        ins += [instruction(170, 2, cmp_id, add_id, const_id)]
    for i, const_id in enumerate(compare_ids[4:]):
        add_id = 84 + i
        cmp_id = 94 + i
        ins += [instruction(128, 1, add_id, 75, 16)]
        ins += [instruction(170, 2, cmp_id, add_id, const_id)]
    ins += [instruction(171, 2, 98, 80, 90)]  # explicit unresolved inequality

    ins += [instruction(253)]
    ins += [instruction(56)]
    for chunk in ins:
        words.extend(chunk)
    return struct.pack(endian + f"{len(words)}I", *words)


class BinaryReaderTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.grammar_path = Path(self.temp.name) / "test_grammar.json"
        make_grammar(self.grammar_path)
        self.grammar = Grammar(self.grammar_path)

    def tearDown(self):
        self.temp.cleanup()

    def test_decodes_raw_ids_types_constants_extinst_and_access_chains(self):
        data = build_selector_module()
        assembly, report = disassemble_binary(data, self.grammar_path)
        self.assertIn("%22 = OpVariable %6 StorageBuffer", assembly)
        self.assertIn('%50 = OpExtInstImport "GLSL.std.450"', assembly)
        self.assertIn("UClamp", assembly)
        self.assertIn("OpPhi", assembly)
        self.assertIn("OpAccessChain", assembly)
        self.assertIn("OpIEqual", assembly)
        self.assertTrue(report["complete"])
        self.assertGreater(report["instruction_count"], 50)

    def test_big_endian_module_is_decoded(self):
        data = build_selector_module(endian=">")
        assembly, report = disassemble_binary(data, self.grammar_path)
        self.assertIn("UClamp", assembly)
        self.assertEqual(report["spirv_version"], "1.0.0")

    def test_rejects_bad_magic_and_truncated_instruction(self):
        with self.assertRaises(SpirvDecodeError):
            disassemble_binary(b"not a spirv module", self.grammar_path)
        data = bytearray(build_selector_module())
        # Corrupt the first instruction's word count to extend beyond the input.
        data[20:24] = struct.pack("<I", (0xFFFF << 16) | 17)
        with self.assertRaises(SpirvDecodeError):
            disassemble_binary(bytes(data), self.grammar_path)

    def test_unknown_opcode_fails_closed_unless_allow_unknown(self):
        data = bytearray(build_selector_module())
        data.extend(struct.pack("<2I", (2 << 16) | 65000, 123))
        with self.assertRaises(SpirvDecodeError):
            disassemble_binary(bytes(data), self.grammar_path)
        assembly, report = disassemble_binary(bytes(data), self.grammar_path, allow_unknown=True)
        self.assertIn("UNSUPPORTED opcode=65000", assembly)
        self.assertFalse(report["complete"])
        self.assertEqual(report["unknown_opcode_counts"], {"65000": 1})

    def test_v2_3_selector_audit_consumes_binary_reader_output(self):
        data = build_selector_module()
        assembly, decode = disassemble_binary(data, self.grammar_path)
        module = selector_inspector.Module2(assembly)
        report = module.selector_report(
            selector_inspector.parse_expect("0=1176,1200,1216,1240;4096=1304,1328,1344,1368"),
            expect_variable="c1",
            expect_lane="auto",
        )
        self.assertIn("byte 0", report)
        self.assertIn("byte 4096", report)
        self.assertIn("[128]  <- constant offset", report)
        self.assertIn("SOURCE IDENTITY: same variable and lane across all expected offsets -> PASS", report)
        self.assertIn("-> PASS", report)
        self.assertIn("UNRESOLVED COMPARISON", report)
        self.assertTrue(decode["complete"])

    def test_binary_audit_wrapper_records_original_binary_and_script_hashes(self):
        data = build_selector_module()
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            grammar = root / "grammar.json"
            module_path = root / "archived_28292.spv"
            out_dir = root / "audit"
            make_grammar(grammar)
            module_path.write_bytes(data)
            rc = binary_audit.main([
                str(module_path),
                "--out-dir", str(out_dir),
                "--expect", "0=1176,1200,1216,1240;4096=1304,1328,1344,1368",
                "--expect-variable", "c1",
                "--expect-lane", "auto",
                "--grammar", str(grammar),
            ])
            self.assertEqual(rc, 0)
            reports = list(out_dir.glob("*.v2_3.audit.txt"))
            provenance_files = list(out_dir.glob("*.provenance.json"))
            assembly_files = list(out_dir.glob("*.spvasm"))
            self.assertEqual(len(reports), 1)
            self.assertEqual(len(provenance_files), 1)
            self.assertEqual(len(assembly_files), 1)
            report_text = reports[0].read_text(encoding="utf-8")
            provenance = json.loads(provenance_files[0].read_text(encoding="utf-8"))
            self.assertIn("Original binary SHA-256:", report_text)
            self.assertIn("v2.3 selector inspector SHA-256:", report_text)
            self.assertIn("SOURCE IDENTITY: same variable and lane across all expected offsets -> PASS", report_text)
            self.assertIn("NOTE ON ACCESS-CHAIN OUTPUT", report_text)
            self.assertIn("Audit driver SHA-256:", report_text)
            self.assertEqual(provenance["input_bytes"], len(data))
            self.assertEqual(provenance["audit_driver_sha256"], binary_audit.sha256_file(Path(binary_audit.__file__).resolve()))
            self.assertEqual(provenance["input_sha256"], __import__("hashlib").sha256(data).hexdigest())
            self.assertTrue(provenance["expectation_pass_permitted"])

    def test_wrapper_refuses_wrong_expected_size(self):
        data = build_selector_module()
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            grammar = root / "grammar.json"
            module_path = root / "archived_28292.spv"
            make_grammar(grammar)
            module_path.write_bytes(data)
            rc = binary_audit.main([
                str(module_path),
                "--expected-size", "28292",
                "--grammar", str(grammar),
            ])
            self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
