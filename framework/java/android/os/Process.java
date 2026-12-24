/*
 * Interim (ADR-0039 step a): the getters of Android 15's android.os.Process that the app process needs before the
 * framework's own build, with their signatures from the tag's class; is64Bit for b3.1's Build. AOSP's Process replaces
 * it when framework.jar is built from the tag's sources (step b3/c): its sources pull in most of the framework, 80,799
 * javac errors on their own. Step c1 adds what UserHandle, HandlerThread, StrictMode and ContextImpl call, step c2c3
 * what Instrumentation calls, and the corpus harness's Displayed line the start times, which apps read too. The
 * The Unity test APK probe's blocker 7 adds the thread priorities, the tag's natives in libandroid_runtime.
 * setArgV0 and myProcessName name the process as the tag's do (the manifest's android:process). The rest of the
 * public API's members follow the tag's: the uid tests and constants, the SDK sandbox uid pair, the process's CPU
 * time and the names' uids and gids (natives as the tag's), no exclusive cores.
 */
package android.os;

import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import dalvik.system.VMRuntime;

public class Process {
    /**
     * The root uid, which holds every permission (step c1's ContextImpl).
     *
     * @hide
     */
    public static final int ROOT_UID = 0;

    /** The system's uid, which holds every permission too. */
    public static final int SYSTEM_UID = 1000;

    /**
     * As AOSP's: the uid of the Wi-Fi processes, which KeyProperties' namespaces name.
     *
     * @hide
     */
    public static final int WIFI_UID = 1010;

    /** As AOSP's: the uid of the telephony processes. */
    public static final int PHONE_UID = 1001;

    /** As AOSP's: the uid of the Bluetooth processes. */
    public static final int BLUETOOTH_UID = 1002;

    /** As AOSP's: the shell's uid (adb shell). */
    public static final int SHELL_UID = 2000;

    /**
     * As AOSP's: no pid, which an AttributionSource without one carries (ADR-0045).
     *
     * @hide
     */
    public static final int INVALID_PID = -1;

    // The uid ranges and gids of the tag's Process, which AOSP's UserHandle reads (step c1).

    /** @hide */
    public static final int SHARED_USER_GID = 9997;

    public static final int FIRST_APPLICATION_UID = 10000;

    public static final int LAST_APPLICATION_UID = 19999;

    /** @hide */
    public static final int FIRST_APPLICATION_CACHE_GID = 20000;

    /** @hide */
    public static final int FIRST_SDK_SANDBOX_UID = 20000;

    /** @hide */
    public static final int LAST_SDK_SANDBOX_UID = 29999;

    /** @hide */
    public static final int FIRST_SHARED_APPLICATION_GID = 50000;

    /** @hide */
    public static final int FIRST_APP_ZYGOTE_ISOLATED_UID = 90000;

    /** @hide */
    public static final int LAST_APP_ZYGOTE_ISOLATED_UID = 98999;

    /** @hide */
    public static final int FIRST_ISOLATED_UID = 99000;

    /** @hide */
    public static final int LAST_ISOLATED_UID = 99999;

    /** The tag's thread priorities, Linux nice values: an app thread's default, which HandlerThread takes. */
    public static final int THREAD_PRIORITY_DEFAULT = 0;

    public static final int THREAD_PRIORITY_LOWEST = 19;

    /** A background thread's priority, which AsyncTask's workers take. */
    public static final int THREAD_PRIORITY_BACKGROUND = 10;

    public static final int THREAD_PRIORITY_FOREGROUND = -2;

    public static final int THREAD_PRIORITY_DISPLAY = -4;

    /** The priority of a thread that shows the display's frames (Instrumentation's helper threads). */
    public static final int THREAD_PRIORITY_URGENT_DISPLAY = -8;

    public static final int THREAD_PRIORITY_VIDEO = -10;

    public static final int THREAD_PRIORITY_AUDIO = -16;

    public static final int THREAD_PRIORITY_URGENT_AUDIO = -19;

    public static final int THREAD_PRIORITY_MORE_FAVORABLE = -1;

    public static final int THREAD_PRIORITY_LESS_FAVORABLE = +1;

    /** The app's process ID, as getpid() answers. */
    public static final int myPid() {
        return Os.getpid();
    }

    /** The calling thread's ID, as gettid() answers. */
    public static final int myTid() {
        return Os.gettid();
    }

    /** The app's uid, as getuid() answers (ADR-0039 decision 3). */
    public static final int myUid() {
        return Os.getuid();
    }

    /** The app's user, as the tag's Process makes it, which Context.getUser returns (step c1). */
    public static UserHandle myUserHandle() {
        return UserHandle.of(UserHandle.getUserId(myUid()));
    }

    /** Whether the uid is an isolated process's, as the tag's isIsolated tells it. Minato's app never is. */
    public static final boolean isIsolated(int uid) {
        int appId = UserHandle.getAppId(uid);
        return (appId >= FIRST_ISOLATED_UID && appId <= LAST_ISOLATED_UID)
                || (appId >= FIRST_APP_ZYGOTE_ISOLATED_UID && appId <= LAST_APP_ZYGOTE_ISOLATED_UID);
    }

    /** As the tag's isIsolatedUid: whether the uid is an isolated process's or an app zygote's. */
    public static final boolean isIsolatedUid(int uid) {
        return isIsolated(uid);
    }

    /** As the tag's: whether this process is isolated, which Minato's app process never is. */
    public static final boolean isIsolated() {
        return isIsolated(myUid());
    }

    /** As the tag's: whether the uid is an app's, as UserHandle.isApp tells it (androidx.core's ProcessCompat asks). */
    public static boolean isApplicationUid(int uid) {
        int appId = UserHandle.getAppId(uid);
        return appId >= FIRST_APPLICATION_UID && appId <= LAST_APPLICATION_UID;
    }

    /** As the tag's: the uid of the SDK sandbox that belongs to the app's uid. */
    public static final int getSdkSandboxUidForAppUid(int uid) {
        return uid + (FIRST_SDK_SANDBOX_UID - FIRST_APPLICATION_UID);
    }

    /** As the tag's: the app's uid that the SDK sandbox's uid belongs to. */
    public static final int getAppUidForSdkSandboxUid(int uid) {
        return uid - (FIRST_SDK_SANDBOX_UID - FIRST_APPLICATION_UID);
    }

    /** As the tag's, deprecated: always true. */
    @Deprecated
    public static final boolean supportsProcesses() {
        return true;
    }

    /** As the tag's: the CPU time the process has used, in milliseconds (CLOCK_PROCESS_CPUTIME_ID; 0 if it fails). */
    public static final native long getElapsedCpuTime();

    /** As the tag's: the uid of a user name (getpwnam), a number as itself, -1 for an unknown one. */
    public static final native int getUidForName(String name);

    /** As the tag's: the gid of a group name (getgrnam), a number as itself, -1 for an unknown one. */
    public static final native int getGidForName(String name);

    /**
     * As the tag's where the device reserves no CPU cores for the app in front: none. iOS reserves none for an app
     * and tells nothing of its cores' use.
     */
    public static int[] getExclusiveCores() {
        return new int[0];
    }

    /** Whether the uid is an SDK sandbox's, as the tag's tells it, which Environment asks. Minato's app never is. */
    public static boolean isSdkSandboxUid(int uid) {
        uid = UserHandle.getAppId(uid);
        return uid >= FIRST_SDK_SANDBOX_UID && uid <= LAST_SDK_SANDBOX_UID;
    }

    /**
     * As the tag's (android_util_Process.cpp): a thread's nice value, from -20 to 19, by libutils'
     * androidSetThreadPriority, which leaves a thread alone whose getpriority already gives the value. The runtime
     * keeps a nice value per thread; iOS's scheduling does not see it, and there are no task profiles (a named
     * difference). IllegalArgumentException for an unknown thread, SecurityException without permission.
     */
    public static final native void setThreadPriority(int tid, int priority)
            throws IllegalArgumentException, SecurityException;

    /** As the tag's: the calling thread's nice value, as setThreadPriority(myTid(), priority). */
    public static final native void setThreadPriority(int priority)
            throws IllegalArgumentException, SecurityException;

    /** As the tag's: a thread's nice value, the caller's for 0; IllegalArgumentException for an unknown thread. */
    public static final native int getThreadPriority(int tid) throws IllegalArgumentException;

    /** As the tag's: the signals of sendSignal. */
    public static final int SIGNAL_QUIT = 3;
    public static final int SIGNAL_KILL = 9;
    public static final int SIGNAL_USR1 = 10;

    /** Sends a signal to the process, as the tag's, with its log line. */
    public static final void sendSignal(int pid, int signal) {
        if (pid > 0) {
            Log.i("Process", "Sending signal. PID: " + pid + " SIG: " + signal);
            if (signal == SIGNAL_KILL && pid == myPid()) {
                // Minato's: who ends the app, by family only (SelfKill), for a session that ends without a cause.
                // Not gated: the guest's environment has no MINATO_LOADER_LOG, and a process kills itself once.
                Log.w("apkrt", com.android.minato.os.SelfKill.describe(Thread.currentThread().getStackTrace(),
                        Looper.myLooper() == Looper.getMainLooper()));
            }
            try {
                Os.kill(pid, signal);
            } catch (ErrnoException e) {
                // As the tag's: kill's result is not checked.
            }
        }
    }

    /** Sends SIGKILL to the process, as the tag's. */
    public static final void killProcess(int pid) {
        sendSignal(pid, SIGNAL_KILL);
    }

    /** Whether the VM runs 64-bit code, as the tag's Process asks VMRuntime. */
    public static final boolean is64Bit() {
        return VMRuntime.getRuntime().is64Bit();
    }

    /** As AOSP's: no uid; BroadcastReceiver's pending result starts with it. */
    public static final int INVALID_UID = -1;

    /** Whether this is an SDK sandbox's process, whose activities Instrumentation checks: never on Minato. */
    public static boolean isSdkSandbox() {
        return false;
    }

    // When the process started, as the tag's keeps it: ActivityThread's bind sets them, as handleBindApplication does.
    private static long sStartElapsedRealtime;
    private static long sStartUptimeMillis;
    private static long sStartRequestedElapsedRealtime;
    private static long sStartRequestedUptimeMillis;

    /** As AOSP's: the elapsedRealtime at which the process started, before the app's code ran. */
    public static long getStartElapsedRealtime() {
        return sStartElapsedRealtime;
    }

    /** As AOSP's: the uptimeMillis at which the process started, before the app's code ran. */
    public static long getStartUptimeMillis() {
        return sStartUptimeMillis;
    }

    /** As AOSP's: the elapsedRealtime at which the system was about to start the process. */
    public static long getStartRequestedElapsedRealtime() {
        return sStartRequestedElapsedRealtime;
    }

    /** As AOSP's: the uptimeMillis at which the system was about to start the process. */
    public static long getStartRequestedUptimeMillis() {
        return sStartRequestedUptimeMillis;
    }

    /** @hide ActivityThread's at the bind, as AOSP's handleBindApplication calls it. */
    public static final void setStartTimes(long elapsedRealtime, long uptimeMillis,
            long startRequestedElapsedRealtime, long startRequestedUptime) {
        sStartElapsedRealtime = elapsedRealtime;
        sStartUptimeMillis = uptimeMillis;
        sStartRequestedElapsedRealtime = startRequestedElapsedRealtime;
        sStartRequestedUptimeMillis = startRequestedUptime;
    }

    /**
     * The process name set via {@link #setArgV0(String)}.
     */
    private static String sArgV0;

    /**
     * As AOSP's: names the process. ActivityThread's bind calls it with the process name, as handleBindApplication
     * does; the native, as the tag's, names the calling thread with the name's last 15 characters and writes the name
     * into app_process's argument block, which /proc/self/cmdline reads.
     *
     * {@hide}
     */
    public static void setArgV0(String text) {
        sArgV0 = text;
        setArgV0Native(text);
    }

    private static native void setArgV0Native(String text);

    /**
     * Return the name of this process. By default, the process name is the same as the app's
     * package name, but this can be changed using {@code android:process}.
     */
    public static String myProcessName() {
        // Note this could be different from the actual process name if someone changes the
        // process name using native code (using pthread_setname_np()). But sArgV0
        // is the name that the system thinks this process has.
        return sArgV0;
    }
}
