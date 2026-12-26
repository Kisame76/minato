/*
 * Our SurfaceSyncGroup, under AOSP's name and with its API: AOSP's gathers the SurfaceControl transactions of the
 * windows and views added to it, through binders and the window manager, and applies them as one. Minato has no
 * SurfaceControl and no window manager service, so ours keeps what an app sees of it: add(AttachedSurfaceControl,
 * Runnable) takes the window's group for its next frame (ViewRootImpl.getOrCreateSurfaceSyncGroup), runs the runnable
 * on the caller's thread before it returns, and gives true; the group is complete once it is marked ready and every
 * group added to it is, a window's at the end of its next traversal, so the runnable's changes are drawn by then
 * (SurfaceSyncGroup.java at android-15.0.0_r1). A null window, a window without a group and a group already marked
 * ready give false without running the runnable, as AOSP's. A SurfacePackage gives false: its views belong to
 * SurfaceControlViewHost, which Minato does not have. A transaction added is taken and never applied, logged once.
 * Left out: the timeout that completes a group whose children never do, and the window manager's syncs.
 */
package android.window;

import android.annotation.NonNull;
import android.annotation.Nullable;
import android.util.Log;
import android.util.Pair;
import android.view.AttachedSurfaceControl;
import android.view.SurfaceControl.Transaction;
import android.view.SurfaceControlViewHost;

import java.util.ArrayList;
import java.util.concurrent.Executor;

public final class SurfaceSyncGroup {
    private static final String TAG = "SurfaceSyncGroup";
    /** Whether a transaction not applied was logged. */
    private static boolean sTransactionLogged;

    private final String mName;
    private final Object mLock = new Object();
    /** The groups this one was added to, which hear of its completion. */
    private final ArrayList<SurfaceSyncGroup> mParents = new ArrayList<>();
    private final ArrayList<Pair<Executor, Runnable>> mSyncCompleteCallbacks = new ArrayList<>();
    private int mPendingChildren;
    private boolean mSyncReady;
    private boolean mFinished;

    public SurfaceSyncGroup(@NonNull String name) {
        mName = name;
    }

    /** @hide The name it was made with. */
    public String getName() {
        return mName;
    }

    /** @hide Runs {@code runnable} on {@code executor} once the group is complete, at once if it is already. */
    public void addSyncCompleteCallback(Executor executor, Runnable runnable) {
        synchronized (mLock) {
            if (!mFinished) {
                mSyncCompleteCallbacks.add(new Pair<>(executor, runnable));
                return;
            }
        }
        executor.execute(runnable);
    }

    /** Marks the group ready: it completes once every group added to it has. */
    public void markSyncReady() {
        synchronized (mLock) {
            mSyncReady = true;
        }
        checkIfSyncIsComplete();
    }

    /** Adds the window's group for its next frame, after {@code runnable} ran on the caller's thread. */
    public boolean add(@Nullable AttachedSurfaceControl attachedSurfaceControl, @Nullable Runnable runnable) {
        if (attachedSurfaceControl == null) {
            return false;
        }
        SurfaceSyncGroup surfaceSyncGroup = attachedSurfaceControl.getOrCreateSurfaceSyncGroup();
        if (surfaceSyncGroup == null) {
            return false;
        }
        return add(surfaceSyncGroup, runnable);
    }

    /**
     * Gives false, as AOSP's for a package without a group: the package's views belong to SurfaceControlViewHost,
     * which Minato does not have, so no app holds one.
     */
    public boolean add(@NonNull SurfaceControlViewHost.SurfacePackage surfacePackage, @Nullable Runnable runnable) {
        return false;
    }

    /** @hide Adds {@code surfaceSyncGroup} after {@code runnable} ran; false once this group is marked ready. */
    public boolean add(@NonNull SurfaceSyncGroup surfaceSyncGroup, @Nullable Runnable runnable) {
        synchronized (mLock) {
            if (mSyncReady) {
                Log.w(TAG, "Trying to add to sync when already marked as ready " + mName);
                return false;
            }
        }
        if (runnable != null) {
            runnable.run();
        }
        synchronized (mLock) {
            mPendingChildren++;
        }
        boolean childFinished;
        synchronized (surfaceSyncGroup.mLock) {
            childFinished = surfaceSyncGroup.mFinished;
            if (!childFinished) {
                surfaceSyncGroup.mParents.add(this);
            }
        }
        if (childFinished) {
            onChildComplete();
        }
        return true;
    }

    /** Takes the transaction and applies nothing: Minato has no SurfaceControl to apply it to (logged once). */
    public void addTransaction(@NonNull Transaction transaction) {
        if (!sTransactionLogged) {
            sTransactionLogged = true;
            Log.w(TAG, "A transaction added to " + mName + " is not applied: Minato has no SurfaceControl");
        }
    }

    private void onChildComplete() {
        synchronized (mLock) {
            mPendingChildren--;
        }
        checkIfSyncIsComplete();
    }

    private void checkIfSyncIsComplete() {
        ArrayList<SurfaceSyncGroup> parents;
        ArrayList<Pair<Executor, Runnable>> callbacks;
        synchronized (mLock) {
            if (mFinished || !mSyncReady || mPendingChildren > 0) {
                return;
            }
            mFinished = true;
            parents = new ArrayList<>(mParents);
            mParents.clear();
            callbacks = new ArrayList<>(mSyncCompleteCallbacks);
            mSyncCompleteCallbacks.clear();
        }
        for (Pair<Executor, Runnable> callback : callbacks) {
            callback.first.execute(callback.second);
        }
        for (SurfaceSyncGroup parent : parents) {
            parent.onChildComplete();
        }
    }
}
