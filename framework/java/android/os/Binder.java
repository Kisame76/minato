/*
 * Binder, answered locally (ADR-0039 decision 10, step c1): our class under AOSP's name, as decision 5 has it for
 * ActivityThread. The process has no binder driver and no other process to call, so the caller is always the app
 * itself, with its own pid and uid, and a transaction is a call of onTransact in the same process. AOSP's Binder
 * holds a native BBinder and asks libbinder for the calling identity; ours keeps the identity and the thread's
 * StrictMode policy in Java. Apps extend it for their local services (a bound service's LocalBinder), and AIDL's Stub
 * classes extend it with attachInterface, through which ADR-0045's local services find their stub. The thread's work
 * source (the uid a call is made for) is kept in Java as libbinder's IPCThreadState keeps it.
 */
package android.os;

import java.io.FileDescriptor;
import java.io.PrintWriter;

public class Binder implements IBinder {
    /** As AOSP's: off. StrictMode reads it to check the size of a parcel it writes. */
    public static final boolean CHECK_PARCEL_SIZE = false;

    /** The thread's StrictMode policy, which AOSP keeps in libbinder's IPCThreadState. */
    private static final ThreadLocal<Integer> sThreadStrictModePolicy = ThreadLocal.withInitial(() -> 0);

    private IInterface mOwner;
    private String mDescriptor;

    public Binder() {
        this(null);
    }

    public Binder(String descriptor) {
        mDescriptor = descriptor;
    }

    /** The caller's pid: the app's own, since every call comes from the process itself. */
    public static final int getCallingPid() {
        return Process.myPid();
    }

    /** The caller's uid: the app's own (decision 10). */
    public static final int getCallingUid() {
        return Process.myUid();
    }

    public static final int getCallingUidOrThrow() {
        return getCallingUid();
    }

    /** @hide No call comes in from another process, so no thread handles a binder transaction (ADR-0043 d2). */
    public static final boolean isDirectlyHandlingTransaction() {
        return false;
    }

    public static final UserHandle getCallingUserHandle() {
        return UserHandle.of(UserHandle.getUserId(getCallingUid()));
    }

    /**
     * AOSP's packs the caller's uid and pid into the token; ours does the same, so that restoreCallingIdentity takes
     * back what it was given. The identity itself never changes.
     */
    public static final long clearCallingIdentity() {
        return ((long) getCallingUid() << 32) | (getCallingPid() & 0xffffffffL);
    }

    public static final void restoreCallingIdentity(long token) {
    }

    // The work source as IPCThreadState keeps it: a uid, -1 when unset, and whether it propagates; a token packs the
    // propagation bit at bit 32 over the uid, as kWorkSourcePropagatedBitIndex does. As libbinder's int32_t
    // mWorkSource, the uid widens with its sign, so an unset work source gives the token -1 whatever the bit.
    private static final int UNSET_WORK_SOURCE = -1;
    private static final ThreadLocal<long[]> sWorkSource =
            ThreadLocal.withInitial(() -> new long[] {UNSET_WORK_SOURCE, 0});

    private static long setWorkSourceWithoutPropagation(int workSource) {
        long[] state = sWorkSource.get();
        long token = (state[1] << 32) | (int) state[0];
        state[0] = workSource;
        return token;
    }

    /** As libbinder's: the uid set by setCallingWorkSourceUid on this thread, -1 when none is. */
    public static final int getCallingWorkSourceUid() {
        return (int) sWorkSource.get()[0];
    }

    /** As libbinder's: sets the thread's work source, which then propagates; the token restores the old one. */
    public static final long setCallingWorkSourceUid(int workSource) {
        long token = setWorkSourceWithoutPropagation(workSource);
        sWorkSource.get()[1] = 1;
        return token;
    }

    /** As libbinder's: sets the work source to unset, which then propagates; the token restores the old one. */
    public static final long clearCallingWorkSource() {
        return setCallingWorkSourceUid(UNSET_WORK_SOURCE);
    }

    /** As libbinder's: the work source and its propagation as the token holds them. */
    public static final void restoreCallingWorkSource(long token) {
        setWorkSourceWithoutPropagation((int) token);
        sWorkSource.get()[1] = (token >> 32) & 1;
    }

    /** No driver holds commands to flush. */
    public static final void flushPendingCommands() {
    }

    /** @hide */
    public static final void setThreadStrictModePolicy(int policyMask) {
        sThreadStrictModePolicy.set(policyMask);
    }

    /** @hide */
    public static final int getThreadStrictModePolicy() {
        return sThreadStrictModePolicy.get();
    }

    /** No pool of binder threads exists to join. */
    public static final void joinThreadPool() {
    }

    /** A local binder blocks anyway: it is returned as it is. */
    public static IBinder allowBlocking(IBinder binder) {
        return binder;
    }

    /** As allowBlocking: ContentProviderClient's provider binder, returned as it is (ADR-0045). */
    public static IBinder defaultBlocking(IBinder binder) {
        return binder;
    }

    public void attachInterface(IInterface owner, String descriptor) {
        mOwner = owner;
        mDescriptor = descriptor;
    }

    /**
     * @hide A @VintfStability interface's Stub marks its binder (the vibrator HAL's AIDL); a
     * stability that libbinder checks between partitions, of which the one process has none.
     */
    public final void markVintfStability() {
    }

    @Override
    public String getInterfaceDescriptor() {
        return mDescriptor;
    }

    @Override
    public boolean pingBinder() {
        return true;
    }

    @Override
    public boolean isBinderAlive() {
        return true;
    }

    @Override
    public IInterface queryLocalInterface(String descriptor) {
        return mDescriptor != null && mDescriptor.equals(descriptor) ? mOwner : null;
    }

    /**
     * As AOSP's for the interface's code: the descriptor. A dump and a shell command, which dumpsys and the shell send
     * from their processes, stay unknown codes here, as no other process reaches the app's binders.
     */
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (code == INTERFACE_TRANSACTION) {
            reply.writeString(getInterfaceDescriptor());
            return true;
        }
        return false;
    }

    /**
     * A transaction is a call of onTransact in this process, as AOSP's Binder makes it for a local caller: onTransact
     * reads the data from its start, and the caller the reply (ADR-0043 d2b)).
     */
    @Override
    public final boolean transact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (data != null) {
            data.setDataPosition(0);
        }
        boolean handled = onTransact(code, data, reply, flags);
        if (reply != null) {
            reply.setDataPosition(0);
        }
        return handled;
    }

    /** A local binder dies with the process, so a death recipient is never called, as with AOSP's. */
    @Override
    public void linkToDeath(DeathRecipient recipient, int flags) {
    }

    @Override
    public boolean unlinkToDeath(DeathRecipient recipient, int flags) {
        return true;
    }

    @Override
    public void dump(FileDescriptor fd, String[] args) {
    }

    @Override
    public void dumpAsync(FileDescriptor fd, String[] args) {
    }

    protected void dump(FileDescriptor fd, PrintWriter fout, String[] args) {
    }

    /** As AOSP's hidden one, which ShellCommand's dump command calls: the dump, without AOSP's dump-disabled switch. */
    void doDump(FileDescriptor fd, PrintWriter pw, String[] args) {
        dump(fd, pw, args);
    }

    /**
     * No shell reaches the app, so a shell command does nothing.
     *
     * @hide
     */
    @Override
    public void shellCommand(FileDescriptor in, FileDescriptor out, FileDescriptor err, String[] args,
            ShellCallback shellCallback, ResultReceiver resultReceiver) {
    }

    /**
     * As AOSP's hidden one: lets a proxy block on calls. Minato's binders are all local objects, so there is no
     * proxy (ContentProviderNative's provider proxy asks it).
     */
    public static void copyAllowBlocking(IBinder fromBinder, IBinder toBinder) {
    }
}
