"""The C++ text helpers the source checkers share."""

import bisect
import re

RAW_PREFIX = re.compile(r"(?<!\w)(?:u8|[uUL])?\Z")
WORD_BEFORE = re.compile(r"(?<![\w'])\d[\w.']*\Z")


def strip_code(text):
    """The text with comments and string and character literals blanked (newlines kept, so offsets and lines still match)."""
    out = list(text)
    i, n = 0, len(text)

    def past(mark, start):
        at = text.find(mark, start)
        return n if at < 0 else at + len(mark)

    while i < n:
        c = text[i]
        end = None
        if text.startswith("//", i):
            end = past("\n", i)
        elif text.startswith("/*", i):
            end = past("*/", i + 2)
        elif text.startswith('R"', i) and RAW_PREFIX.search(text, max(0, i - 3), i):
            open_paren = text.find("(", i + 2)
            end = past(")" + text[i + 2 : open_paren] + '"', open_paren)
        if end is not None:
            out[i:end] = re.sub(r"[^\n]", " ", text[i:end])
            i = end
        elif c in "\"'":
            # A digit separator (1'000) is in a word that starts with a digit; a literal's prefix (L'a') does not.
            if c == "'" and WORD_BEFORE.search(text, max(0, i - 80), i):
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = j + 1 if j < n and text[j] == c else min(j, n)  # an unclosed one ends before the newline
            out[i:j] = re.sub(r"[^\n]", " ", text[i:j])  # a backslash can continue it on the next line
            i = j
        else:
            i += 1
    return "".join(out)


def matching(code, open_at):
    """The index past the bracket that closes the one at open_at, or the end of the code when none does."""
    opener, depth = code[open_at], 0
    closer = {"(": ")", "{": "}", "[": "]", "<": ">"}[opener]
    for i in range(open_at, len(code)):
        depth += (code[i] == opener) - (code[i] == closer)
        if depth == 0:
            return i + 1
    return len(code)


def split_top(text):
    """The text split at the commas outside every bracket."""
    parts, depth, start = [], 0, 0
    for i, c in enumerate(text):
        depth += (c in "([{") - (c in ")]}")
        if c == "," and depth == 0:
            parts.append(text[start:i].strip())
            start = i + 1
    return [*parts, text[start:].strip()]


def blocks_of(code):
    """Every brace pair as (open, close), by its open brace."""
    stack, pairs = [], []
    for m in re.finditer(r"[{}]", code):
        if m.group() == "{":
            stack.append(m.start())
        elif stack:
            pairs.append((stack.pop(), m.start()))
    return sorted(pairs)


def block_around(pairs, pos):
    """The innermost brace pair around pos, or None."""
    for i in range(bisect.bisect_left(pairs, (pos,)) - 1, -1, -1):
        if pairs[i][1] > pos:
            return pairs[i]
    return None


def sources(root, *folders, suffixes=(".cpp", ".h", ".hpp", ".inl")):
    """The path below root and the text of every C++ file in the folders."""
    for path in sorted(p for folder in folders for p in (root / folder).rglob("*")):
        if path.suffix in suffixes:
            yield path.relative_to(root).as_posix(), path.read_text(encoding="utf-8-sig", errors="replace")
