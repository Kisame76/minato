// The gap scan: at a Java app's start the runtime reads the app's dex files and names in the session log, once, each
// Android type they refer to that our boot class path lacks, so the gaps of an app show up front rather than one per
// start, each as the NoClassDefFoundError of the code that reached it.
//
// Which types are gaps comes from framework.jar: tools/build-framework.sh writes the public API types (and the stubs of
// hidden ones) that framework.jar and ART's jars do not define into it, as the entry minato/missing-types.txt, one
// descriptor per line ("Landroid/os/FileObserver;"). So a type Android lacks as well (java.awt.Color, an optional
// library's class) is never named, and every name a line can carry comes from that list, never from the app: the
// app's own classes, its package and its strings stay out of the log. A type of the list the app defines itself is
// not named either: its own class stands in for it.
//
// First, on the starting thread, before the scan's own thread exists, what the scan reads:
//   I/apkrt   : gap scan: reading 2 APK files
// so that a session that ends before the scan does still shows that it began. Then a line per gap, the most
// referenced first, at most max_gap_lines:
//   I/apkrt   : gap class android.net.sip.SipManager (refs 2)
// where refs counts the method, field, prototype and class-table references of the app's dex files to the type (a
// type its code names only in a cast, an instanceof or a const-class counts 0), then the summary, whose time runs from
// the reading line, the wait for the low-priority thread included:
//   I/apkrt   : gap scan: 1 missing Android type in 2 dex files (14 ms)
// An app process's start that cannot scan says why in one line instead ("gap scan: skipped, ..."), and a scan that
// runs out of memory says so ("gap scan: stopped, out of memory"): the scan is never silent at a Java app's start.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace apkrt::gaps {

/// framework.jar's entry with the list, as tools/build-framework.sh names it.
inline constexpr const char *list_entry = "minato/missing-types.txt";
/// At most this many gap lines; one more line counts the rest.
inline constexpr std::size_t max_gap_lines = 200;

// The scan's bounds against a hostile APK, each a dex entry the scan counts as unreadable (the APK is the app's, its
// sizes and tables are its own word):
/// A dex entry larger than this, inflated or stored, is not read: the scan holds at most its packed and its inflated
/// bytes at once, beside the app's own start.
inline constexpr std::uint64_t max_dex_bytes = std::uint64_t{64} << 20;
/// Over all the APKs, the bytes the scan reads and inflates for dex entries (each entry's packed and inflated size)
/// stop here; an entry past it is not read.
inline constexpr std::uint64_t max_total_dex_bytes = std::uint64_t{512} << 20;
/// A dex file whose tables name more type references than this (type lists shared by many classes or prototypes
/// counted each time) is not read.
inline constexpr std::uint64_t max_references = std::uint64_t{1} << 24;

struct Gap {
    std::string name;  // the Java binary name, "android.app.ActivityGroup", "android.app.Dialog$Foo"
    std::uint64_t refs = 0;
};

struct Scan {
    std::vector<Gap> gaps;          // the most referenced first, then by name
    std::size_t dex_files = 0;      // the dex files read
    std::size_t unreadable = 0;     // dex entries that could not be read (method, size, a broken table, a bound)
};

/// The list's descriptors from `framework_jar` (a host path), sorted and unique; nothing when the jar or the entry
/// cannot be read.
std::vector<std::string> missing_types(const std::string &framework_jar);

/// The gaps of the dex files (classes.dex, classes2.dex, ...) of `apks` (host paths) against `missing` (sorted
/// descriptors). An APK that cannot be read adds nothing.
Scan scan(const std::vector<std::string> &apks, const std::vector<std::string> &missing);

/// The scan's log lines, each with its newline, in the logcat format of the runtime's other lines.
std::vector<std::string> lines(const Scan &scan, std::uint64_t milliseconds);

/// At a program's start (program.cpp): for app_process (argument 0), in a real session (MINATO_LOADER_LOG), scans
/// the APK after --apk and each after --split against the list in BOOTCLASSPATH's framework.jar, on a helper thread
/// of low priority, and writes the lines to stderr. The guest paths are mapped to host paths here, on the caller's
/// thread, which also writes the reading line or the reason for a skip.
void start(const std::vector<std::string> &arguments, const std::vector<std::string> &environment);

}  // namespace apkrt::gaps
