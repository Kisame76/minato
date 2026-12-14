#!/usr/bin/env python3
"""Writes runtime/src/bionic_log_formats.h: every format an app process's async-safe logging can be handed by bionic's
libc, its fd tracker (libfdtrack), its linker and ART's signal chain (libsigchain), so that the runtime can name a
write to stderr by its format's number alone, never by its text (the fault-history line).

Scans bionic's libc/, libfdtrack/ and linker/ and ART's sigchainlib/ for the calls whose text can reach stderr:
  async_safe_format_log(priority, tag, format, ...)   writev(2, {tag, ": ", msg, "\\n"}) when logd does not connect
  async_safe_write_log(priority, tag, msg)            the same, a literal message
  async_safe_fatal(format, ...), async_safe_fatal_no_abort(format, ...)
                                                      writev(2, {msg, "\\n"}) and then the log write with tag "libc"
  __fortify_fatal(format, ...)                        the same with the prefix "FORTIFY: "
  DL_WARN(format, ...) (linker/)                      async_safe_format_log with the tag "linker"
  LogError(format, ...) (sigchainlib/)                async_safe_format_log with the tag "libsigchain"
  fatal(format, ...) (sigchainlib/)                   async_safe_fatal
A format whose argument is not a string literal (adjacent literals and the <inttypes.h> PRI macros allowed) is left
out, as are the tests and sigchainlib's sigchain_fake.cc (built only into tools, never into an app process). Same
format, same tag and same kind: one entry, the first site's. Order: libc's first, so that its numbers stay as they
were before the other folders came in, then libfdtrack's, the linker's and sigchainlib's; in each by file, then by
position.

Python 3.9. Usage: tools/gen-bionic-log-formats.py build/sources/bionic runtime/src/bionic_log_formats.h <revision>
build/sources/art <art revision> (the revisions as THIRD_PARTY.md lists platform/bionic and platform/art).
"""
import os
import re
import sys

CALLS = {
    "async_safe_format_log": ("log", 1, 2),     # (kind, tag: its argument's index or the literal tag, format argument)
    "async_safe_write_log": ("log", 1, 2),
    "async_safe_fatal": ("fatal", None, 0),
    "async_safe_fatal_no_abort": ("fatal", None, 0),
    "__fortify_fatal": ("fortify", None, 0),
}
# A folder's own macros over async_safe_*, which take the format first.
MACROS = {
    "linker": {"DL_WARN": ("log", "linker", 0)},
    "sigchainlib": {"LogError": ("log", "libsigchain", 0), "fatal": ("fatal", None, 0)},
}
SKIPPED = ("sigchain_fake.cc",)
PRI = {"PRId64": "ld", "PRIi64": "li", "PRIu64": "lu", "PRIx64": "lx", "PRIX64": "lX", "PRIo64": "lo",
       "PRId32": "d", "PRIi32": "i", "PRIu32": "u", "PRIx32": "x", "PRIX32": "X",
       "PRIdPTR": "ld", "PRIuPTR": "lu", "PRIxPTR": "lx", "PRIXPTR": "lX"}
ESCAPES = {"n": "\n", "t": "\t", "\\": "\\", '"': '"', "'": "'", "0": "\0", "r": "\r"}


def strip_comments(text):
    """The text with comments blanked (lengths kept), strings left alone."""
    out = []
    index = 0
    while index < len(text):
        two = text[index:index + 2]
        if two == "//":
            end = text.find("\n", index)
            end = len(text) if end < 0 else end
            out.append(" " * (end - index))
            index = end
        elif two == "/*":
            end = text.find("*/", index + 2)
            end = len(text) if end < 0 else end + 2
            out.append(re.sub(r"[^\n]", " ", text[index:end]))
            index = end
        elif text[index] in "\"'":
            quote = text[index]
            end = index + 1
            while end < len(text) and text[end] != quote:
                end += 2 if text[end] == "\\" else 1
            out.append(text[index:end + 1])
            index = end + 1
        else:
            out.append(text[index])
            index += 1
    return "".join(out)


def arguments(text, start):
    """The top-level arguments of the call whose '(' is at text[start - 1], or None."""
    depth, index, begin, found = 0, start, start, []
    while index < len(text):
        char = text[index]
        if char in "\"'":
            end = index + 1
            while end < len(text) and text[end] != char:
                end += 2 if text[end] == "\\" else 1
            index = end + 1
            continue
        if char in "([{":
            depth += 1
        elif char in ")]}":
            if depth == 0:
                found.append(text[begin:index].strip())
                return found
            depth -= 1
        elif char == "," and depth == 0:
            found.append(text[begin:index].strip())
            begin = index + 1
        index += 1
    return None


def literal(argument):
    """The string an argument of adjacent literals and PRI macros spells, or None."""
    text, index, parts = argument.strip(), 0, []
    if not text:
        return None
    while index < len(text):
        if text[index].isspace():
            index += 1
            continue
        if text[index] == '"':
            end, value = index + 1, []
            while end < len(text) and text[end] != '"':
                if text[end] == "\\":
                    nxt = text[end + 1]
                    if nxt == "x":
                        digits = re.match(r"[0-9a-fA-F]+", text[end + 2:]).group(0)
                        value.append(chr(int(digits, 16)))
                        end += 2 + len(digits)
                        continue
                    value.append(ESCAPES.get(nxt, nxt))
                    end += 2
                    continue
                value.append(text[end])
                end += 1
            parts.append("".join(value))
            index = end + 1
            continue
        found = re.match(r"[A-Za-z_][A-Za-z0-9_]*", text[index:])
        if found and found.group(0) in PRI:
            parts.append(PRI[found.group(0)])
            index += len(found.group(0))
            continue
        return None
    return "".join(parts)


def c_string(text):
    out = []
    for char in text:
        if char == "\\":
            out.append("\\\\")
        elif char == '"':
            out.append('\\"')
        elif char == "\n":
            out.append("\\n")
        elif char == "\t":
            out.append("\\t")
        elif ord(char) < 32 or ord(char) > 126:
            out.append("\\x%02x" % ord(char))
        else:
            out.append(char)
    return "".join(out)


def pieces(text, width):
    """`text` as C literals of at most `width` characters each, never splitting an escape."""
    escaped = c_string(text)
    tokens = re.findall(r"\\x[0-9a-f]{2}|\\.|.", escaped)
    lines, current = [], ""
    for token in tokens:
        if len(current) + len(token) > width:
            lines.append(current)
            current = ""
        current += token
    lines.append(current)
    return ['"%s"' % line for line in lines]


def scan(root, label, entries, seen):
    """Adds the formats of the files under `root` (named as `label`/<path>) to `entries`."""
    calls = dict(CALLS)
    calls.update(MACROS.get(os.path.basename(root), {}))
    pattern = re.compile(r"\b(" + "|".join(calls) + r")\s*\(")
    for folder, folders, files in sorted(os.walk(root)):
        folders.sort()
        for name in sorted(files):
            if not name.endswith((".c", ".cc", ".cpp", ".h")) or name in SKIPPED:
                continue
            if re.search(r"_test\.(c|cc|cpp)$", name):
                continue
            path = os.path.join(folder, name)
            relative = os.path.join(label, os.path.relpath(path, root))
            with open(path, encoding="utf-8", errors="replace") as handle:
                text = strip_comments(handle.read())
            for call in pattern.finditer(text):
                # A definition or declaration of the function itself, not a call.
                before = text[max(0, call.start() - 40):call.start()]
                if re.search(r"(void|int)\s*$", before):
                    continue
                kind, tag_at, format_at = calls[call.group(1)]
                found = arguments(text, call.end())
                if found is None or len(found) <= format_at:
                    continue
                fmt = literal(found[format_at])
                if fmt is None:
                    continue
                if isinstance(tag_at, int):
                    tag = literal(found[tag_at])
                else:
                    tag = tag_at
                if kind == "fortify":
                    kind, fmt = "fatal", "FORTIFY: " + fmt
                key = (tag, kind, fmt)
                if key in seen:
                    continue
                seen.add(key)
                line = text.count("\n", 0, call.start()) + 1
                entries.append((tag, kind, fmt, "%s:%d" % (relative, line)))


def main():
    source, output, revision, art, art_revision = sys.argv[1:6]
    entries, seen = [], set()
    for folder in ("libc", "libfdtrack", "linker"):
        scan(os.path.join(source, folder), folder, entries, seen)
    scan(os.path.join(art, "sigchainlib"), "art/sigchainlib", entries, seen)
    lines = [
        "// Generated by tools/gen-bionic-log-formats.py from bionic's libc, libfdtrack and linker (platform/bionic"
        " %s)" % revision,
        "// and ART's sigchainlib (platform/art %s); do not edit by hand. Every format they hand to" % art_revision,
        "// async_safe_format_log, async_safe_write_log, async_safe_fatal(_no_abort) and __fortify_fatal (with its",
        "// \"FORTIFY: \" prefix), the linker's DL_WARN and libsigchain's LogError and fatal as a string literal, once",
        "// per tag, kind and format: libc's first, then libfdtrack's, the linker's and libsigchain's, "
        "each by file and",
        "// position. A write to stderr is named by its entry's number (index + 1), never by its text (crash_report.h",
        "// classify_stderr_write). Formats are bionic's (BSD-style and Apache-2.0) and ART's (Apache-2.0),",
        "// THIRD_PARTY.md.",
        "#pragma once",
        "",
        "namespace apkrt::crash {",
        "",
        "struct BionicLogFormat {",
        "    const char *tag;     // the literal tag, nullptr for any (a fatal's, or a tag that is not a literal)",
        "    bool fatal;          // written as {msg, \"\\n\"} before the log write",
        "    const char *format;",
        "};",
        "",
        "inline constexpr BionicLogFormat bionic_log_formats[] = {",
    ]
    for number, (tag, kind, fmt, where) in enumerate(entries, 1):
        lines.append("    // %d: %s" % (number, where))
        tag_text = '"%s"' % c_string(tag) if tag is not None else "nullptr"
        head = "    {%s, %s, " % (tag_text, "true" if kind == "fatal" else "false")
        literals = pieces(fmt, 100 - len(head))
        if len(literals) == 1 and len(head) + len(literals[0]) + 2 <= 120:
            lines.append(head + literals[0] + "},")
        else:
            lines.append(head.rstrip())
            for literal_line in literals[:-1]:
                lines.append("     " + literal_line)
            lines.append("     " + literals[-1] + "},")
    lines += ["};", "", "}  // namespace apkrt::crash", ""]
    with open(output, "w") as handle:
        handle.write("\n".join(lines))
    tags = sorted({tag for tag, _, _, _ in entries if tag is not None})
    fatal = sum(1 for entry in entries if entry[1] == "fatal")
    print("%d formats (%d fatal), tags: %s" % (len(entries), fatal, " ".join(tags)))


if __name__ == "__main__":
    main()
