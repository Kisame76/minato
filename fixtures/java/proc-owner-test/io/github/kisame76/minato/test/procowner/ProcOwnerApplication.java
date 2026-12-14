package io.github.kisame76.minato.test.procowner;

import android.app.Application;
import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.util.Arrays;

/**
 * Who owns an app's own /proc entries, and what access and open give it there, as Android 15's kernel shows them to an
 * app (Linux 6.6, fs/proc/base.c, task_dump_owner): a process that is not dumpable, which zygote leaves an app that is
 * neither debuggable nor profileable from the shell, sees root's entries, except its directories of mode 0555
 * (/proc/<pid>, task, task/<tid>, fdinfo, net, attr), which keep its euid; a dumpable one sees its own. /proc itself,
 * its system-wide files and the /proc/self link are root's always. Its threads' task/<tid>/comm it may read and write
 * whoever owns them (proc_tid_comm_permission), /proc/self/comm only by the owner bits, and its fd folder it may list
 * (proc_fd_permission). The twins
 * proc-owner-test-debuggable (android:debuggable) and proc-owner-test-profileable (profileable android:shell) run this
 * same code.
 * Logged in attachBaseContext under the app's name (proc-owner-test or its twin's): the app's FLAG_DEBUGGABLE and
 * PR_GET_DUMPABLE; one line per entry the runtime serves, and per file of mode 0400 or 0600, with lstat's type, mode
 * and owner, and for files
 * access(R_OK), access(W_OK) and open; then a few entries after PR_SET_DUMPABLE(1) and PR_SET_DUMPABLE(0), and the
 * start's value set back. Owners are written as whose they are, never as numbers, and a thread or descriptor number
 * as <tid> or <n>. Under the name with "-device", shown and not compared: the entries the runtime does not serve, and
 * every entry of /proc/self by readdir with its type, mode and owner (the kernel's whole table on this device).
 */
public class ProcOwnerApplication extends Application {
    /** The app's name, its log tag: android-reference.sh reads each app's lines by it. */
    static String tag = "proc-owner-test";
    /** prctl options (include/uapi/linux/prctl.h). */
    static final int PR_GET_DUMPABLE = 3, PR_SET_DUMPABLE = 4;
    /** O_DIRECTORY on arm64 (arch/arm64/include/uapi/asm/fcntl.h), which OsConstants does not make public. */
    static final int O_DIRECTORY = 040000;

    /** What a line checks of an entry. */
    enum Kind { DIRECTORY, DIRECTORY_FOLLOWED, LINK, FILE, WRITABLE_FILE }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        String packageName = base.getPackageName();
        if (packageName.endsWith(".debuggable")) tag = "proc-owner-test-debuggable";
        if (packageName.endsWith(".profileable")) tag = "proc-owner-test-profileable";
        boolean debuggable = (base.getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        Log.i(tag, "FLAG_DEBUGGABLE: " + (debuggable ? "set" : "clear"));
        String start = dumpable();
        Log.i(tag, "PR_GET_DUMPABLE: " + start);

        String task = "/proc/self/task/" + Os.gettid();
        String pid = "/proc/" + Os.getpid();
        // A descriptor of the app's own, for fd/<n> and fdinfo/<n>.
        ParcelFileDescriptor held = hold(base);
        String fd = held == null ? null : "/proc/self/fd/" + held.getFd();
        String fdinfo = held == null ? null : "/proc/self/fdinfo/" + held.getFd();

        // The entries the runtime serves (proc.cpp's stat_entry), compared.
        entry("/proc", "/proc", Kind.DIRECTORY);
        entry("/proc/cpuinfo", "/proc/cpuinfo", Kind.FILE);
        entry("/proc/meminfo", "/proc/meminfo", Kind.FILE);
        entry("/proc/self", "/proc/self", Kind.LINK);
        entry("/proc/self by stat", "/proc/self", Kind.DIRECTORY_FOLLOWED);
        entry("/proc/<pid>", pid, Kind.DIRECTORY);
        for (String name : new String[] {"stat", "maps", "smaps", "cmdline", "status"}) {
            entry("/proc/self/" + name, "/proc/self/" + name, Kind.FILE);
        }
        entry("/proc/self/comm", "/proc/self/comm", Kind.WRITABLE_FILE);
        entry("/proc/self/task", "/proc/self/task", Kind.DIRECTORY);
        entry("/proc/self/task/<tid>", task, Kind.DIRECTORY);
        entry("/proc/self/task/<tid>/comm", task + "/comm", Kind.WRITABLE_FILE);
        entry("/proc/self/task/<tid>/stat", task + "/stat", Kind.FILE);
        entry("/proc/self/task/<tid>/status", task + "/status", Kind.FILE);
        for (String name : new String[] {"exe", "cwd", "root"}) {
            entry("/proc/self/" + name, "/proc/self/" + name, Kind.LINK);
        }
        entry("/proc/self/map_files", "/proc/self/map_files", Kind.DIRECTORY);
        entry("/proc/self/fd", "/proc/self/fd", Kind.DIRECTORY);
        if (fd != null) entry("/proc/self/fd/<n>", fd, Kind.LINK);
        entry("/proc/self/fdinfo", "/proc/self/fdinfo", Kind.DIRECTORY);
        if (fdinfo != null) entry("/proc/self/fdinfo/<n>", fdinfo, Kind.FILE);
        // The files of mode 0400 and 0600, which the runtime does not serve: refused to an app that is not dumpable by
        // generic_permission (root's, no bits for others), opened by one that is.
        for (String name : new String[] {"environ", "auxv", "personality", "syscall", "stack", "pagemap", "io",
                "mountstats", "mem"}) {
            entry("/proc/self/" + name, "/proc/self/" + name, Kind.FILE);
        }

        flip("after PR_SET_DUMPABLE(1)", 1, task);
        flip("after PR_SET_DUMPABLE(0)", 0, task);
        Log.i(tag, "PR_SET_DUMPABLE(2): " + setDumpable(2));
        Log.i(tag, "the start's value set back: " + setDumpable(Integer.parseInt(start.split(" ")[0]))
                + ", PR_GET_DUMPABLE " + dumpable());

        // Not served by the runtime: shown only.
        for (String name : new String[] {"ns", "net", "attr"}) {
            Log.i(tag + "-device", "/proc/self/" + name + ": " + describe("/proc/self/" + name, Kind.DIRECTORY));
        }
        table();
        close(held);
        Log.i(tag, "done");
    }

    /** One compared line: `label` and what `path` gives as `kind`. */
    static void entry(String label, String path, Kind kind) {
        Log.i(tag, label + ": " + describe(path, kind));
    }

    static String describe(String path, Kind kind) {
        StringBuilder line = new StringBuilder(status(path, kind == Kind.DIRECTORY_FOLLOWED));
        switch (kind) {
            case DIRECTORY:
            case DIRECTORY_FOLLOWED:
                line.append("; access R|X ").append(access(path, OsConstants.R_OK | OsConstants.X_OK));
                line.append("; opened ").append(open(path, OsConstants.O_RDONLY | O_DIRECTORY));
                break;
            case LINK:
                break;  // access and open follow the link to its target, which is not /proc's
            case FILE:
            case WRITABLE_FILE:
                line.append("; access R ").append(access(path, OsConstants.R_OK));
                line.append(", W ").append(access(path, OsConstants.W_OK));
                line.append("; opened for reading ").append(open(path, OsConstants.O_RDONLY));
                if (kind == Kind.WRITABLE_FILE) {
                    // Opened only: nothing is written, so the thread keeps its name.
                    line.append(", for writing ").append(open(path, OsConstants.O_WRONLY));
                }
                break;
        }
        return line.toString();
    }

    /** lstat's (or stat's) type, permission bits and owner. */
    static String status(String path, boolean follow) {
        try {
            StructStat status = follow ? Os.stat(path) : Os.lstat(path);
            return type(status.st_mode) + " " + octal(status.st_mode & 07777) + " " + owner(status);
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String type(int mode) {
        if (OsConstants.S_ISDIR(mode)) return "dir";
        if (OsConstants.S_ISLNK(mode)) return "link";
        if (OsConstants.S_ISREG(mode)) return "file";
        return "other";
    }

    /** Whose the entry is: root's, the app's own, or another uid's; and the group when it is not the owner's. */
    static String owner(StructStat status) {
        String user = whose(status.st_uid);
        String group = whose(status.st_gid);
        return user.equals(group) ? user : user + ", group " + group;
    }

    static String whose(int id) {
        if (id == 0) return "root's";
        return id == Os.getuid() ? "the app's own" : "another uid's";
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

    static String access(String path, int mode) {
        try {
            return Os.access(path, mode) ? "allowed" : "refused";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    static String open(String path, int flags) {
        try {
            FileDescriptor descriptor = Os.open(path, flags | OsConstants.O_CLOEXEC, 0);
            Os.close(descriptor);
            return "ok";
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    /** PR_GET_DUMPABLE's answer, or its errno. */
    static String dumpable() {
        try {
            return Integer.toString(Os.prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));
        } catch (ErrnoException thrown) {
            return "-1 " + errno(thrown);
        }
    }

    static String setDumpable(int value) {
        try {
            return Integer.toString(Os.prctl(PR_SET_DUMPABLE, value, 0, 0, 0));
        } catch (ErrnoException thrown) {
            return errno(thrown);
        }
    }

    /** PR_SET_DUMPABLE(`value`), then the owners of a few entries and whether environ and the comm files open. */
    static void flip(String label, int value, String task) {
        Log.i(tag, label + ": " + setDumpable(value) + ", PR_GET_DUMPABLE " + dumpable());
        Log.i(tag, label + ": /proc/self/status " + status("/proc/self/status", false));
        Log.i(tag, label + ": /proc/self/task/<tid> " + status(task, false));
        Log.i(tag, label + ": /proc/self/map_files " + status("/proc/self/map_files", false));
        Log.i(tag, label + ": /proc/self/fd " + status("/proc/self/fd", false));
        Log.i(tag, label + ": /proc/self/exe " + status("/proc/self/exe", false));
        Log.i(tag, label + ": /proc/self/environ opened " + open("/proc/self/environ", OsConstants.O_RDONLY));
        Log.i(tag, label + ": /proc/self/comm opened for writing " + open("/proc/self/comm", OsConstants.O_WRONLY));
        Log.i(tag, label + ": /proc/self/task/<tid>/comm opened for writing "
                + open(task + "/comm", OsConstants.O_WRONLY));
    }

    /** Every entry of /proc/self by readdir, sorted, with lstat's type, mode and owner: shown only. */
    static void table() {
        String[] names = new File("/proc/self").list();
        if (names == null) {
            Log.i(tag + "-device", "/proc/self's list: none");
            return;
        }
        Arrays.sort(names);
        StringBuilder line = new StringBuilder();
        for (String name : names) {
            String entry = name + " " + status("/proc/self/" + name, false);
            if (line.length() + entry.length() > 900) {
                Log.i(tag + "-device", "/proc/self: " + line);
                line.setLength(0);
            }
            line.append(line.length() == 0 ? "" : "; ").append(entry);
        }
        if (line.length() > 0) Log.i(tag + "-device", "/proc/self: " + line);
    }

    /** A descriptor of a file of the app's own, held for fd/<n>; null when none opens. */
    static ParcelFileDescriptor hold(Context base) {
        try {
            File file = new File(base.getCacheDir(), "held");
            if (!file.exists() && !file.createNewFile()) return null;
            return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
        } catch (IOException thrown) {
            Log.i(tag, "a held file: " + thrown.getClass().getSimpleName());
            return null;
        }
    }

    static void close(ParcelFileDescriptor held) {
        if (held == null) return;
        try {
            held.close();
        } catch (IOException ignored) {
            // closing a descriptor of our own: nothing to log
        }
    }
}
