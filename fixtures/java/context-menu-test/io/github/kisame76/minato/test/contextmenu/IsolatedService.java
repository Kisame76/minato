package io.github.kisame76.minato.test.contextmenu;

import android.app.Service;
import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;

/** An isolated service: each instance bindIsolatedService names gets a binder of its own from its onBind. */
public class IsolatedService extends Service {
    @Override
    public IBinder onBind(Intent intent) {
        return new Binder();
    }
}
