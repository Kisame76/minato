package io.github.kisame76.minato.test.frameworkanswers;

import android.app.Service;
import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;

/** A bound service of the app's own, which the binds of the test reach. */
public class ProbeService extends Service {
    @Override
    public IBinder onBind(Intent intent) {
        return new Binder();
    }
}
