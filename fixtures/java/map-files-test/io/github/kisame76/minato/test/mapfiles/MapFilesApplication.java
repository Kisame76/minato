package io.github.kisame76.minato.test.mapfiles;

import android.app.Application;
import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileReader;
import java.io.IOException;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.regex.Pattern;

/**
 * An app's own /proc/self/map_files, as Linux 6.6 serves it (fs/proc/base.c): a folder of the owner's (0500) with one
 * link per mapping of a file, named "start-end" in hex, which the owner can list and readlink, while following a link
 * (stat, open) needs CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE. Logged in attachBaseContext under the tag
 * "map-files-test": the folder by lstat, stat, access and open; whether the list's names have Linux's form and are
 * the ranges of /proc/self/maps that name a path (read before and after the list, as the app's other threads map and
 * unmap meanwhile); what lstat, readlink, stat and open give for libc.so's first entry; and lstat of an anonymous
 * range, of a name with a leading zero and of an unknown name. The addresses differ from run to run and from device to
 * device: only their form is logged, and under "map-files-test-device", which is shown and not compared, their count
 * and widths.
 */
public class MapFilesApplication extends Application {
    static final String TAG = "map-files-test";
    static final String FOLDER = "/proc/self/map_files";
    static final Pattern NAME = Pattern.compile("[1-9a-f][0-9a-f]*-[1-9a-f][0-9a-f]*");
    /** O_DIRECTORY on arm64 (arch/arm64/include/uapi/asm/fcntl.h), which OsConstants does not make public. */
    static final int O_DIRECTORY = 040000;

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        Log.i(TAG, "the folder by lstat: " + folder(false));
        Log.i(TAG, "the folder by stat: " + folder(true));
        Log.i(TAG + "-device", "/proc/self/status by stat: " + statusOwner());  // shown: ours is the app's (ADR-0039)
        Log.i(TAG, "the folder by access(R_OK | X_OK): " + access(FOLDER, OsConstants.R_OK | OsConstants.X_OK));
        Log.i(TAG, "the folder opened with O_DIRECTORY: " + openDirectory());
        Log.i(TAG, "the folder's descriptor read: " + readDirectory());
        Map<String, String> before = maps();
        String[] names = new File(FOLDER).list();
        Map<String, String> after = maps();
        if (names == null) {
            Log.i(TAG, "its list: none");
        } else {
            Log.i(TAG, "its list: " + (names.length > 0 ? "entries" : "empty"));
            Log.i(TAG, "each name: " + form(names));
            Log.i(TAG, "each name: " + ranges(names, before, after));
            Log.i(TAG, "each range of /proc/self/maps with a path: " + named(names, before, after));
            device(names);
            deviceRanges(names, before, after);
        }
        String libc = first(before, after, true, "/libc.so");
        if (libc == null) {
            Log.i(TAG, "libc.so: no range in /proc/self/maps");
        } else {
            String entry = FOLDER + "/" + libc;
            Log.i(TAG, "libc.so's entry by lstat: " + link(entry));
            Log.i(TAG, "libc.so's entry by readlink: " + readlink(entry, before.get(libc)));
            Log.i(TAG, "libc.so's entry by stat: " + stat(entry));
            Log.i(TAG, "libc.so's entry opened: " + open(entry));
            Log.i(TAG, "a name with a leading zero by lstat: " + lstat(FOLDER + "/0" + libc));
        }
        String anonymous = first(before, after, false, null);
        Log.i(TAG, "an anonymous range by lstat: " + (anonymous == null ? "none in /proc/self/maps"
                : lstat(FOLDER + "/" + anonymous)));
        Log.i(TAG, "an unknown name by lstat: " + lstat(FOLDER + "/1-2"));
        Log.i(TAG, "done");
    }

    /** `value` in octal with four digits. */
    static String octal(int value) {
        String digits = Integer.toOctalString(value);
        return "0000".substring(Math.min(4, digits.length())) + digits;
    }

    static String errno(ErrnoException thrown) {
        String name = OsConstants.errnoName(thrown.errno);
        return name != null ? name : "errno " + thrown.errno;
    }

    /** The folder's type, permission bits and owner by lstat or stat. */
    static String folder(boolean follow) {
        try {
            StructStat status = follow ? Os.stat(FOLDER) : Os.lstat(FOLDER);
            String type = OsConstants.S_ISDIR(status.st_mode) ? "directory" : "not a directory";
            return type + " " + octal(status.st_mode & 07777) + ", links " + status.st_nlink + ", " + owner(status);
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    /** Who owns /proc/self/status: whether the folder's owner is that of the process's other files. */
    static String statusOwner() {
        try {
            return owner(Os.stat("/proc/self/status"));
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String access(String path, int mode) {
        try {
            return Os.access(path, mode) ? "allowed" : "refused";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String openDirectory() {
        try {
            FileDescriptor descriptor =
                Os.open(FOLDER, OsConstants.O_RDONLY | O_DIRECTORY | OsConstants.O_CLOEXEC, 0);
            Os.close(descriptor);
            return "a descriptor";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    /** read() of one byte from the folder's descriptor: the bytes it gave, or its errno. */
    static String readDirectory() {
        FileDescriptor descriptor;
        try {
            descriptor = Os.open(FOLDER, OsConstants.O_RDONLY | O_DIRECTORY | OsConstants.O_CLOEXEC, 0);
        } catch (ErrnoException thrown) {
            return "not opened, " + errno(thrown);
        }
        try {
            return Os.read(descriptor, new byte[1], 0, 1) + " bytes";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        } catch (IOException thrown) {
            return thrown.getClass().getSimpleName();
        } finally {
            try {
                Os.close(descriptor);
            } catch (ErrnoException ignored) {
                // closing a descriptor of our own: nothing to log
            }
        }
    }

    /**
     * /proc/self/maps's ranges, each with its path ("" for none), in order. A range is written as map_files names it,
     * "%lx-%lx": maps pads its addresses to eight digits ("%08lx").
     */
    static Map<String, String> maps() {
        Map<String, String> ranges = new LinkedHashMap<>();
        try (BufferedReader reader = new BufferedReader(new FileReader("/proc/self/maps"))) {
            for (String line; (line = reader.readLine()) != null;) {
                String[] fields = line.trim().split("\\s+", 6);
                String[] range = fields[0].split("-");
                if (range.length != 2) continue;
                String name = Long.toHexString(Long.parseUnsignedLong(range[0], 16)) + "-"
                        + Long.toHexString(Long.parseUnsignedLong(range[1], 16));
                ranges.put(name, fields.length == 6 ? fields[5] : "");
            }
        } catch (IOException thrown) {
            Log.i(TAG, "/proc/self/maps: " + thrown.getClass().getSimpleName());
        }
        return ranges;
    }

    /** Whether a maps path names a file: Linux writes the file's path for a mapping of one, a bracketed name else. */
    static boolean isFile(String path) {
        return path.startsWith("/");
    }

    /** Whether every name is "start-end" in lowercase hex without leading zeros, start below end, once, ascending. */
    static String form(String[] names) {
        long previous = -1;
        List<String> seen = new ArrayList<>();
        for (String name : names) {
            if (!NAME.matcher(name).matches()) return "not start-end in lowercase hex without leading zeros";
            String[] parts = name.split("-");
            long start = Long.parseUnsignedLong(parts[0], 16), end = Long.parseUnsignedLong(parts[1], 16);
            if (Long.compareUnsigned(start, end) >= 0) return "a start not below its end";
            if (seen.contains(name)) return "a name twice";
            if (previous != -1 && Long.compareUnsigned(start, previous) < 0) return "not ascending";
            previous = start;
            seen.add(name);
        }
        return "start-end in lowercase hex without leading zeros, start below end, once, ascending";
    }

    /** A name's or a maps range's start, "start" of "start-end". */
    static String start(String range) {
        return range.substring(0, range.indexOf('-'));
    }

    /** The ranges of /proc/self/maps by their start, from the reading before the list, else from the one after. */
    static Map<String, String> byStart(Map<String, String> before, Map<String, String> after) {
        Map<String, String> starts = new java.util.HashMap<>();
        for (String range : before.keySet()) starts.put(start(range), range);
        for (String range : after.keySet()) starts.putIfAbsent(start(range), range);
        return starts;
    }

    /** The range of /proc/self/maps, before or else after the list, that starts where `name` starts; null for none. */
    static String rangeAt(String name, Map<String, String> before, Map<String, String> after) {
        if (index == null) index = byStart(before, after);
        return index.get(start(name));
    }

    /** byStart's map of the two readings the checks compare with; set at the first rangeAt. */
    static Map<String, String> index;

    /**
     * Whether every name starts a range of /proc/self/maps, before or after the list. By the start only: an Android
     * kernel that pads an ELF segment to 16 KiB shows the padding in maps as a range of its own after the segment's
     * ("[page size compat]"), while map_files names the whole mapping.
     */
    static String ranges(String[] names, Map<String, String> before, Map<String, String> after) {
        int absent = 0;
        for (String name : names) {
            if (rangeAt(name, before, after) == null) absent++;
        }
        return absent == 0 ? "starts a range of /proc/self/maps" : absent + " start no range of /proc/self/maps";
    }

    /** Whether every range of /proc/self/maps with a path, the same before and after the list, starts a name. */
    static String named(String[] names, Map<String, String> before, Map<String, String> after) {
        java.util.Set<String> starts = new java.util.HashSet<>();
        for (String name : names) starts.add(start(name));
        int missing = 0;
        for (Map.Entry<String, String> range : before.entrySet()) {
            if (isFile(range.getValue()) && range.getValue().equals(after.get(range.getKey()))
                    && !starts.contains(start(range.getKey()))) {
                missing++;
            }
        }
        return missing == 0 ? "starts a name" : missing + " start no name";
    }

    /** The kind of a maps path, shown and not compared: "a path", "none", or a bracketed name up to its ':'. */
    static String kind(String path) {
        if (isFile(path)) return "a path";
        if (path.isEmpty()) return "none";
        int colon = path.indexOf(':');
        return colon > 0 ? path.substring(0, colon) + ":...]" : path;
    }

    /**
     * How the names' ranges compare with /proc/self/maps's, shown and not compared: how many end where their maps
     * range ends, how many end past it and what the maps ranges after those are, and the kinds of maps names of the
     * names whose range shows no path.
     */
    static void deviceRanges(String[] names, Map<String, String> before, Map<String, String> after) {
        List<String> ranges = new ArrayList<>(before.keySet());
        int same = 0, longer = 0;
        java.util.Set<String> next = new java.util.TreeSet<>(), pathless = new java.util.TreeSet<>();
        for (String name : names) {
            String range = rangeAt(name, before, after);
            if (range == null) continue;
            String path = before.containsKey(range) ? before.get(range) : after.get(range);
            if (!isFile(path)) pathless.add(kind(path));
            if (range.equals(name)) {
                same++;
                continue;
            }
            longer++;
            int index = ranges.indexOf(range);
            next.add(index >= 0 && index + 1 < ranges.size() ? kind(before.get(ranges.get(index + 1))) : "unknown");
        }
        Log.i(TAG + "-device", same + " names end where their maps range ends, " + longer + " past it (the next maps"
                + " range: " + next + "); maps names of names without a path: " + pathless);
    }

    /** "root's", "the app's own" or "another uid's": who owns a file. */
    static String owner(StructStat status) {
        if (status.st_uid == 0) return "root's";
        return status.st_uid == Os.getuid() ? "the app's own" : "another uid's";
    }

    /** The count of names and the widths of their addresses and of the names, shown and not compared. */
    static void device(String[] names) {
        int shortest = Integer.MAX_VALUE, longest = 0, narrowest = Integer.MAX_VALUE, widest = 0;
        for (String name : names) {
            shortest = Math.min(shortest, name.length());
            longest = Math.max(longest, name.length());
            for (String part : name.split("-")) {
                narrowest = Math.min(narrowest, part.length());
                widest = Math.max(widest, part.length());
            }
        }
        if (names.length == 0) shortest = narrowest = 0;
        Log.i(TAG + "-device", names.length + " names of " + shortest + " to " + longest + " characters, addresses of "
                + narrowest + " to " + widest + " hex digits");
    }

    /** The first range in both maps readings whose path ends with `suffix` (with `file`), or that has no path. */
    static String first(Map<String, String> before, Map<String, String> after, boolean file, String suffix) {
        for (Map.Entry<String, String> range : before.entrySet()) {
            String path = range.getValue();
            if (!path.equals(after.get(range.getKey()))) continue;
            if (file ? isFile(path) && path.endsWith(suffix) : !isFile(path)) return range.getKey();
        }
        return null;
    }

    /** An entry's type, permission bits and size by lstat. */
    static String link(String path) {
        try {
            StructStat status = Os.lstat(path);
            String type = OsConstants.S_ISLNK(status.st_mode) ? "symlink" : "not a symlink";
            return type + " " + octal(status.st_mode & 07777) + ", links " + status.st_nlink + ", size "
                    + status.st_size;
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String lstat(String path) {
        try {
            Os.lstat(path);
            return "there";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String stat(String path) {
        try {
            Os.stat(path);
            return "there";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String readlink(String path, String mapped) {
        try {
            String target = Os.readlink(path);
            return target.equals(mapped) ? "the path its maps line names" : "another path than its maps line's";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String open(String path) {
        try {
            Os.close(Os.open(path, OsConstants.O_RDONLY | OsConstants.O_CLOEXEC, 0));
            return "a descriptor";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }
}
