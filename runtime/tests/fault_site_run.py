#!/usr/bin/env python3
"""A guest's fatal fault in its own library, as a real session reports it: apk-run runs the fixture fault-site-test,
which reads byte 0x1087b through a NULL base ("null", libfault-site.c) and through x18 = 0 ("x18",
libfault-site-x18.S), so the process ends with SIGSEGV at 0x1087b in libfault-site.so.
  - With MINATO_LOADER_LOG set, as a real session sets it: stderr holds ONE fault-site line, "E/apkrt: fault-site
    SIGSEGV lib other pc +0x<offset> lr ... far 0x1087b x18 0x<x18> zero <registers> far-in <registers>
    rewritten-words <n> form <form> base-is <class> base-from <origin> heap-window <base> va=<MiB> vahole=<MiB> regs
    x0=0x.. ... x30=0x.. sp=0x.. sp-main <bytes>/<size>", whose pc offset lies in the function that loads (for "x18"
    exactly its second word,
    the load), whose zero list holds the base register and far-in list the index register, and whose form names them
    with their values: base x0=0x0, index x1=0x1087b, the base classed "null" and from "none" ("-" and "-" for "x18",
    whose word is a branch). "returned" reads a 64-bit field at +0x408 through a number lseek returned (0x10470): far
    0x10878, form "load simd unsigned-offset base x<n>=0x10470 imm 0x408", base-from "syscall 62 age <n> thread
    same (ring wrapped <n>)" (lseek is Linux arm64's 62), as the runtime kept its return; "sized" the same through
    fstat's st_size of a file of 0x10470 bytes: "syscall 80 st_size age <n> thread same (ring wrapped <n>)". The other
    modes' base-from is "none (ring wrapped <n>)". No ART runs here,
    so heap-window is "-". regs lists x0..x30 and sp, x0 and x1 as the form has them (for "x18": x0 = 0x1087b). For
    "x18" also x18 0x0 and at least the two rewritten words of the function's page (its two words on x18 branch to
    islands). va and vahole, the address space at the fault, are not 0. Every mode faults on the program's main
    thread, so the line ends with sp-main: sp's bytes above the main stack's guard, more than 0 and less than its size.
    The library is "other": never its name.
  - The line's x18 is the hardware register, gx18 the guest's x18 as the signal path resolves it, with where it
    came from (slot11, or rename in a (c) range): "x18" gives gx18 0, "gx18" (the guest's x18 set to 0x5a5a0000, a
    read through a NULL base in x0 with index x1) gives gx18 0x5a5a0000 from slot11, whatever the hardware x18 is.
  - With the flag, ONE fault-history line follows every fault-site line: "E/apkrt: fault-history lib other sites x18
    <islands> tp <reads>/<writes> svc <n> hooks <n> branch-words <n> phdr-walk <calls>[ in|all|stopped <k>/<n> <object>]
    lib-file open <n> read <calls>/<bytes> map <n> apk open <n> read <calls>/<bytes> map <n> recent <shown>/<upto>[
    after <n>][ handler <n>]: <events>", phdr-walk from ld-android.so's dl_iterate_phdr. libfault-site.so's two words on
    x18 are islands, so x18 is at least 1 and branch-words at least 2. recent shows the thread's last syscalls before
    the fault, one slot for a run of the same call, each "<number>[@<class>]=<result>[*<calls>]"; <shown> counts the
    calls of the slots shown, all <upto> of them unless the line holds 255 slots or is full (8 KiB, the newest kept).
    " handler <n>" only where the app's own handler had the fault ("chained", "abort", "twice", "crash"): its calls,
    at least 1 (its line), which the history leaves out, so no mode has " after <n>". "history" first opens
    /proc/self/maps, a /dev file that is not there, the library's own file (a copy at /data/local/tmp/lib-copy) and
    an APK it makes: its last 17 events are those calls with their classes, lib-file "open 1 read 1/64 map 1" and apk
    "open 1 read 1/16 map 1"; the other modes open neither.
  - Without it (the fixture harness): no fault-site line and no fault-history line.
  - Both: the exit report records "signal: 11 (Segmentation fault)" and "fault: 0x1087b" (ADR-0032 decision 8).
  - "exception", with the flag: a C++ exception thrown in libfault-site-throw.so and caught in libfault-site.so ends
    with 0 and "caught", as on Android, and writes no fault-site line: an unwind is no fault.
  - With the flag, the NULL-base read under an app's own SIGSEGV handler (libfault-site.h) still writes ONE line for
    the read, as "null" checks it, however the handler ends: "chained" (it restores the old action and returns: the read
    faults again, 139), "abort" (abort() in the handler, 134), "twice" (a reporter from a second library calls it, and
    it restores the old action and raises SIGSEGV, which arrives when the reporter returns, 139) and "crash" (it faults
    itself at 0x2a, 139). "recover" (it moves past the read, then the program calls abort(), 134) writes none: a fault
    a handler recovered from is no cause. Each prints its handlers' lines, and the report records its signal.
  - With the flag, a death by SIGABRT ("abort", "recover", "message") writes ONE abort-site line, a death by SIGSEGV
    none: "E/apkrt: abort-site pc <frame> frames #0 <frame> ... message <text>|- output <line>|-". "recover": pc in
    the guest libc (abort; libc-bigregions.so where the address space allows its regions, as on the Mac), the program
    among the frames ("app library N"), no message. "message" (a line on stderr, bionic's abort message, abort()): the
    message quoted, its path as <path> and '"' as "'". The output is "-" in both: apk-run without a session keeps no
    output (only an app process does, syscalls.cpp), so exit_test and crash_report_test cover the output part.
    Without the flag ("null", "recover"): none.
  - With the flag, the way back of the fault the app's own handler took, in fault-back lines of numbers only:
    "E/apkrt: fault-back 1 sig 11 code 1 <how> syscalls <n>". "chained" and "twice" "returned pc same", then "died sig
    11 after-return" (the load faults again, or the raised SIGSEGV arrives, right after the return); "abort" "died sig 6
    in-handler"; "crash" "died sig 11 in-handler" (its own fault is blocked, so it ends the process); "recover"
    "returned pc +4" and nothing for the later abort(). The engine's handler runs on its own alternate stack, so its
    calls there count as the handler's, not as a way out. The other modes, "exception", "message" and the runs
    without the flag: none.
Prints "skipped: ..." while the fixture is not built.
Usage: fault_site_run.py <fixtures-bin> <bionic-lib> <bionic-system> <apk-convert> <apk-run> <work>
"""
import fcntl
import os
import re
import shutil
import struct
import subprocess
import sys

LINE = re.compile(r"^E/apkrt: fault-site SIGSEGV lib (\S+) pc \+0x([0-9a-f]+) lr (?:\+0x[0-9a-f]+|\S+ \+0x[0-9a-f]+|"
                  r"0x[0-9a-f]+) far 0x([0-9a-f]+) x18 0x([0-9a-f]+) gx18 0x([0-9a-f]+) (slot11|rename) "
                  r"zero (\S+) far-in (\S+) rewritten-words "
                  r"(\d+|unknown) form (.*) base-is (\S+) base-from (.+?) heap-window (\S+) va=(\d+) vahole=(\d+) "
                  r"regs (.*?) sp-(main|thread|stack) (-?\d+/\d+|none)$")
REGISTERS = [f"x{number}" for number in range(31)] + ["sp"]
FORM = re.compile(r"^load byte register-offset base (x\d+)=0x([0-9a-f]+) index (x\d+)=0x([0-9a-f]+)$")
RETURNED_FORM = re.compile(r"^load simd unsigned-offset base x\d+=0x10470 imm 0x408$")
RETURNED_FROM = {"returned": re.compile(r"^syscall 62 age \d+ thread same \(ring wrapped \d+\)$"),
                 "sized": re.compile(r"^syscall 80 st_size age \d+ thread same \(ring wrapped \d+\)$")}
NOTHING_FROM = re.compile(r"^none \(ring wrapped \d+\)$")
ABORT_LINE = re.compile(r'^E/apkrt: abort-site pc ((?:app library \d+|\S+)\+0x[0-9a-f]+|0x[0-9a-f]+) frames (.*) '
                        r'message (-|".*") output (-|".*")$')
GUEST_LIBC = re.compile(r"^libc(-bigregions)?\.so\+0x[0-9a-f]+$")
HISTORY = re.compile(r"^E/apkrt: fault-history lib (\S+) sites (-|x18 (\d+) tp (\d+)/(\d+) svc (\d+) hooks (\d+) "
                     r"branch-words (\d+|unknown))( phdr-walk (\d+)(?: (?:in|all|stopped) (\d+)/(\d+)(?: .+?)?)?)? "
                     r"lib-file open (\d+) read (\d+)/(\d+) map (\d+) apk open (\d+) "
                     r"read (\d+)/(\d+) map (\d+) recent (?:-|(\d+)/(\d+)(?: after (\d+))?(?: handler (\d+))?:(.*))$")
EVENT = re.compile(r"^\d+(?:@[A-Za-z0-9/_.?+-]+)?=(?:e\d+|\d+|0x[0-9a-f]+)(?:\*([2-9]|[1-9]\d+))?$")
# The line shows the ring's newest 255 slots at most, and when its 8 KiB buffer has no room for the next slot (the
# head's 96 bytes and a slot's 160 kept), it stops there: then <shown> may be less than <upto>.
SLOTS_SHOWN = 255
LINE_FULL = 8192 - 96 - 160
# "history"'s calls (libfault-site.c fault_site_touch_files), the last of the thread's before its fault: /proc/self/maps
# opened, read and closed, a /dev file that is not there, the library's own file opened (through a copy's path: form
# "other", not the name the guest sees for it), read, mapped, unmapped and closed, the APK opened, written, read at an
# offset, mapped, unmapped, closed and removed, then getppid.
TOUCHED = [r"56@proc/self/maps=\d+", r"63@proc=64", r"57=0", r"56@dev=e2", r"56@lib-fault/other/shown-[a-z]+=\d+",
           r"63@lib-fault=64",
           r"222@lib-fault=0x[0-9a-f]+", r"215=0", r"57=0", r"56@apk=\d+", r"64@apk=64", r"67@apk=16",
           r"222@apk=0x[0-9a-f]+", r"215=0", r"57=0", r"35@apk=0", r"173=(?:\d+|0x[0-9a-f]+)"]
HANDED = ("chained", "abort", "twice", "crash")
FAULT_LINES = ("E/apkrt: fault-site ", "E/apkrt: fault-history ")


def history_problems(mode, line):
    """What is wrong with `mode`'s fault-history line, [] for nothing."""
    shape = HISTORY.match(line)
    if shape is None:
        return [f"fault-history line {line!r}"]
    (role, sites, islands, _, _, _, _, words, walk, walk_calls, walk_at, walk_count, lib_open, lib_reads, lib_bytes,
     lib_maps, apk_open, apk_reads, apk_bytes, apk_maps, shown, upto, after, handler, events) = shape.groups()
    problems = []
    if role != "other":
        problems.append(f"lib {role}")
    # A program with ld-android.so: its dl_iterate_phdr's calls, and after one where the latest is.
    if walk is None or (int(walk_calls) > 0) != (walk_count is not None) or (
            walk_count is not None and int(walk_at) > int(walk_count)):
        problems.append(f"phdr-walk {walk!r}")
    if sites == "-" or int(islands) < 1 or words == "unknown" or int(words) < 2:
        problems.append(f"sites {sites}: want the x18 islands and at least their two branch words")
    tokens = (events or "").split()
    # All the thread's calls before the fault, unless the line holds its 255 slots or is full.
    if shown is None or int(shown) == 0 or int(shown) > int(upto) or (
            int(shown) < int(upto) and len(tokens) < SLOTS_SHOWN and len(line) < LINE_FULL):
        problems.append(f"recent {shown}/{upto} after {after}")
        return problems
    # The app's own handler's calls are counted, not recorded: the history ends at the fault in every mode.
    if after is not None or (mode in HANDED) != (handler is not None and int(handler) > 0):
        problems.append(f"after {after} handler {handler}: want no call after the fault, and the handler's counted "
                        "only where the app's own handler had it")
    shapes = [EVENT.match(token) for token in tokens]
    if not tokens or not all(shapes) or sum(int(shape.group(1) or 1) for shape in shapes) != int(shown):
        problems.append(f"events {events!r}: want slots whose calls add up to {shown}")
    # The runtime's own syscalls (4096 and up: dlopen, dlsym, the session's) are never a thread's history.
    own = [token for token in tokens if (number := re.match(r"\d+", token)) and int(number.group()) >= 4096]
    if own:
        problems.append(f"the runtime's own syscalls in the history: {own[:4]}")
    lib = (lib_open, lib_reads, lib_bytes, lib_maps)
    apk = (apk_open, apk_reads, apk_bytes, apk_maps)
    if mode == "history":
        if lib != ("1", "1", "64", "1") or apk != ("1", "1", "16", "1"):
            problems.append(f"lib-file {lib}, apk {apk}: want (1, 1, 64, 1) and (1, 1, 16, 1)")
        last = tokens[-len(TOUCHED):]
        if len(last) != len(TOUCHED) or not all(re.fullmatch(want, got) for want, got in zip(TOUCHED, last)):
            problems.append(f"the last events {last}, want {TOUCHED}")
    elif lib != ("0", "0", "0", "0") or apk != ("0", "0", "0", "0"):
        problems.append(f"lib-file {lib}, apk {apk}: this mode opens neither")
    return problems


def abort_sites(stderr):
    return [line for line in stderr.splitlines() if line.startswith("E/apkrt: abort-site ")]


BACK_LINE = re.compile(r"^E/apkrt: fault-back 1 sig 11 code 1 (.+) syscalls \d+$")
BACKS = {"chained": ["returned pc same", "died sig 11 after-return"], "abort": ["died sig 6 in-handler"],
         "twice": ["returned pc same", "died sig 11 after-return"], "crash": ["died sig 11 in-handler"],
         "recover": ["returned pc +4"]}


def fault_back_problems(where, mode, stderr):
    """The run's fault-back lines against BACKS (none for a mode it does not name)."""
    lines = [line for line in stderr.splitlines() if line.startswith("E/apkrt: fault-back ")]
    ways = [match.group(1) if (match := BACK_LINE.match(line)) else line for line in lines]
    return [] if ways == BACKS.get(mode, []) else [f"{where}: fault-back lines {lines}, want {BACKS.get(mode, [])}"]


def convert(apk_convert, elf, container):
    """The container of `elf` in `container`, made again only when the ELF file is newer."""
    if os.path.exists(container) and os.path.getmtime(container) >= os.path.getmtime(elf):
        return
    result = subprocess.run([apk_convert, "convert", elf, container, "--sign", "-"], capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"apk-convert {elf} failed: {result.stderr.strip()}")


def dynamic_symbols(path):
    """{name: (value, size)} of an ELF64 library's .dynsym."""
    with open(path, "rb") as file:
        data = file.read()
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum = struct.unpack_from("<HH", data, 0x3A)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + index * shentsize) for index in range(shnum)]
    symbols = {}
    for _, kind, _, _, offset, size, link, _, _, entsize in sections:
        if kind != 11:  # SHT_DYNSYM
            continue
        strings = sections[link][4]
        for at in range(offset, offset + size, entsize):
            name, _, _, _, value, length = struct.unpack_from("<IBBHQQ", data, at)
            end = data.index(b"\0", strings + name)
            symbols[data[strings + name:end].decode()] = (value, length)
    return symbols


def main():
    if len(sys.argv) != 7:
        raise SystemExit(__doc__)
    fixtures, bionic_lib, bionic_system, apk_convert, apk_run, work = sys.argv[1:]
    program = os.path.join(fixtures, "fault-site-test")
    library = os.path.join(fixtures, "libfault-site.so")
    thrower = os.path.join(fixtures, "libfault-site-throw.so")
    reporter = os.path.join(fixtures, "libfault-site-reporter.so")
    for needed in (program, library, thrower, reporter):
        if not os.path.exists(needed):
            print(f"skipped: {needed} is not built (tools/build-fixtures.sh)")
            return
    symbols = dynamic_symbols(library)
    system = os.path.join(work, "system-lib64")
    own = os.path.join(work, "data-local-tmp")
    copy = os.path.join(own, "lib-copy")  # the library's own file, which "history" opens, reads and maps
    for folder in (system, own, copy):
        os.makedirs(folder, exist_ok=True)
    shutil.copyfile(library, os.path.join(copy, "libfault-site.so"))
    with open(os.path.join(work, "convert.lock"), "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for name in sorted(os.listdir(bionic_lib)):
            if name.endswith(".so"):
                convert(apk_convert, os.path.join(bionic_lib, name), os.path.join(system, name + ".dylib"))
        convert(apk_convert, program, os.path.join(work, "fault-site-test.dylib"))
        convert(apk_convert, library, os.path.join(own, "libfault-site.so.dylib"))
        convert(apk_convert, thrower, os.path.join(own, "libfault-site-throw.so.dylib"))
        convert(apk_convert, reporter, os.path.join(own, "libfault-site-reporter.so.dylib"))

    def run(mode, session):
        report = os.path.join(work, f"report-{mode}-{'session' if session else 'harness'}.txt")
        if os.path.exists(report):
            os.remove(report)
        environment = {key: value for key, value in os.environ.items() if key != "MINATO_LOADER_LOG"}
        if session:
            environment["MINATO_LOADER_LOG"] = "1"
        # /data/local/tmp is mounted as well, so "returned" and "sized" can create their file in the working directory.
        command = [apk_run, "--mount", f"/system={bionic_system}", "--libraries", f"/system/lib64={system}",
                   "--mount", f"/data/local/tmp={own}", "--libraries", f"/data/local/tmp={own}",
                   "--cwd", "/data/local/tmp", "--argv0", "./fault-site-test",
                   "--env", "LD_LIBRARY_PATH=/data/local/tmp", "--report", report,
                   os.path.join(work, "fault-site-test.dylib"), mode]
        result = subprocess.run(command, capture_output=True, text=True, errors="replace", timeout=60,
                                env=environment)
        recorded = open(report).read() if os.path.exists(report) else ""
        return result, recorded

    failures = []
    segv, abrt = ((-11, 139), "11 (Segmentation fault)"), ((-6, 134), "6 (Aborted)")
    engine = "engine handler: signal 11 at 0x1087b"
    # mode, the reading function, (exit statuses, the report's signal), the handlers' lines after "reading <mode>"
    for mode, function, (statuses, cause), handlers in (
            ("null", "fault_site_read", segv, []), ("x18", "fault_site_read_x18", segv, []),
            ("chained", "fault_site_read", segv, [engine]), ("abort", "fault_site_read", abrt, [engine]),
            ("twice", "fault_site_read", segv, ["reporter handler: signal 11", engine]),
            ("crash", "fault_site_read", segv, [engine]), ("gx18", "fault_site_read_gx18", segv, []),
            ("returned", "fault_site_read_returned", segv, []), ("sized", "fault_site_read_sized", segv, []),
            ("history", "fault_site_read", segv, [])):
        if function not in symbols:
            failures.append(f"{mode}: libfault-site.so exports no {function}")
            continue
        start, size = symbols[function]
        result, recorded = run(mode, True)
        where = f"{mode}, session"
        if result.returncode not in statuses or result.stdout.splitlines() != [f"reading {mode}"] + handlers:
            failures.append(f"{where}: exit {result.returncode}, stdout {result.stdout.splitlines()}")
        lines = [line for line in result.stderr.splitlines() if line.startswith("E/apkrt: fault-site ")]
        if len(lines) != 1 or not LINE.match(lines[0]):
            failures.append(f"{where}: want one fault-site line, got {lines or result.stderr.splitlines()[-5:]}")
        else:
            (role, pc, far, x18, gx18, source, zero, far_in, rewritten, form, base_is, base_from, window, va, vahole,
             registers, stack, room) = LINE.match(lines[0]).groups()
            values = dict(pair.split("=0x", 1) for pair in registers.split(" ") if "=0x" in pair)
            offset = int(pc, 16)
            shape = FORM.match(form)
            problems = []
            if role != "other" or "fault-site" in role:
                problems.append(f"lib {role}")
            if mode == "x18" and offset != start + 4:
                problems.append(f"pc +0x{offset:x}, want the load at +0x{start + 4:x}")
            if mode != "x18" and not start <= offset < start + max(size, 4):
                problems.append(f"pc +0x{offset:x} outside {function} (+0x{start:x}, {size} bytes)")
            if int(far, 16) != (0x10878 if mode in RETURNED_FROM else 0x1087b):
                problems.append(f"far 0x{far}")
            if int(va) == 0 or int(vahole) == 0:
                problems.append(f"va={va} vahole={vahole}: the address space was not sampled")
            if list(values) != REGISTERS or len(registers.split(" ")) != len(REGISTERS):
                problems.append(f"regs {registers}")
            left, size = (int(part) for part in room.split("/")) if stack == "main" else (0, 0)
            if stack != "main" or not 0 < left < size:
                problems.append(f"sp-{stack} {room}: want sp on the main stack, above its guard")
            if window != "-":
                problems.append(f"heap-window {window} without ART")
            if mode in RETURNED_FROM:
                # lseek's return or fstat's st_size, kept by the runtime: the form's base holds it, base-from names it.
                if not RETURNED_FORM.match(form) or not RETURNED_FROM[mode].match(base_from):
                    problems.append(f"form {form}, base-from {base_from}")
            else:
                want_x0, want_class, want_from = (0x1087b, "-", "-") if mode == "x18" else (0, "null", "none")
                from_ok = base_from == "-" if want_from == "-" else bool(NOTHING_FROM.match(base_from))
                if base_is != want_class or not from_ok or int(values.get("x0", "-1"), 16) != want_x0:
                    problems.append(f"base-is {base_is}, base-from {base_from}, x0 0x{values.get('x0')}: want "
                                    f"{want_class}, {want_from}, 0x{want_x0:x}")
                if mode != "x18" and int(values.get("x1", "-1"), 16) != 0x1087b:
                    problems.append(f"x1 0x{values.get('x1')}, want the index 0x1087b")
                # The guest's x18 as the signal path resolves it (TSD slot 11 here: no (c) range): what the library set.
                want_gx18 = {"x18": 0, "gx18": 0x5a5a0000}.get(mode)
                if want_gx18 is not None and (int(gx18, 16) != want_gx18 or source != "slot11"):
                    problems.append(f"gx18 0x{gx18} {source}, want 0x{want_gx18:x} slot11")
                if mode != "x18":
                    if shape is None:
                        problems.append(f"form {form}")
                    else:
                        base, base_value, index, index_value = shape.groups()
                        if base not in zero.split(",") or int(base_value, 16) != 0:
                            problems.append(f"base {base}=0x{base_value} not 0 or not in zero {zero}")
                        if index not in far_in.split(",") or int(index_value, 16) != 0x1087b:
                            problems.append(f"index {index}=0x{index_value} not 0x1087b or not in far-in {far_in}")
                else:
                    # The converter islanded both words on x18, so the site's word is the branch to the island ("form
                    # none"); x18 is the base, 0, and x0 the index (the function's argument).
                    if form != "none" or "x18" not in zero.split(",") or "x0" not in far_in.split(","):
                        problems.append(f"form {form}, zero {zero}, far-in {far_in}")
                    if int(x18, 16) != 0 or rewritten == "unknown" or int(rewritten) < 2:
                        problems.append(f"x18 0x{x18}, rewritten-words {rewritten}")
            if problems:
                failures.append(f"{where}: {'; '.join(problems)} in {lines[0]!r}")
        histories = [line for line in result.stderr.splitlines() if line.startswith("E/apkrt: fault-history ")]
        if len(histories) != 1:
            failures.append(f"{where}: want one fault-history line, got {histories}")
        elif problems := history_problems(mode, histories[0]):
            failures.append(f"{where}: {'; '.join(problems)} in {histories[0]!r}")
        # The death's own signal; the fault address where the read's fault itself ends the process.
        if cause not in recorded or (mode in ("null", "x18", "chained", "gx18") and "fault: 0x1087b" not in recorded):
            failures.append(f"{where}: the exit report has no cause: {recorded.splitlines()[:4]}")
        # A death by SIGABRT writes one abort-site line, a death by SIGSEGV none.
        aborts = abort_sites(result.stderr)
        if len(aborts) != (1 if cause == abrt[1] else 0) or (aborts and not ABORT_LINE.match(aborts[0])):
            failures.append(f"{where}: abort-site lines {aborts}")
        failures += fault_back_problems(where, mode, result.stderr)
    result, recorded = run("recover", True)
    if result.returncode not in abrt[0] or result.stdout.splitlines() != ["reading recover", engine, "recovered"]:
        failures.append(f"recover: exit {result.returncode}, stdout {result.stdout.splitlines()}")
    if any(line.startswith(FAULT_LINES) for line in result.stderr.splitlines()):
        failures.append("recover: a fault-site or fault-history line for a fault the handler recovered from")
    failures += fault_back_problems("recover", "recover", result.stderr)
    # abort() from the program: its pc in the guest libc, the program among the frames, no abort message, no output
    # (no session keeps it).
    aborts = abort_sites(result.stderr)
    shape = ABORT_LINE.match(aborts[0]) if len(aborts) == 1 else None
    if shape is None or not GUEST_LIBC.match(shape.group(1)) or "app library" not in shape.group(2) \
            or shape.group(3) != "-" or shape.group(4) != "-":
        failures.append(f"recover: abort-site lines {aborts}")
    # bionic's abort message, quoted, its path masked; '"' shown as "'".
    result, recorded = run("message", True)
    aborts = abort_sites(result.stderr)
    shape = ABORT_LINE.match(aborts[0]) if len(aborts) == 1 else None
    if result.returncode not in abrt[0] or abrt[1] not in recorded or shape is None \
            or shape.group(3) != "\"fault-site-test: 'state' broken at <path>\"" or shape.group(4) != "-":
        failures.append(f"message: exit {result.returncode}, abort-site lines {aborts}")
    failures += fault_back_problems("message", "message", result.stderr)
    for mode in ("null", "recover"):
        result, recorded = run(mode, False)
        if any(line.startswith(FAULT_LINES) for line in result.stderr.splitlines()):
            failures.append(f"harness, {mode}: a fault-site or fault-history line without the session's flag")
        if abort_sites(result.stderr):
            failures.append(f"harness, {mode}: an abort-site line without the session's flag")
        failures += fault_back_problems(f"harness, {mode}", "harness", result.stderr)
    result, recorded = run("null", False)
    if "signal: 11 (Segmentation fault)" not in recorded:
        failures.append(f"harness: the exit report has no cause: {recorded.splitlines()[:4]}")
    result, recorded = run("exception", True)
    if result.returncode != 0 or result.stdout.splitlines() != ["reading exception", "caught"]:
        failures.append(f"exception: exit {result.returncode}, stdout {result.stdout.splitlines()}, stderr's end "
                        f"{result.stderr.splitlines()[-5:]}")
    if any(line.startswith(FAULT_LINES) for line in result.stderr.splitlines()):
        failures.append("exception: a fault-site or fault-history line for an exception that was caught")
    failures += fault_back_problems("exception", "exception", result.stderr)
    if failures:
        for failure in failures:
            print("FAIL: " + failure)
        sys.exit(1)
    print("a guest's fatal fault names its site in a real session (NULL base and x18 = 0, and under the app's own "
          "handler however it ends) and its cause in the report, the handler's way back in numbers; a fault a handler "
          "recovered from and a caught C++ exception across two libraries write no fault-site line")


if __name__ == "__main__":
    main()
