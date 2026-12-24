package io.github.kisame76.minato.test.frameworkanswers;

import android.app.Activity;
import android.app.Application;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.IntentSender;
import android.content.ServiceConnection;
import android.content.pm.ApkChecksum;
import android.content.pm.Checksum;
import android.content.pm.PackageManager;
import android.content.res.XmlResourceParser;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Process;
import android.os.UserHandle;
import android.transition.TransitionManager;
import android.util.Log;
import android.view.Display;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;

import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.IntConsumer;

/**
 * Framework members whose base bodies threw or that resolved to nothing, as an ordinary app meets them: each logged
 * with its answer or the class of what it throws. The application's context answers first; the launcher activity's
 * answers when it resumes, then "done". Every state the test changes on the device (enabled settings, a MIME group,
 * a sticky broadcast) is put back before the end, so that a second run starts as the first.
 */
public class AnswersApplication extends Application {
    private static final String TAG = "framework-answers-test";
    private static final String PREFIX = "io.github.kisame76.minato.test.frameworkanswers.";
    private static final String ABSENT = "io.github.kisame76.minato.test.absent";
    private static final String STICKY = PREFIX + "STICKY";

    interface Probe {
        Object call() throws Throwable;
    }

    static void log(String name, Probe probe) {
        String result;
        try {
            result = show(probe.call());
        } catch (Throwable e) {
            result = "throws " + e.getClass().getName();
        }
        Log.i(TAG, name + ": " + result);
    }

    private static String show(Object value) {
        if (value == null) return "null";
        if (value instanceof boolean[]) return Arrays.toString((boolean[]) value);
        if (value instanceof int[]) return Arrays.toString((int[]) value);
        if (value instanceof Set) return new TreeSet<Object>((Set<?>) value).toString();
        if (value instanceof PackageManager.Property) {
            PackageManager.Property p = (PackageManager.Property) value;
            String kind = p.isBoolean() ? "boolean " + p.getBoolean() : p.isInteger() ? "integer " + p.getInteger()
                    : p.isFloat() ? "float " + p.getFloat() : p.isString() ? "string " + p.getString()
                    : p.isResourceId() ? "resource " + (p.getResourceId() == android.R.drawable.sym_def_app_icon)
                    : "unknown";
            return kind + " of " + p.getPackageName() + "/" + p.getClassName();
        }
        return String.valueOf(value);
    }

    /** A connection of its own for each bind: LoadedApk keeps a connection's handler or executor from its first bind. */
    private static ServiceConnection connection() {
        return new ServiceConnection() {
            @Override
            public void onServiceConnected(ComponentName name, IBinder service) {
            }

            @Override
            public void onServiceDisconnected(ComponentName name) {
            }
        };
    }

    @Override
    public void onCreate() {
        super.onCreate();
        packageAnswers();
        contextAnswers();
        processAnswers();
        registerActivityLifecycleCallbacks(new ActivityLifecycleCallbacks() {
            private boolean mDone;

            @Override
            public void onActivityResumed(Activity activity) {
                if (!mDone) {
                    mDone = true;
                    activityAnswers(activity);
                    // A view finds its window's back dispatcher once the window holds it: posted, this runs after
                    // the decor view is attached, which happens after onResume.
                    final View decor = activity.getWindow().getDecorView();
                    decor.post(() -> {
                        // Asked here, not in onCreate: Android starts the process while the launcher pauses and
                        // unstops the package only after that pause, so onCreate may see either answer.
                        log("stopped", () -> activity.getPackageManager().isPackageStopped(activity.getPackageName()));
                        log("back dispatcher of a view", () -> activity.findViewById(android.R.id.content)
                                .findOnBackInvokedDispatcher() != null);
                        Log.i(TAG, "done");
                    });
                }
            }

            @Override
            public void onActivityCreated(Activity activity, Bundle state) {
            }

            @Override
            public void onActivityStarted(Activity activity) {
            }

            @Override
            public void onActivityPaused(Activity activity) {
            }

            @Override
            public void onActivityStopped(Activity activity) {
            }

            @Override
            public void onActivitySaveInstanceState(Activity activity, Bundle state) {
            }

            @Override
            public void onActivityDestroyed(Activity activity) {
            }
        });
    }

    private void packageAnswers() {
        final PackageManager pm = getPackageManager();
        final String own = getPackageName();
        log("target sdk", () -> pm.getTargetSdkVersion(own));
        log("target sdk, android", () -> pm.getTargetSdkVersion("android")
                == pm.getApplicationInfo("android", 0).targetSdkVersion);
        log("target sdk, unknown", () -> pm.getTargetSdkVersion(ABSENT));
        log("can query itself", () -> pm.canPackageQuery(own, own));
        log("can query android", () -> pm.canPackageQuery(own, "android"));
        log("can query both", () -> pm.canPackageQuery(own, new String[] {own, "android"}));
        log("can query, unknown target", () -> pm.canPackageQuery(own, ABSENT));
        log("can query, unknown source", () -> pm.canPackageQuery(ABSENT, own));
        log("stopped, unknown", () -> pm.isPackageStopped(ABSENT));
        log("suspended", () -> pm.isPackageSuspended(own));
        log("suspended, unknown", () -> pm.isPackageSuspended(ABSENT));
        log("suspended, self", () -> pm.isPackageSuspended());
        log("suspended extras", () -> pm.getSuspendedPackageAppExtras());
        log("module info", () -> pm.getModuleInfo(own, 0));
        log("installed modules", () -> pm.getInstalledModules(0) != null);
        log("archived package", () -> pm.getArchivedPackage(own).getPackageName());
        log("archived package, unknown", () -> pm.getArchivedPackage(ABSENT));
        log("archivable", () -> pm.isAppArchivable(own));
        log("archivable, unknown", () -> pm.isAppArchivable(ABSENT));
        log("synthetic details activity", () -> pm.getSyntheticAppDetailsActivityEnabled(own));
        log("synthetic details activity, unknown", () -> pm.getSyntheticAppDetailsActivityEnabled(ABSENT));
        log("relinquish update ownership", () -> {
            pm.relinquishUpdateOwnership(own);
            return "ok";
        });
        log("relinquish update ownership, unknown", () -> {
            pm.relinquishUpdateOwnership(ABSENT);
            return "ok";
        });
        log("launch sender", () -> pm.getLaunchIntentSenderForPackage(own).getCreatorPackage());
        log("launch sender, unknown", () -> pm.getLaunchIntentSenderForPackage(ABSENT).getCreatorPackage());

        // Properties: the application's of each type, the activity's and the service's of one name.
        log("property, text", () -> pm.getProperty(PREFIX + "TEXT", own));
        log("property, number", () -> pm.getProperty(PREFIX + "NUMBER", own));
        log("property, ratio", () -> pm.getProperty(PREFIX + "RATIO", own));
        log("property, icon", () -> pm.getProperty(PREFIX + "ICON", own));
        log("property, missing", () -> pm.getProperty(PREFIX + "MISSING", own));
        log("property, unknown package", () -> pm.getProperty(PREFIX + "TEXT", ABSENT));
        log("property, activity", () -> pm.getProperty(PREFIX + "FLAG",
                new ComponentName(own, "android.app.Activity")));
        log("property, service", () -> pm.getProperty(PREFIX + "FLAG", new ComponentName(own, PREFIX + "ProbeService")));
        log("property, no component", () -> pm.getProperty(PREFIX + "FLAG", new ComponentName(own, PREFIX + "None")));
        log("application properties", () -> pm.queryApplicationProperty(PREFIX + "TEXT").size());
        log("activity properties", () -> show(pm.queryActivityProperty(PREFIX + "FLAG").get(0)));
        log("service properties", () -> show(pm.queryServiceProperty(PREFIX + "FLAG").get(0)));
        log("receiver properties", () -> pm.queryReceiverProperty(PREFIX + "FLAG").size());
        log("provider properties", () -> pm.queryProviderProperty(PREFIX + "FLAG").size());

        // MIME groups: the group starts empty, its types then reach the filter, and it is emptied again.
        final Intent send = new Intent(Intent.ACTION_SEND).setType("text/plain").setPackage(own);
        log("mime group", () -> pm.getMimeGroup("shared"));
        log("mime group, matches before", () -> pm.queryIntentActivities(send, 0).size());
        log("mime group, set", () -> {
            pm.setMimeGroup("shared", Collections.singleton("text/plain"));
            return pm.getMimeGroup("shared");
        });
        log("mime group, matches after", () -> pm.queryIntentActivities(send, 0).size());
        log("mime group, unknown", () -> pm.getMimeGroup("unknown"));
        log("mime group, set unknown", () -> {
            pm.setMimeGroup("unknown", Collections.singleton("text/plain"));
            return "ok";
        });
        log("mime group, long type", () -> {
            char[] subtype = new char[260];
            Arrays.fill(subtype, 'a');
            pm.setMimeGroup("shared", Collections.singleton("text/" + new String(subtype)));
            return "ok";
        });
        log("mime group, emptied", () -> {
            pm.setMimeGroup("shared", Collections.emptySet());
            return pm.getMimeGroup("shared");
        });

        // Enabled settings, several at once: duplicates and a DONT_KILL_APP conflict are refused, then a valid pair.
        final ComponentName alias = new ComponentName(own, "android.app.AliasActivity");
        final ComponentName service = new ComponentName(own, PREFIX + "ProbeService");
        final int disabled = PackageManager.COMPONENT_ENABLED_STATE_DISABLED;
        final int keep = PackageManager.DONT_KILL_APP;
        log("enabled settings, duplicate", () -> {
            pm.setComponentEnabledSettings(Arrays.asList(
                    new PackageManager.ComponentEnabledSetting(alias, disabled, keep),
                    new PackageManager.ComponentEnabledSetting(alias, disabled, keep)));
            return "ok";
        });
        log("enabled settings, conflict", () -> {
            pm.setComponentEnabledSettings(Arrays.asList(
                    new PackageManager.ComponentEnabledSetting(alias, disabled, keep),
                    new PackageManager.ComponentEnabledSetting(service, disabled, 0)));
            return "ok";
        });
        log("enabled settings, missing component", () -> {
            pm.setComponentEnabledSettings(Collections.singletonList(new PackageManager.ComponentEnabledSetting(
                    new ComponentName(own, PREFIX + "None"), disabled, keep)));
            return "ok";
        });
        log("enabled settings", () -> {
            pm.setComponentEnabledSettings(Arrays.asList(
                    new PackageManager.ComponentEnabledSetting(alias, disabled, keep),
                    new PackageManager.ComponentEnabledSetting(service, disabled, keep)));
            return pm.getComponentEnabledSetting(alias) + " " + pm.getComponentEnabledSetting(service);
        });
        log("enabled settings, back", () -> {
            int none = PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
            pm.setComponentEnabledSettings(Arrays.asList(
                    new PackageManager.ComponentEnabledSetting(alias, none, keep),
                    new PackageManager.ComponentEnabledSetting(service, none, keep)));
            return pm.getComponentEnabledSetting(alias) + " " + pm.getComponentEnabledSetting(service);
        });

        // The APK's own manifest through the parser, and its whole-file SHA-256.
        final File apk = new File(getApplicationInfo().sourceDir);
        // The whole document, read inside the callback: the parser must stay valid while the APK's assets close.
        log("manifest", () -> pm.parseAndroidManifest(apk, (XmlResourceParser parser) -> {
            try {
                String root = null;
                int elements = 0;
                for (int event = parser.next(); event != XmlResourceParser.END_DOCUMENT; event = parser.next()) {
                    if (event == XmlResourceParser.START_TAG) {
                        if (elements++ == 0) {
                            root = parser.getName() + " " + parser.getAttributeValue(null, "package");
                        }
                    }
                }
                return root + ", elements " + elements;
            } catch (Exception e) {
                return "fails " + e.getClass().getName();
            }
        }));
        log("manifest, missing file", () -> pm.parseAndroidManifest(new File(apk.getParent(), "missing.apk"),
                parser -> "parsed"));
        log("checksums", () -> {
            AtomicReference<List<ApkChecksum>> got = new AtomicReference<>();
            CountDownLatch latch = new CountDownLatch(1);
            pm.requestChecksums(own, false, Checksum.TYPE_WHOLE_SHA256, PackageManager.TRUST_NONE, checksums -> {
                got.set(checksums);
                latch.countDown();
            });
            if (!latch.await(10, TimeUnit.SECONDS)) {
                return "no answer";
            }
            byte[] expected = sha256(apk);
            for (ApkChecksum checksum : got.get()) {
                if (checksum.getType() == Checksum.TYPE_WHOLE_SHA256 && checksum.getSplitName() == null) {
                    return "whole sha-256 " + Arrays.equals(expected, checksum.getValue());
                }
            }
            return "no whole sha-256";
        });
        log("checksums, unknown", () -> {
            pm.requestChecksums(ABSENT, false, Checksum.TYPE_WHOLE_SHA256, PackageManager.TRUST_NONE, c -> { });
            return "ok";
        });
        log("checksums, no installers", () -> {
            pm.requestChecksums(own, false, Checksum.TYPE_WHOLE_SHA256, new ArrayList<>(), c -> { });
            return "ok";
        });
    }

    private static byte[] sha256(File file) throws Exception {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        try (InputStream in = new FileInputStream(file)) {
            byte[] buffer = new byte[65536];
            for (int n; (n = in.read(buffer)) > 0; ) {
                digest.update(buffer, 0, n);
            }
        }
        return digest.digest();
    }

    private void contextAnswers() {
        final Context app = this;
        log("device context", () -> app.createDeviceContext(Context.DEVICE_ID_DEFAULT).getDeviceId());
        log("device context, other", () -> app.createDeviceContext(5));
        log("device context, invalid", () -> app.createDeviceContext(Context.DEVICE_ID_INVALID));
        final IntConsumer listener = id -> Log.i(TAG, "device id changed");
        log("device id listener", () -> {
            app.registerDeviceIdChangeListener(app.getMainExecutor(), listener);
            return "ok";
        });
        log("device id listener, twice", () -> {
            app.registerDeviceIdChangeListener(app.getMainExecutor(), listener);
            return "ok";
        });
        log("device id listener, removed twice", () -> {
            app.unregisterDeviceIdChangeListener(listener);
            app.unregisterDeviceIdChangeListener(listener);
            return "ok";
        });
        log("device id listener, no executor", () -> {
            app.registerDeviceIdChangeListener(null, listener);
            return "ok";
        });
        final int overlay = WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY;
        log("window context, application", () -> app.createWindowContext(overlay, null));
        log("window context, display", () -> {
            Display display = app.getSystemService(DisplayManager.class).getDisplay(Display.DEFAULT_DISPLAY);
            Context window = app.createWindowContext(display, overlay, null);
            return "ui " + window.isUiContext() + ", display " + window.getDisplay().getDisplayId()
                    + ", window manager " + (window.getSystemService(WindowManager.class) != null);
        });
        log("window context, no display", () -> app.createWindowContext(null, overlay, null));

        final Intent probe = new Intent().setClassName(app, PREFIX + "ProbeService");
        log("isolated bind, no instance", () -> app.bindIsolatedService(probe, Context.BIND_AUTO_CREATE, null,
                app.getMainExecutor(), connection()));
        log("isolated bind, service not isolated", () -> app.bindIsolatedService(probe, Context.BIND_AUTO_CREATE,
                "one", app.getMainExecutor(), connection()));
        log("service group, not bound", () -> {
            app.updateServiceGroup(connection(), 1, 0);
            return "ok";
        });
        log("bind as user, own", () -> {
            ServiceConnection connection = connection();
            boolean bound = app.bindServiceAsUser(probe, connection, Context.BIND_AUTO_CREATE, Process.myUserHandle());
            app.updateServiceGroup(connection, 1, 0);
            app.unbindService(connection);
            return bound + ", group ok";
        });
        log("bind as user, other", () -> app.bindServiceAsUser(probe, connection(), Context.BIND_AUTO_CREATE,
                UserHandle.getUserHandleForUid(Process.myUid() + 10 * 100000)));

        final int read = Intent.FLAG_GRANT_READ_URI_PERMISSION;
        log("content uri permission, own provider", () -> app.checkContentUriPermissionFull(
                Uri.parse("content://" + PREFIX + "provider/item"), Process.myPid(), Process.myUid(), read));
        log("content uri permission, unknown provider", () -> app.checkContentUriPermissionFull(
                Uri.parse("content://" + ABSENT + ".provider/item"), Process.myPid(), Process.myUid(), read));

        // Sticky broadcasts: kept by the last one sent, answered at registration, gone after their removal.
        final IntentFilter filter = new IntentFilter(STICKY);
        log("sticky", () -> {
            app.sendStickyBroadcast(new Intent(STICKY).setPackage(getPackageName()).putExtra("n", 1));
            app.sendStickyBroadcast(new Intent(STICKY).setPackage(getPackageName()).putExtra("n", 2), null);
            Intent kept = app.registerReceiver(null, filter, Context.RECEIVER_NOT_EXPORTED);
            return kept == null ? "none" : "n " + kept.getIntExtra("n", 0);
        });
        log("sticky, removed", () -> {
            app.removeStickyBroadcast(new Intent(STICKY).setPackage(getPackageName()));
            Intent kept = app.registerReceiver(null, filter, Context.RECEIVER_NOT_EXPORTED);
            return kept == null ? "none" : "n " + kept.getIntExtra("n", 0);
        });
        log("sticky, component", () -> {
            app.sendStickyBroadcast(new Intent(STICKY).setClassName(app, PREFIX + "None"));
            return "ok";
        });
    }

    private void processAnswers() {
        final int uid = Process.myUid();
        log("application uid", () -> Process.isApplicationUid(uid) + " " + Process.isApplicationUid(Process.SYSTEM_UID));
        log("isolated", () -> Process.isIsolated() + " " + Process.isIsolatedUid(uid) + " "
                + Process.isIsolatedUid(99000) + " " + Process.isIsolatedUid(90000));
        log("sdk sandbox uids", () -> Process.getSdkSandboxUidForAppUid(10005) + " "
                + Process.getAppUidForSdkSandboxUid(20005));
        log("supports processes", Process::supportsProcesses);
        log("uids", () -> Process.SHELL_UID + " " + Process.PHONE_UID + " " + Process.BLUETOOTH_UID);
        log("uid for name", () -> Process.getUidForName("shell") + " " + Process.getUidForName("1234") + " "
                + Process.getUidForName("") + " " + Process.getUidForName("nosuchname"));
        log("gid for name", () -> Process.getGidForName("inet") + " " + Process.getGidForName("nosuchname"));
        log("uid for null", () -> Process.getUidForName(null));
        log("cpu time", () -> Process.getElapsedCpuTime() > 0);

        log("work source", () -> {
            int unset = Binder.getCallingWorkSourceUid();
            long token = Binder.setCallingWorkSourceUid(1234);
            int set = Binder.getCallingWorkSourceUid();
            long cleared = Binder.clearCallingWorkSource();
            int afterClear = Binder.getCallingWorkSourceUid();
            Binder.restoreCallingWorkSource(cleared);
            int restored = Binder.getCallingWorkSourceUid();
            Binder.restoreCallingWorkSource(token);
            String answers = unset + " " + set + " " + afterClear + " " + restored + " "
                    + Binder.getCallingWorkSourceUid() + ", tokens " + token + " " + cleared + " "
                    + Binder.setCallingWorkSourceUid(5) + " " + Binder.clearCallingWorkSource() + " "
                    + Binder.clearCallingWorkSource();
            // Unset and not propagating again, as the thread started: the token of uid -1 with bit 32 clear.
            Binder.restoreCallingWorkSource(0xffffffffL);
            return answers;
        });
    }

    private void activityAnswers(Activity activity) {
        final int overlay = WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY;
        log("window context, activity", () -> {
            Context window = activity.createWindowContext(overlay, null);
            return "ui " + window.isUiContext() + ", display " + window.getDisplay().getDisplayId();
        });
        log("transition manager", () -> {
            TransitionManager manager = new TransitionManager();
            activity.getWindow().setTransitionManager(manager);
            return activity.getWindow().getTransitionManager() == manager;
        });
        log("exclusive cores", () -> Process.getExclusiveCores().length);
        final SurfaceView view = new SurfaceView(activity);
        log("hdr headroom", () -> {
            view.setDesiredHdrHeadroom(2f);
            view.setDesiredHdrHeadroom(0f);
            return "ok";
        });
        log("hdr headroom, below one", () -> {
            view.setDesiredHdrHeadroom(0.5f);
            return "ok";
        });
        log("hdr headroom, not finite", () -> {
            view.setDesiredHdrHeadroom(Float.NaN);
            return "ok";
        });
        log("host token, detached", view::getHostToken);
        log("transaction to frame, no surface", () -> {
            // Android checks the surface before it touches the transaction; Minato's Transaction is a placeholder.
            view.applyTransactionToFrame(null);
            return "ok";
        });
    }
}
