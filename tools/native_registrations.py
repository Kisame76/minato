#!/usr/bin/env python3
"""tools/native-registration-check.sh's guard of native methods: every `native` method of framework.jar's classes and
the boot jars must be registered in a real start (ART's -verbose:jni log, "[Registering JNI native method <method>]",
one line for each method a library's RegisterNatives binds) or exported by a guest library as its JNI name
(Java_<class>_<method>, with or without the mangled signature), or be listed in framework/unregistered-natives.txt.
A native that is neither throws UnsatisfiedLinkError at its first call, an Error that an app's `catch (Exception e)`
does not hold, so a method declared native in a taken AOSP file without its registration ends an app (the legacy
Camera's setDisplayOrientation once did).

framework/unregistered-natives.txt lists the intended ones, one method per line as ART prints it ("<return type>
<class>.<name>(<parameter types>)", nested classes with $), in groups: each group starts with its why, a comment line
"# gap: <what an app sees, where>", "# stays: <why no app reaches it>", "# as Android: <Android registers it nowhere
either>" or "# on load: <the library its class loads on first use, whose JNI_OnLoad binds them then>", which holds for
its lines up to the next blank line. The "on load" ones are bound, only never in a start, so they count apart from the
unregistered ones. Prints "unlisted <method>" for a native no line covers, "stale <method>" for a listed one that is
registered, exported or no longer a native, and "unexplained <method>" for a line outside a group; exits 1 if any.

Usage: native_registrations.py <jni log> <allowlist> --jar <jar>... --library <ELF .so>... [--lines]

With --lines it prints only the unlisted natives, one per line, for a group to take them.
"""
import re
import struct
import sys
import zipfile

ACC_NATIVE = 0x100
PRIMITIVES = {"B": "byte", "C": "char", "D": "double", "F": "float", "I": "int", "J": "long", "S": "short",
              "Z": "boolean", "V": "void"}
REGISTERED = re.compile(r"\[Registering JNI native method (.+)\]\s*$")
REASON = re.compile(r"^# (gap|stays|as Android|on load): *\S")


def type_names(descriptor):
    """The Java names of a descriptor's types, in order: "(I[Ljava/lang/String;)V" -> ["int", "java.lang.String[]",
    "void"]."""
    names, i = [], 0
    while i < len(descriptor):
        if descriptor[i] in "()":
            i += 1
            continue
        dims = 0
        while descriptor[i] == "[":
            dims, i = dims + 1, i + 1
        if descriptor[i] == "L":
            end = descriptor.index(";", i)
            name, i = descriptor[i + 1:end].replace("/", "."), end + 1
        else:
            name, i = PRIMITIVES[descriptor[i]], i + 1
        names.append(name + "[]" * dims)
    return names


def pretty(owner, name, descriptor):
    """ART's PrettyMethod: "void android.hardware.Camera.setDisplayOrientation(int)"."""
    names = type_names(descriptor)
    return f"{names[-1]} {owner.replace('/', '.')}.{name}({', '.join(names[:-1])})"


def mangle(text):
    """The JNI specification's short-name mangling."""
    out = []
    for ch in text:
        if ch == "/":
            out.append("_")
        elif ch == "_":
            out.append("_1")
        elif ch == ";":
            out.append("_2")
        elif ch == "[":
            out.append("_3")
        elif ch.isascii() and ch.isalnum():
            out.append(ch)
        else:
            out.append("_0%04x" % ord(ch))
    return "".join(out)


def natives_of(data):
    """(class, name, descriptor) of each native method of one class file."""
    if data[:4] != b"\xca\xfe\xba\xbe":
        return []
    count = struct.unpack(">H", data[8:10])[0]
    utf8, classes, offset, index = {}, {}, 10, 1
    while index < count:
        tag = data[offset]
        if tag == 1:
            length = struct.unpack(">H", data[offset + 1:offset + 3])[0]
            utf8[index] = data[offset + 3:offset + 3 + length].decode("utf-8", "replace")
            offset += 3 + length
        elif tag == 7:
            classes[index] = struct.unpack(">H", data[offset + 1:offset + 3])[0]
            offset += 3
        elif tag in (8, 16, 19, 20):
            offset += 3
        elif tag in (3, 4, 9, 10, 11, 12, 17, 18):
            offset += 5
        elif tag in (5, 6):
            offset += 9
            index += 1
        elif tag == 15:
            offset += 4
        else:
            raise ValueError(f"constant pool tag {tag}")
        index += 1
    this = utf8[classes[struct.unpack(">H", data[offset + 2:offset + 4])[0]]]
    interfaces = struct.unpack(">H", data[offset + 6:offset + 8])[0]
    offset += 8 + 2 * interfaces
    for table in ("fields", "methods"):
        members = struct.unpack(">H", data[offset:offset + 2])[0]
        offset += 2
        for _ in range(members):
            flags, name, descriptor, attributes = struct.unpack(">HHHH", data[offset:offset + 8])
            offset += 8
            for _ in range(attributes):
                offset += 6 + struct.unpack(">I", data[offset + 2:offset + 6])[0]
            if table == "methods" and flags & ACC_NATIVE:
                yield this, utf8[name], utf8[descriptor]


def exported_names(path):
    """The defined symbols of an ELF64 little-endian library's .dynsym."""
    with open(path, "rb") as handle:
        data = handle.read()
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ValueError(f"{path} is not an ELF64 little-endian file")
    shoff = struct.unpack("<Q", data[0x28:0x30])[0]
    shentsize, shnum = struct.unpack("<HH", data[0x3a:0x3e])
    sections = [struct.unpack("<IIQQQQIIQQ", data[shoff + i * shentsize:shoff + (i + 1) * shentsize])
                for i in range(shnum)]
    names = set()
    for _, kind, _, _, offset, size, link, _, _, entsize in sections:
        if kind != 11:  # SHT_DYNSYM
            continue
        strings = sections[link]
        for start in range(offset, offset + size, entsize):
            st_name, _, _, st_shndx = struct.unpack("<IBBH", data[start:start + 8])
            if st_shndx == 0:
                continue
            at = strings[4] + st_name
            names.add(data[at:data.index(b"\0", at)].decode("ascii", "replace"))
    return names


def main():
    args = sys.argv[1:]
    lines_only = "--lines" in args
    args = [a for a in args if a != "--lines"]
    log, allowlist, rest = args[0], args[1], args[2:]
    jars, libraries, kind = [], [], None
    for arg in rest:
        if arg in ("--jar", "--library"):
            kind = arg
        elif kind == "--jar":
            jars.append(arg)
        elif kind == "--library":
            libraries.append(arg)
    # A class in two jars is the first jar's, as the boot class path's order makes it.
    natives, taken = {}, set()
    for jar in jars:
        with zipfile.ZipFile(jar) as archive:
            entries = [e for e in archive.namelist() if e.endswith(".class") and e not in taken]
            for entry in entries:
                for owner, name, descriptor in natives_of(archive.read(entry)):
                    natives[(owner, name, descriptor)] = pretty(owner, name, descriptor)
            taken.update(entries)
    registered = set()
    with open(log, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            match = REGISTERED.search(line)
            if match:
                registered.add(match.group(1).strip())
    if not registered:
        print(f"FAIL  {log} holds no registration: was the start run with -verbose:jni?")
        return 1
    exported = set()
    for library in libraries:
        exported.update(n for n in exported_names(library) if n.startswith("Java_"))
    bound = set()
    for (owner, name, descriptor), method in natives.items():
        short = f"Java_{mangle(owner)}_{mangle(name)}"
        long_ = f"{short}__{mangle(descriptor[1:descriptor.index(')')])}"
        if method in registered or short in exported or long_ in exported:
            bound.add(method)
    listed, on_load, unexplained, why = set(), set(), [], None
    with open(allowlist, encoding="utf-8") as handle:
        for line in handle:
            text = line.strip()
            if not text:
                why = None
            elif text.startswith("#"):
                why = REASON.match(text) or why
            else:
                listed.add(text)
                if why is None:
                    unexplained.append(text)
                elif why.group(1) == "on load":
                    on_load.add(text)
    unbound = sorted(set(natives.values()) - bound)
    unlisted = [m for m in unbound if m not in listed]
    if lines_only:
        for method in unlisted:
            print(method)
        return 0
    for method in unlisted:
        print(f"unlisted {method}")
    all_natives = set(natives.values())
    stale = sorted(m for m in listed if m in bound or m not in all_natives)
    for method in stale:
        print(f"stale {method}")
    for line in unexplained:
        print(f"unexplained {line}")
    loaded = sum(1 for m in unbound if m in on_load)
    print(f"natives: {len(natives)}, registered {len(registered)}, exported {len(exported)}, bound on load {loaded}, "
          f"unregistered {len(unbound) - loaded} (listed {len(unbound) - loaded - len(unlisted)})")
    return 1 if unlisted or stale or unexplained else 0


if __name__ == "__main__":
    sys.exit(main())
