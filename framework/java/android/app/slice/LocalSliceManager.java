/*
 * The slice service: ISliceManager of system_server, local in the app's process, which ServiceManager's table gives
 * as "slice" and AOSP's SliceManager asks. Nothing is pinned and no app has full slice access, as for an app that is
 * not the default launcher or assistant. As Android's SliceManagerService, a slice's pins and pinned specs need access
 * to it: here only the app's own providers' slices, others answer SecurityException [measured on apk-runner-35: an
 * authority no provider has gives "Access to slice <uri> is required", checkSlicePermission -1]. A pin of an own
 * slice is not passed on to its SliceProvider. Every other call is AIDL's Default answer. Not under
 * com.android.minato, whose classes tools/framework-host-check.sh compiles on the host without android.*.
 */
package android.app.slice;

import android.app.ActivityThread;
import android.app.Application;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.net.Uri;
import android.os.Binder;
import android.os.IBinder;

@SuppressWarnings("deprecation") // SliceSpec, which the API deprecates with slices as a whole
public final class LocalSliceManager extends ISliceManager.Default {
    private final Binder mBinder = new Binder();

    private LocalSliceManager() {
        mBinder.attachInterface(this, ISliceManager.Stub.DESCRIPTOR);
    }

    /** ServiceManager's maker for "slice": the Binder that carries a new service. */
    public static IBinder newBinder() {
        return new LocalSliceManager().asBinder();
    }

    @Override
    public IBinder asBinder() {
        return mBinder;
    }

    @Override
    public void pinSlice(String pkg, Uri uri, SliceSpec[] specs, IBinder token) {
        enforceAccess(pkg, uri);
    }

    @Override
    public void unpinSlice(String pkg, Uri uri, IBinder token) {
        enforceAccess(pkg, uri);
    }

    /** Nothing is pinned. */
    @Override
    public SliceSpec[] getPinnedSpecs(Uri uri, String pkg) {
        enforceAccess(pkg, uri);
        return new SliceSpec[0];
    }

    /** Nothing is pinned. */
    @Override
    public Uri[] getPinnedSlices(String pkg) {
        return new Uri[0];
    }

    /** The app's own providers' slices are its own; no other slice was granted to it. */
    @Override
    public int checkSlicePermission(Uri uri, String callingPkg, int pid, int uid, String[] autoGrantPermissions) {
        return ownsSlice(callingPkg, uri) ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED;
    }

    private static void enforceAccess(String pkg, Uri uri) {
        if (!ownsSlice(pkg, uri)) {
            throw new SecurityException("Access to slice " + uri + " is required");
        }
    }

    /** Whether a provider of `pkg`, the app itself, holds the slice's authority. */
    private static boolean ownsSlice(String pkg, Uri uri) {
        Application app = ActivityThread.currentApplication();
        if (app == null || uri == null || uri.getAuthority() == null) {
            return false;
        }
        ProviderInfo provider = app.getPackageManager().resolveContentProvider(uri.getAuthority(), 0);
        return provider != null && provider.packageName.equals(pkg);
    }
}
