// The written part of CredentialManager (service inventory, bundle B): the manager is there; no credential provider is
// offered to guests [verified: services-h-test]. Getting, creating and clearing a credential check their arguments as
// AOSP's client does and get the answers Android 15's CredentialManagerService gives when no provider is enabled
// (executeGetCredential, processCreateCredential, clearCredentialState: "providerSessions.isEmpty()"), delivered on
// a thread of their own as the service's oneway callback is, so that the caller waits for nothing.
import android.Manifest;
import android.annotation.NonNull;
import android.annotation.Nullable;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.CancellationSignal;
import android.os.OutcomeReceiver;
import android.os.Process;
import android.util.Log;

import java.util.Objects;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;

class CredentialManager {
    private static final String TAG = "CredentialManager";

    /** The thread that delivers the service's answer, as its oneway callback arrives on a binder thread. */
    private static final Executor sAnswers = Executors.newSingleThreadExecutor(runnable -> {
        Thread thread = new Thread(runnable, "CredentialManagerAnswers");
        thread.setDaemon(true);
        return thread;
    });

    private final Context mContext;

    /** @hide As the tag's, which SystemServiceRegistry calls with the outer context. */
    public CredentialManager(Context context) {
        mContext = context;
    }

    /** AOSP's checks; then no provider has a credential: TYPE_NO_CREDENTIAL, as the service answers. */
    public void getCredential(
            @NonNull Context context,
            @NonNull GetCredentialRequest request,
            @Nullable CancellationSignal cancellationSignal,
            @NonNull Executor executor,
            @NonNull OutcomeReceiver<GetCredentialResponse, GetCredentialException> callback) {
        Objects.requireNonNull(request, "request must not be null");
        Objects.requireNonNull(context, "context must not be null");
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(callback, "callback must not be null");

        if (cancellationSignal != null && cancellationSignal.isCanceled()) {
            Log.w(TAG, "getCredential already canceled");
            return;
        }
        // CredentialManagerService.validateGetCredentialRequest: both need a permission no app is granted.
        if (request.getOrigin() != null) {
            enforceCallingPermission(Manifest.permission.CREDENTIAL_MANAGER_SET_ORIGIN);
        }
        for (CredentialOption option : request.getCredentialOptions()) {
            if (option.getAllowedProviders() != null && !option.getAllowedProviders().isEmpty()) {
                enforceCallingPermission(Manifest.permission.CREDENTIAL_MANAGER_SET_ALLOWED_PROVIDERS);
                break;
            }
        }
        sAnswers.execute(() -> executor.execute(() -> callback.onError(new GetCredentialException(
                GetCredentialException.TYPE_NO_CREDENTIAL, "No credentials available on this device."))));
    }

    /** AOSP's checks; then no provider offers to save one: TYPE_NO_CREATE_OPTIONS, as the service answers. */
    public void createCredential(
            @NonNull Context context,
            @NonNull CreateCredentialRequest request,
            @Nullable CancellationSignal cancellationSignal,
            @NonNull Executor executor,
            @NonNull OutcomeReceiver<CreateCredentialResponse, CreateCredentialException> callback) {
        Objects.requireNonNull(request, "request must not be null");
        Objects.requireNonNull(context, "context must not be null");
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(callback, "callback must not be null");

        if (cancellationSignal != null && cancellationSignal.isCanceled()) {
            Log.w(TAG, "createCredential already canceled");
            return;
        }
        if (request.getOrigin() != null) {
            enforceCallingPermission(Manifest.permission.CREDENTIAL_MANAGER_SET_ORIGIN);
        }
        sAnswers.execute(() -> executor.execute(() -> callback.onError(new CreateCredentialException(
                CreateCredentialException.TYPE_NO_CREATE_OPTIONS, "No create options available."))));
    }

    /** AOSP's checks; then no provider holds a state: the service's "UNKNOWN" error. */
    public void clearCredentialState(
            @NonNull ClearCredentialStateRequest request,
            @Nullable CancellationSignal cancellationSignal,
            @NonNull Executor executor,
            @NonNull OutcomeReceiver<Void, ClearCredentialStateException> callback) {
        Objects.requireNonNull(request, "request must not be null");
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(callback, "callback must not be null");

        if (cancellationSignal != null && cancellationSignal.isCanceled()) {
            Log.w(TAG, "clearCredentialState already canceled");
            return;
        }
        sAnswers.execute(() -> executor.execute(() -> callback.onError(new ClearCredentialStateException(
                "UNKNOWN", "No credentials available on this device"))));
    }

    /** Context.enforceCallingPermission as the service calls it: the message ContextImpl.enforce gives. */
    private void enforceCallingPermission(String permission) {
        if (mContext.checkCallingOrSelfPermission(permission) != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("uid " + Process.myUid() + " does not have " + permission + ".");
        }
    }
}
