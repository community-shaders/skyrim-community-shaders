import importlib.util
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]
AUDIT_PATH = ROOT / "tools" / "re" / "address_audit.py"

SPEC = importlib.util.spec_from_file_location("address_audit", AUDIT_PATH)
AUDIT = importlib.util.module_from_spec(SPEC)
assert SPEC.loader
sys.modules["address_audit"] = AUDIT
SPEC.loader.exec_module(AUDIT)


def write_library(path: Path, form: int, version: tuple, ids: dict) -> None:
    """A minimal Address Library bin: format 1/2 with every id and offset written in full, or format 5's dense array."""
    head = struct.pack("<i4i", form, *version)
    if form == 5:
        count = max(ids) + 1
        dense = [ids.get(i, 0) for i in range(count)]
        body = b"\0" * 64 + struct.pack("<iiI", 8, 0, count) + struct.pack(f"<{count}I", *dense)
    else:
        name = b"SkyrimSE.exe"
        body = struct.pack("<i", len(name)) + name + struct.pack("<ii", 8, len(ids))
        for id_, offset in sorted(ids.items()):
            body += struct.pack("<BQQ", 0, id_, offset)
    path.write_bytes(head + body)


def uses_in(tree: dict) -> tuple:
    """(uses, unread) for a source tree given as {relative path: text}, without the real tree's tables."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for rel, text in tree.items():
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_text(text, encoding="utf-8")
        uses, unread = AUDIT.collect(root)
    return uses, [u for u in unread if "table " not in u[2]]


def lookups(uses) -> set:
    return {(runtime, value) for use in uses for runtime, value in use.ids.items()}


def with_gog(expected: set) -> set:
    """The GOG build looks up every id AE looks up."""
    return expected | {("gog", value) for runtime, value in expected if runtime == "ae"}


class LibraryTests(unittest.TestCase):
    def test_reads_each_format(self):
        ids = {10: 0x1000, 11: 0x1010, 500: 0x2000}
        with tempfile.TemporaryDirectory() as directory:
            for form in (1, 2, 5):
                path = Path(directory) / f"lib{form}.bin"
                write_library(path, form, (1, 7, 104, 0), ids)
                version, read = AUDIT.load_library(path)
                self.assertEqual(version, (1, 7, 104, 0))
                self.assertEqual(read, ids)


class FormTests(unittest.TestCase):
    def test_offset_falls_back_to_the_ae_id_on_ae17(self):
        uses, unread = uses_in({
            "src/A.h": "inline constexpr Engine::Offset kPoint{ { 106384 }, { 99740 } };\n"
                       "inline constexpr Offset kOwn{ { 1, 0x10 }, {}, { 2 } }, kNext{ { 3 }, { 4 } };\n",
        })
        self.assertEqual(unread, [])
        self.assertEqual(lookups(uses), with_gog({("ae", 106384), ("se", 99740), ("ae17", 106384), ("ae", 1), ("ae17", 2),
                                         ("ae", 3), ("se", 4), ("ae17", 3)}))

    def test_offset_arrays_and_named_ids(self):
        uses, unread = uses_in({
            "src/A.cpp": "constexpr std::uint64_t kSeArray = 527618;\n"
                         "constexpr std::array<Engine::Offset, 2> kSites{ { { { 18894, 0xc8 }, { 18463, 0xc8 } }, { { 19677 }, { 19251 } } } };\n"
                         "constexpr Offset kFar{ { 414546 }, { kSeArray, 4 * kKind } };\n"
                         "constexpr Offset kBad{ { kUnknown }, { 1 } };\n",
        })
        self.assertIn(("se", 527618), lookups(uses))
        self.assertIn(("ae17", 19677), lookups(uses))
        self.assertEqual(len(unread), 1)
        self.assertIn("kUnknown", unread[0][2])

    def test_relocation_ids(self):
        uses, unread = uses_in({
            "src/A.cpp": "auto a = REL::RelocationID(35565, 36564).address();\n"
                         "const REL::RelocationID kTable{ 508691, 380450 };\n"
                         "REL::Relocation<int*> b{ RELOCATION_ID(519394, AE_CHECK(SKSE::RUNTIME_SSE_1_6_1130, 405935, 504099)) };\n"
                         "// REL::RelocationID(1, 2) in a comment\n"
                         "auto c = REL::RelocationID(x, 3);\n",
        })
        self.assertEqual(lookups(uses), with_gog({("se", 35565), ("ae", 36564), ("ae17", 36564), ("se", 508691), ("ae", 380450),
                                         ("ae17", 380450), ("se", 519394), ("ae", 504099), ("ae17", 504099)}))
        self.assertEqual([u[1] for u in unread], [5])

    def test_const_after_the_type(self):
        uses, unread = uses_in({"src/A.cpp": "REL::RelocationID const kTable{ 508691, 380450 };\nREL::ID const kBare(12345);\n"})
        self.assertIn(("se", 508691), lookups(uses))
        self.assertEqual([u[1] for u in unread], [2])

    def test_a_named_id_with_two_values_is_unread(self):
        uses, unread = uses_in({
            "src/A.cpp": "namespace A { constexpr std::uint64_t kId = 111111, kSame = 333333; }\n"
                         "namespace B { constexpr std::uint64_t kId = 222222, kSame = 333333; }\n"
                         "constexpr Offset kFar{ { kId }, { 1 } };\n"
                         "constexpr Offset kNear{ { kSame }, { 2 } };\n",
        })
        self.assertEqual([u[1] for u in unread], [3])
        self.assertIn(("ae", 333333), lookups(uses))

    def test_an_id_that_ae17_renumbered(self):
        uses, unread = uses_in({
            "src/A.cpp": "inline std::uintptr_t ResolveID(std::uint64_t a_se, std::uint64_t a_ae, std::uint64_t a_ae1799) { return 0; }\n"
                         "auto y = Util::VersionedRelocation::ResolveID(524993, 411474, 564435);\n",
        })
        self.assertEqual(unread, [])
        self.assertEqual(lookups(uses), with_gog({("se", 524993), ("ae", 411474), ("ae17", 564435)}))

    def test_a_helper_with_integer_ids_is_unread(self):
        """A helper takes a REL::RelocationID, so its callers name their ids in a form this tool reads."""
        _, unread = uses_in({
            "src/H.h": "inline std::uintptr_t Find(std::uint64_t a_se, std::uint64_t a_ae) { return REL::RelocationID(a_se, a_ae).address(); }\n",
            "src/A.cpp": "auto x = Find(528314, 415263);\n",
        })
        self.assertEqual([u[0] for u in unread], ["src/H.h"])

    def test_bare_ids_need_their_runtimes(self):
        uses, unread = uses_in({"src/A.cpp": "auto a = REL::ID(12345).address();\n"})
        self.assertEqual(uses, [])
        self.assertIn("BARE_IDS", unread[0][2])

    def test_a_miss_is_reported(self):
        uses, _ = uses_in({"src/A.h": "inline constexpr Engine::Offset kPoint{ { 106384 }, { 99740 } };\n"})
        libraries = {"se": {99740: 1}, "ae": {106384: 1}, "ae17": {527758: 1}}
        found = AUDIT.misses(uses, libraries)
        self.assertEqual([(runtime, value) for _, runtime, value in found], [("ae17", 106384)])


class TreeTests(unittest.TestCase):
    def test_every_id_use_is_read(self):
        """Needs no library: a new id form, or a table or bare id the tool does not list, fails here."""
        uses, unread = AUDIT.collect(ROOT)
        self.assertGreater(len(uses), 1000)
        self.assertEqual(unread, [], "\n".join(f"{f}:{line}: {what}" for f, line, what in unread))

    def test_every_id_is_in_its_runtimes_library(self):
        """Runs where the Address Library bins are: CS_ADDRESS_LIBRARY names the folders that hold them."""
        if not os.environ.get(AUDIT.ENV_LIBRARIES):
            self.skipTest(f"{AUDIT.ENV_LIBRARIES} is not set")
        self.assertEqual(AUDIT.main(["--require", "se,ae,ae17"]), 0)


if __name__ == "__main__":
    unittest.main()
