package io.github.kisame76.minato.test.tabactivity;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

/**
 * Started by tab one's child for a result, through the group: a second after its first resume it answers RESULT_OK
 * with "blue" and finishes. Its caller, as the system names it, is the group. Its destroy lets the group go on, so
 * that its stop and destroy, which Android sends when the group's window is idle, sit at one place in the log.
 */
public class PickActivity extends Activity {
    private boolean mAnswerPosted;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        ComponentName caller = getCallingActivity();
        String name = caller != null ? caller.getClassName() : null;
        TabsApplication.log("Pick onCreate, calling activity "
                + (name != null ? name.substring(name.lastIndexOf('.') + 1) : null));
    }

    @Override
    protected void onStart() {
        super.onStart();
        TabsApplication.log("Pick onStart");
    }

    @Override
    protected void onResume() {
        super.onResume();
        TabsApplication.log("Pick onResume");
        if (!mAnswerPosted) {
            mAnswerPosted = true;
            new Handler(Looper.getMainLooper()).postDelayed(() -> {
                TabsApplication.log("Pick answers");
                setResult(RESULT_OK, new Intent().putExtra("picked", "blue"));
                finish();
            }, 1000);
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        TabsApplication.log("Pick onPause");
    }

    @Override
    protected void onStop() {
        super.onStop();
        TabsApplication.log("Pick onStop");
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        TabsApplication.log("Pick onDestroy, finishing " + isFinishing());
        Runnable next = TabsActivity.sAfterPick;
        TabsActivity.sAfterPick = null;
        if (next != null) {
            new Handler(Looper.getMainLooper()).post(next);
        }
    }
}
