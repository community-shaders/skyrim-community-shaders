import importlib.util
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]
SPEC = importlib.util.spec_from_file_location("check_engine_access", ROOT / "tools" / "check-engine-access.py")
CHECK = importlib.util.module_from_spec(SPEC)
assert SPEC.loader
SPEC.loader.exec_module(CHECK)


def counted(rule: str, line: str) -> bool:
    return bool(CHECK.RULES[rule].find(CHECK.strip_code(line)))


class EngineAccessTest(unittest.TestCase):
    def test_the_pointers_value_is_not_counted(self):
        for rule, line in (
            ("parent", "if (!node || !node->parent)"),
            ("parent", "if (recapture.back()->parent)"),
            ("parent", "if (child && child->parent == node->parent)"),
            ("parent", "if (at->parent == kNoEntry)"),
            ("parent", "at = &entries[at->parent];"),
            ("fadeNode", "has = leaf.property && leaf.property->fadeNode ? 1 : 0;"),
            ("userData", "return at == key || at->GetUserData() == key;"),
            ("bones", "if (!data || !skin->boneWorldTransforms || !count)"),
            ("emissiveColor", "if (type == 1 && property && property->emissiveColor) {"),
            ("keyCast", "const auto it = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(key)));"),
            ("keyCast", "return std::ranges::binary_search(*all, static_cast<const RE::NiAVObject*>(key));"),
            ("keyCast", "return static_cast<const RE::NiAVObject*>(key) == node;"),
        ):
            with self.subTest(line=line):
                self.assertFalse(counted(rule, line))

    def test_a_pointer_that_is_followed_or_kept_is_counted(self):
        for rule, line in (
            ("parent", "for (auto* at = node; at; at = at->parent)"),
            ("parent", "const auto* above = node->parent;"),
            ("parent", "if (node->parent && node->parent->name.c_str())"),
            ("parent", "if (*node->parent == other)"),
            ("parent", "return a ? node->parent : nullptr;"),
            ("parent", "Visit(node->parent);"),
            ("fadeNode", "const float fade = property->fadeNode->currentFade;"),
            ("userData", "const auto* reference = node->GetUserData();"),
            ("userData", "if (auto* reference = node->GetUserData())"),
            ("bones", "if (!skin->boneWorldTransforms[b])"),
            ("emissiveColor", "std::memcpy(out, property->emissiveColor, 12);"),
            ("keyCast", "auto* node = static_cast<RE::NiNode*>(key);"),
            ("keyCast", "if (static_cast<const RE::NiAVObject*>(key)->parent)"),
            ("keyCast", "auto* node = held.contains(key) ? static_cast<RE::NiNode*>(key) : nullptr;"),
            ("keyCast", "return Find(*static_cast<const RE::NiAVObject*>(key));"),
            ("keyCast", "tracked.find(static_cast<RE::BSGeometry*>("),
            ("parent", "Foo(10'000, node->parent->name);"),
        ):
            with self.subTest(line=line):
                self.assertTrue(counted(rule, line))

    def test_reads(self):
        for line, expected in (
            ("auto* sky = RE::Sky::GetSingleton();", True),
            ("const auto hour = CS_ENGINE_READ(RE::Sky::GetSingleton()->currentGameHour);", False),
            ("{ CaptureScope scope; auto* sky = RE::Sky::GetSingleton(); }", False),
            ("{ ThreadSide::ExpectGame(); } auto* sky = RE::Sky::GetSingleton();", True),
            ("{ auto* base = CS_ENGINE_READ(Root()); return Field<float>(base, 0x10); }", False),
            ("return Field<float>(base, 0x10);", True),
            ("// RE::Sky::GetSingleton()", False),
        ):
            with self.subTest(line=line):
                self.assertEqual(counted("reads", line), expected)

    def test_writes(self):
        for line, expected in (
            ("sky->ForceWeather(weather, true);", True),
            ('GameThread::Write("weather", [=] { sky->ForceWeather(weather, true); });', False),
            ('GameThread::Queue("weather", [=] { sky->ForceWeather(weather, true); });', False),
            ('void Set() { GameThread::ExpectWritable("weather"); sky->SetWeather(weather); }', False),
            ("calendar->gameHour->value = 3;", True),
            ("calendar->gameHour->value += 3;", True),
            ("calendar->timeScale->value++;", True),
            ("++RE::Calendar::GetSingleton()->daysPassed->value;", True),
            ("return calendar->gameHour->value == 3;", False),
            ("return calendar->gameHour->value + 3;", False),
        ):
            with self.subTest(line=line):
                self.assertEqual(counted("writes", line), expected)

    def test_holders(self):
        for line, expected in (
            ("struct A {\n RE::NiPointer<RE::NiNode> node;\n};", True),
            ("std::vector<RE::NiPointer<RE::NiNode>> held;", True),
            ("void F() {\n RE::NiPointer<RE::NiNode> node;\n}", False),
            ("void F() {\n static RE::NiPointer<RE::NiNode> node;\n}", True),
            ("void F() {\n const static RE::NiPointer<RE::NiNode> node;\n}", True),
            ("void F(RE::NiPointer<RE::NiNode> a_node);", False),
            ("using Held = RE::NiPointer<RE::NiNode>;", False),
        ):
            with self.subTest(line=line):
                self.assertEqual(counted("holders", line), expected)


if __name__ == "__main__":
    unittest.main()
