#!/usr/bin/env python3
"""Compare the constants that C++ and the shaders both write down: offsets, flags, sizes and limits of what one side makes and the other reads.

A compiler sees only its own side, so a number changed on one of them builds and draws wrong. This check reads both. It compares a scalar
shader constant, or a define, with what the comment on its line, or on a line of its own right above, says it mirrors:

    static const uint Segments = 64;             // Mirrors RealRain::kLayerSegments
    static const uint kDCLFRecordTextures = 224; // Mirrors offsetof(DrawBindings, textures)

Also sizeof(T), an enumerator with its scope, and a sum or product of them. A size or an offset is what a static_assert in src/ says it is,
with == and a number, so the C++ compiler has checked it. A name needs as much of its scope as tells it from others of other values.
A shader file that a C++ file includes is one declaration for both, so its constants are the C++ side's and are compared with nothing.

These are errors, so that no copy leaves the check without a word:

- a comment names something that src/ doesn't have, or that has no value this script can work out;
- a comment belongs to no constant this script reads: vectors, arrays, structs and functions are not compared;
- a shader constant has no comment but the name of a C++ constant (or of its byte offset, kNameOffset or kNameWord), and starts with k and
  a capital. LOCAL lists the names that only happen to be the same.

Exit code 0 when every pair agrees.

Usage:
  python tools/check-shader-constants.py [--verbose]
"""

import argparse
import ast
import math
import operator
import re
import struct
import sys
from bisect import bisect_right
from collections import defaultdict
from pathlib import Path
from typing import NamedTuple

from cpp_code import matching, split_top, strip_code

ROOT = Path(__file__).resolve().parents[1]

# The build copies a library's shaders here. Their constants are the library's own.
LIBRARY = ROOT / "package/Shaders/ORGModuleServices"
# A shader file's names for values of its own, which C++ uses for something else, and what they are.
LOCAL = {
    "ContentsReduce.cs.hlsl": {"kGroup": "its own numthreads"},
    "FrameValuesScatterCS.hlsl": {"kThreads": "its own numthreads"},
    "GrassCullCS.hlsl": {"kPi": "pi"},
    "GrassIndicesCS.hlsl": {"kThreads": "its own numthreads"},
}

HLSL_CONSTANT = re.compile(r"\bstatic\s+const\s+(?:uint|int|float|half|bool|min16float|min16uint|uint16_t|float16_t)\s+(\w+\s*=[^;{]*);")
HLSL_DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)[ \t]+([^\n]+)$", re.M)
HLSL_DEFAULT = re.compile(r"^[ \t]*#[ \t]*ifndef[ \t]+(\w+)", re.M)
CPP_CONSTANT = re.compile(r"\bconstexpr\s+(?:static\s+|inline\s+)*(?:const\s+)?[\w:]+(?:\s*<[^<>;=]*>)?\s+(\w+\s*(?:=|\{)[^;]*);|\bstatic\s+const\s+(?:std::)?\w+\s+(\w+\s*=[^;]*);")
CPP_SCOPE = re.compile(r"\bnamespace\s+([\w:]+)\s*$|\b(?:struct|class|union)\s+(?:\w+\([^()]*\)\s+)?(\w+)[^;(){}=]*$|\benum\s+(?:class\s+|struct\s+)?(\w*)[^;(){}=]*$")
CPP_NAME = r"(?:(?:\w+::)+\w+|k[A-Z]\w*|[A-Z][A-Z0-9]*_[A-Z0-9_]+)\b(?!\(|::)"
CPP_TERM = rf"(?:(?:sizeof|offsetof)\([\w:, ]+\)|{CPP_NAME})"
MIRRORS = re.compile(rf"\bMirrors[ \t]+({CPP_TERM}(?:[ \t]*[-+*/][ \t]*(?:\d+\b|{CPP_TERM}))*)")
SHADER_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"\n]+\.hlsli)"', re.M)
STATIC_ASSERT = re.compile(r"\bstatic_assert\s*\(")
LAYOUT_FACT = re.compile(r"\s*\(*\s*(sizeof|offsetof)\s*\(\s*([\w:]+)\s*(?:,\s*([\w.\[\]]+)\s*)?\)\s*==\s*([^=]+?)\s*\Z", re.S)
SHARED_NAME = re.compile(r"k[A-Z]\w*\Z")


BUILTIN_SIZES = {"uint8_t": 1, "int8_t": 1, "uint16_t": 2, "int16_t": 2, "uint32_t": 4, "int32_t": 4, "float": 4, "uint64_t": 8, "int64_t": 8,
                 "double": 8, "float2": 8, "float3": 12, "float4": 16, "float4x4": 64}


class Constant(NamedTuple):
    name: str  # with its scopes in C++
    text: str
    path: Path
    line: int


def declarators(text):
    """(name, expression) of each `name = value` or `name{ value }` in a declaration."""
    for part in split_top(text):
        if match := re.match(r"\s*(\w+)\s*(?:=\s*(.+)|\{(.*)\})\s*\Z", part, re.S):
            yield match[1], (match[2] or match[3] or "0").strip()


def line_of(text, at):
    return text.count("\n", 0, at) + 1


def shader_include(includer, name):
    """The shader file a C++ file includes: next to it, or below one of the shader folders the build adds to the include path."""
    folders = [includer.parent, ROOT / "package/Shaders", *sorted(ROOT.glob("features/*/Shaders"))]
    return next((file.resolve() for folder in folders if (file := folder / name).exists()), includer.parent / name)


def read_cpp(path):
    """A C++ file's constants, those of the shader files it includes, and the sizes and offsets its static_asserts state:
    ((sizeof or offsetof, field, scoped type), number)."""
    source = path.read_text(encoding="utf-8", errors="replace")
    code = strip_code(source)
    code = re.sub(r"^[ \t]*#[^\n]*(?:\\\n[^\n]*)*", lambda match: re.sub(r"[^\n]", " ", match[0]), code, flags=re.M)
    constants, facts = [], []
    # Each position's scopes, from the text in front of every opening brace.
    scopes, changes, start = [], [(0, "")], 0
    for match in re.finditer(r"[{};]", code):
        at, c = match.start(), match[0]
        if c == "{":
            head = CPP_SCOPE.search(code, start, at)
            name = next((group for group in head.groups() if group), "") if head else ""
            if head and head[3] is not None:
                constants += enumerators(code, at, "::".join([*filter(None, scopes), *filter(None, [name])]), path)
            scopes.append(name)
        elif c == "}" and scopes:
            scopes.pop()
        if c != ";":
            changes.append((at, "::".join(filter(None, scopes))))
        start = at + 1
    positions = [at for at, _ in changes]

    def scope_at(at):
        return changes[bisect_right(positions, at) - 1][1]

    for match in CPP_CONSTANT.finditer(code):
        scope = scope_at(match.start())
        for name, text in declarators(match[1] or match[2]):
            constants.append(Constant(f"{scope}::{name}" if scope else name, text, path, line_of(code, match.start())))

    # A shader file's own includes are for the shader compiler: its C++ includer has their contents already.
    for match in SHADER_INCLUDE.finditer(source) if path.suffix != ".hlsli" else ():
        # By line, since stripped code has its lines but not its columns.
        line = line_of(source, match.start())
        scope = scope_at(sum(len(text) + 1 for text in code.split("\n")[: line - 1]))
        for constant in read_cpp(shader_include(path, match[1]))[0]:
            constants.append(constant._replace(name=f"{scope}::{constant.name}" if scope else constant.name))

    for match in STATIC_ASSERT.finditer(code):
        condition = split_top(code[match.end() : matching(code, match.end() - 1) - 1])[0]
        if "||" in condition:
            continue
        for part in condition.split("&&"):
            if fact := LAYOUT_FACT.match(part):
                scope = scope_at(match.start())
                owner = f"{scope}::{fact[2]}" if scope else fact[2]
                facts.append(((fact[1], fact[3], owner), Constant(f"{scope}::{fact[1]}", fact[4], path, line_of(code, match.start()))))
    return constants, facts


def enumerators(code, brace, scope, path):
    end = code.find("}", brace)
    previous = None
    for part in split_top(code[brace + 1 : end]):
        match = re.match(r"\s*(\w+)\s*(?:=\s*(.+))?\s*\Z", part, re.S)
        if not match:
            continue
        name, text = f"{scope}::{match[1]}" if scope else match[1], match[2]
        text = text or (f"({previous}) + 1" if previous else "0")
        yield Constant(name, text, path, line_of(code, brace))
        previous = match[1]


class Marker(NamedTuple):
    mirrors: str  # what it says the constant mirrors
    path: Path
    line: int


def read_hlsl(path):
    """A shader file's constants, each with the marker that belongs to it or None, and all of the file's markers."""
    source = path.read_text(encoding="utf-8", errors="replace")
    code = strip_code(source)
    code_lines = code.splitlines()
    markers = {}
    for match in MIRRORS.finditer(source):
        if not code[match.start() : match.end()].strip():  # in a comment
            markers.setdefault(line_of(source, match.start()), []).append(Marker(match[1], path, line_of(source, match.start())))

    def marker(line):
        """The marker at a constant's line, or in a comment right above it."""
        own = markers.get(line)
        above = markers.get(line - 1) if line > 1 and not code_lines[line - 2].strip() else None
        return (own or above or [None])[0]

    constants = []
    for match in HLSL_CONSTANT.finditer(code):
        line = line_of(code, match.start())
        constants += [(Constant(name, text, path, line), marker(line)) for name, text in declarators(match[1])]
    defaults = set(HLSL_DEFAULT.findall(code))
    for match in HLSL_DEFINE.finditer(code):
        line = line_of(code, match.start())
        # A default that C++ overrides with a define is no copy, unless its comment says so.
        if marker(line) or match[1] not in defaults:
            constants.append((Constant(match[1], match[2].strip(), path, line), marker(line)))
    return constants, [marker for of_line in markers.values() for marker in of_line]


class Unknown(Exception):
    pass


FUNCTIONS = {
    "std__popcount": lambda v: bin(v).count("1"), "std__bit_width": lambda v: v.bit_length(), "std__to_underlying": lambda v: v,
    "std__max": max, "std__min": min, "max": max, "min": min,
    "cast_to_other": operator.index,  # a static_cast to an enum or an alias: an integer keeps its value, and a float has none here
}
CASTS = r"(?:std::)?u?int(?:8|16|32|64)?_t|(?:std::)?size_t|uint|int|float|double|unsigned|bool"


def cast(type_name, value):
    """The number as the type holds it."""
    name = type_name.removeprefix("std::")
    if name in ("float", "double"):
        return float(value)
    if name == "bool":
        return int(value != 0)
    bits = 64 if name == "size_t" else int(re.search(r"\d+|$", name)[0] or 32)
    value = int(value) % (1 << bits)
    return value - (1 << bits) if name.startswith("int") and value >> (bits - 1) else value


def divide(a, b):
    """The quotient of two integers, rounded toward zero as in C++ and HLSL."""
    return abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)


class Evaluator:
    def __init__(self, resolve, layout=None):
        self.resolve = resolve
        self.layout = layout or {}
        self.values = {}

    def value(self, constant):
        """The constant's value. Unknown when it is not a number this script can work out."""
        if constant not in self.values:
            self.values[constant] = None  # a constant that needs itself has no value
            try:
                self.values[constant] = self.evaluate(constant)
            except (Unknown, SyntaxError, ValueError, TypeError, ZeroDivisionError, OverflowError):
                pass
        if self.values[constant] is None:
            raise Unknown
        return self.values[constant]

    def evaluate(self, constant):
        text = re.sub(r"(?<=[0-9a-fA-F])'(?=[0-9a-fA-F])", "", constant.text)
        text = re.sub(r"\b(0[xX][0-9a-fA-F]+|\d+)[uUlLzZ]+\b", r"\1", text)
        text = re.sub(r"(\d\.\d*|\.\d+|\b\d+[eE][-+]?\d+)[fFhH]\b", r"\1", text)
        # Every form of a cast becomes a call of its type.
        text = re.sub(r"\bstatic_cast\s*<\s*([^<>]*?)\s*>", lambda match: match[1] if re.fullmatch(CASTS, match[1]) else "cast_to_other", text)
        text = re.sub(r"\b(sizeof|offsetof)\s*\(\s*([\w:]+)\s*(?:,\s*([\w.\[\]]+)\s*)?\)", lambda match: str(self.layout_value(*match.groups())), text)
        text = re.sub(rf"\(\s*({CASTS})\s*\)\s*(?=\()", r"\1", text)
        text = re.sub(rf"\(\s*({CASTS})\s*\)\s*([\w.:]+)", r"\1(\2)", text)
        text = re.sub(rf"\b({CASTS})\s*\{{([^{{}}]*)\}}", r"\1(\2)", text)
        text = text.replace("::", "__").replace("&&", " and ").replace("||", " or ").replace("\n", " ").strip()
        if "?" in text:
            raise Unknown
        return self.node(ast.parse(text, mode="eval").body, constant)

    def layout_value(self, kind, type_name, field):
        short = type_name.rsplit("::", 1)[-1]
        if kind == "sizeof" and short in BUILTIN_SIZES:
            return BUILTIN_SIZES[short]
        # A name that two structs share needs as much of its scope as tells them apart.
        numbers = [number for owner, number in self.layout.get((kind, field), []) if f"::{owner}".endswith(f"::{type_name}")]
        return self.value(only_value(self, numbers))

    def node(self, node, constant):
        if isinstance(node, ast.Constant) and isinstance(node.value, (int, float)):
            return node.value
        if isinstance(node, ast.Name):
            if node.id in ("true", "false"):
                return int(node.id == "true")
            return self.value(self.resolve(node.id.replace("__", "::"), constant))
        if isinstance(node, ast.UnaryOp):
            value = self.node(node.operand, constant)
            return {ast.USub: lambda: -value, ast.UAdd: lambda: value, ast.Invert: lambda: ~value & 0xFFFFFFFF, ast.Not: lambda: int(not value)}[type(node.op)]()
        if isinstance(node, ast.BinOp):
            a, b = self.node(node.left, constant), self.node(node.right, constant)
            whole = isinstance(a, int) and isinstance(b, int)
            operators = {
                ast.Add: lambda: a + b, ast.Sub: lambda: a - b, ast.Mult: lambda: a * b, ast.Div: lambda: divide(a, b) if whole else a / b,
                ast.Mod: lambda: a - b * divide(a, b) if whole else math.fmod(a, b),
                ast.LShift: lambda: a << b, ast.RShift: lambda: a >> b, ast.BitOr: lambda: a | b, ast.BitAnd: lambda: a & b, ast.BitXor: lambda: a ^ b,
            }
            if type(node.op) in operators:
                return operators[type(node.op)]()
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and not node.keywords:
            name, values = node.func.id, [self.node(argument, constant) for argument in node.args]
            if name in FUNCTIONS:
                return FUNCTIONS[name](*values)
            if re.fullmatch(CASTS, name.replace("__", "::")):
                return cast(name.replace("__", "::"), *values)
        raise Unknown


def same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return struct.pack("f", a) == struct.pack("f", b)
    return a & 0xFFFFFFFF == b & 0xFFFFFFFF


def only_value(evaluator, constants):
    """The one value the constants share. Unknown when one has none, or they differ."""
    values = [evaluator.value(constant) for constant in constants]
    if not values or any(not same(value, values[0]) for value in values):
        raise Unknown
    return constants[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--verbose", action="store_true", help="list the pairs")
    args = parser.parse_args()

    cpp_by_name, layout = defaultdict(list), defaultdict(list)
    for path in sorted((ROOT / "src").rglob("*")):
        if path.suffix in (".h", ".cpp", ".inl", ".hpp"):
            constants, facts = read_cpp(path)
            for constant in constants:
                cpp_by_name[constant.name.rsplit("::", 1)[-1]].append(constant)
            for (kind, field, owner), number in facts:
                layout[(kind, field)].append((owner, number))

    def named(name):
        """The C++ constants a name with some of its scopes means."""
        return [constant for constant in cpp_by_name[name.rsplit("::", 1)[-1]] if f"::{constant.name}".endswith(f"::{name}")]

    def resolve_cpp(name, user):
        scopes = user.name.split("::")[:-1]
        while True:
            full = "::".join([*scopes, name])
            if found := [constant for constant in cpp_by_name[name.rsplit("::", 1)[-1]] if constant.name == full and constant != user]:
                return next((constant for constant in found if constant.path == user.path), found[0])
            if not scopes:
                return only_value(cpp_values, [constant for constant in named(name) if constant != user])
            scopes.pop()

    shared = {constant.path for found in cpp_by_name.values() for constant in found}
    hlsl, hlsl_by_name, markers = [], defaultdict(list), []
    roots = [ROOT / "package/Shaders", *sorted((ROOT / "features").glob("*/Shaders"))]
    for path in sorted(path for root in roots for path in root.rglob("*") if path.suffix in (".hlsl", ".hlsli") and LIBRARY not in path.parents):
        constants, file_markers = read_hlsl(path)
        if path.resolve() not in shared:
            hlsl += constants
        markers += file_markers
        for constant, _ in constants:
            hlsl_by_name[constant.name].append(constant)

    def resolve_hlsl(name, user):
        found = [constant for constant in hlsl_by_name[name.rsplit("::", 1)[-1]] if constant != user]
        return only_value(hlsl_values, [constant for constant in found if constant.path == user.path] or found)

    cpp_values, hlsl_values = Evaluator(resolve_cpp, layout), Evaluator(resolve_hlsl)

    def where(constant):
        return f"{constant.path.relative_to(ROOT).as_posix()}:{constant.line}"

    def same_name(name):
        """The C++ constants of a shader constant's name, or of the byte offset it stands for."""
        return cpp_by_name.get(name) or cpp_by_name.get(f"{name}Offset") or cpp_by_name.get(f"{name}Word")

    def partners_of(constant, mirrors):
        """The C++ constants a shader constant has to agree with."""
        if not re.fullmatch(r"[\w:]+", mirrors):
            return [Constant(mirrors, mirrors, constant.path, constant.line)]  # an expression, which the C++ side's evaluator works out
        return named(mirrors)

    used = {marker for _, marker in hlsl if marker}
    errors = [f"{where(marker)}: \"Mirrors {marker.mirrors}\" belongs to no scalar constant, so nothing compares it" for marker in markers if marker not in used]
    pairs, used_local = 0, set()
    for constant, marker in hlsl:
        label = f"{where(constant)}: {constant.name}"
        if not marker:
            if not SHARED_NAME.match(constant.name) or not (cpp := same_name(constant.name)):
                continue
            if constant.name in LOCAL.get(constant.path.name, ()):
                used_local.add((constant.path.name, constant.name))
            else:
                errors.append(f"{label} has the name of {cpp[0].name} ({where(cpp[0])}). Say \"// Mirrors\" and what it copies, or list it in LOCAL")
            continue
        mirrors = marker.mirrors
        partners = partners_of(constant, mirrors)
        if not partners:
            errors.append(f"{label} mirrors {mirrors}, which is no constant in src/")
            continue
        try:
            value = hlsl_values.value(constant)
            theirs = [(partner, cpp_values.value(partner)) for partner in partners]
        except Unknown:
            errors.append(f"{label} or its C++ side ({mirrors}) has no value this script can work out")
            continue
        different = [f"{partner.name} = {other} ({where(partner)})" for partner, other in theirs if not same(value, other)]
        if different and len(different) < len(theirs):
            errors.append(f"{label} = {value}: C++ has several of this name with other values, so write which one it mirrors: {'; '.join(different)}")
        elif different:
            errors.append(f"{label} = {value}, but {'; '.join(different)}")
        else:
            pairs += 1
            if args.verbose:
                print(f"{label} = {value}: {', '.join(partner.name for partner in partners)}")
    for file, name in sorted({(file, name) for file, names in LOCAL.items() for name in names} - used_local):
        errors.append(f"LOCAL has {file}'s {name}, which is no longer a name on both sides")

    for error in errors:
        print(error)
    print(f"{pairs} shader constants compared with C++, {len(errors)} errors")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
