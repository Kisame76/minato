package io.github.kisame76.minato.test.credentials;

import android.app.Application;
import android.content.ComponentName;
import android.credentials.ClearCredentialStateException;
import android.credentials.ClearCredentialStateRequest;
import android.credentials.CreateCredentialException;
import android.credentials.CreateCredentialRequest;
import android.credentials.CreateCredentialResponse;
import android.credentials.Credential;
import android.credentials.CredentialManager;
import android.credentials.CredentialOption;
import android.credentials.GetCredentialException;
import android.credentials.GetCredentialRequest;
import android.credentials.GetCredentialResponse;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.Looper;
import android.os.OutcomeReceiver;
import android.util.Log;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * credentials-test: the framework's CredentialManager as androidx.credentials calls it on Android 14 and later
 * (CredentialProviderFrameworkImpl), on a phone with no credential provider. Getting a credential answers
 * TYPE_NO_CREDENTIAL, creating one TYPE_NO_CREATE_OPTIONS and clearing the state an UNKNOWN error, each through the
 * caller's executor and never on the calling thread; a request already canceled gets no answer, a null request
 * throws, and a request with an origin or allowed providers needs a permission no app holds. Uids in messages are
 * masked, as they differ between devices.
 */
public final class CredentialsApplication extends Application {
    private static final String TAG = "credentials-test";

    /** One answer of an OutcomeReceiver: what it was and on which thread it came. */
    private static final class Answer<R, E extends Throwable> implements OutcomeReceiver<R, E> {
        private final CountDownLatch mDone = new CountDownLatch(1);
        private final Thread mCaller = Thread.currentThread();
        private volatile String mWhat;
        private volatile boolean mOnCaller;
        private volatile boolean mOnMain;

        @Override
        public void onResult(R result) {
            record("result " + result);
        }

        @Override
        public void onError(E error) {
            String type = error instanceof GetCredentialException ? ((GetCredentialException) error).getType()
                    : error instanceof CreateCredentialException ? ((CreateCredentialException) error).getType()
                    : error instanceof ClearCredentialStateException
                            ? ((ClearCredentialStateException) error).getType() : "?";
            record("error " + error.getClass().getName() + ", type " + type + ", message " + error.getMessage());
        }

        private void record(String what) {
            mOnCaller = Thread.currentThread() == mCaller;
            mOnMain = Looper.getMainLooper().isCurrentThread();
            mWhat = what;
            mDone.countDown();
        }

        String await(long millis) throws InterruptedException {
            if (!mDone.await(millis, TimeUnit.MILLISECONDS)) {
                return "no answer in " + millis + " ms";
            }
            return mWhat + "; on the calling thread " + mOnCaller + ", on the main thread " + mOnMain;
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        new Thread(this::probe, "probes").start();
    }

    private void probe() {
        try {
            probeAll();
        } catch (Throwable e) {
            Log.i(TAG, "probe ended: " + e);
        }
        Log.i(TAG, "done");
    }

    private void probeAll() throws InterruptedException {
        CredentialManager manager = getSystemService(CredentialManager.class);
        Log.i(TAG, "manager: " + (manager != null));
        CredentialOption option = new CredentialOption.Builder(Credential.TYPE_PASSWORD_CREDENTIAL, new Bundle(),
                new Bundle()).build();
        GetCredentialRequest request = new GetCredentialRequest.Builder(new Bundle()).addCredentialOption(option)
                .build();
        Log.i(TAG, "request: options " + request.getCredentialOptions().size() + ", type "
                + request.getCredentialOptions().get(0).getType() + ", origin " + request.getOrigin());

        Answer<GetCredentialResponse, GetCredentialException> direct = new Answer<>();
        manager.getCredential(this, request, null, Runnable::run, direct);
        Log.i(TAG, "getCredential, direct executor: " + direct.await(5000));

        Answer<GetCredentialResponse, GetCredentialException> main = new Answer<>();
        manager.getCredential(this, request, new CancellationSignal(), getMainExecutor(), main);
        Log.i(TAG, "getCredential, main executor: " + main.await(5000));

        CancellationSignal canceled = new CancellationSignal();
        canceled.cancel();
        Answer<GetCredentialResponse, GetCredentialException> none = new Answer<>();
        manager.getCredential(this, request, canceled, Runnable::run, none);
        Log.i(TAG, "getCredential, canceled before: " + none.await(1000));

        try {
            manager.getCredential(this, (GetCredentialRequest) null, null, Runnable::run, new Answer<>());
            Log.i(TAG, "getCredential, no request: returned");
        } catch (RuntimeException e) {
            Log.i(TAG, "getCredential, no request: " + e);
        }

        GetCredentialRequest withOrigin = new GetCredentialRequest.Builder(new Bundle()).addCredentialOption(option)
                .setOrigin("https://example.com").build();
        refused(manager, "an origin", withOrigin);
        CredentialOption limited = new CredentialOption.Builder(Credential.TYPE_PASSWORD_CREDENTIAL, new Bundle(),
                new Bundle()).addAllowedProvider(new ComponentName("com.example.provider",
                "com.example.provider.ProviderService")).build();
        refused(manager, "allowed providers",
                new GetCredentialRequest.Builder(new Bundle()).addCredentialOption(limited).build());

        CreateCredentialRequest create = new CreateCredentialRequest.Builder(Credential.TYPE_PASSWORD_CREDENTIAL,
                new Bundle(), new Bundle()).build();
        Answer<CreateCredentialResponse, CreateCredentialException> created = new Answer<>();
        manager.createCredential(this, create, null, Runnable::run, created);
        Log.i(TAG, "createCredential: " + created.await(5000));

        Answer<Void, ClearCredentialStateException> cleared = new Answer<>();
        manager.clearCredentialState(new ClearCredentialStateRequest(new Bundle()), null, Runnable::run, cleared);
        Log.i(TAG, "clearCredentialState: " + cleared.await(5000));
    }

    private void refused(CredentialManager manager, String what, GetCredentialRequest request)
            throws InterruptedException {
        Answer<GetCredentialResponse, GetCredentialException> answer = new Answer<>();
        try {
            manager.getCredential(this, request, null, Runnable::run, answer);
            Log.i(TAG, "getCredential with " + what + ": returned; " + answer.await(5000));
        } catch (RuntimeException e) {
            Log.i(TAG, "getCredential with " + what + ": " + e.getClass().getName() + ": "
                    + String.valueOf(e.getMessage()).replaceAll("[0-9]+", "N"));
        }
    }
}
