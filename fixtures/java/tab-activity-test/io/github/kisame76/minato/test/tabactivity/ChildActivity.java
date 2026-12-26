package io.github.kisame76.minato.test.tabactivity;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.KeyEvent;
import android.widget.TextView;

/**
 * A tab's activity: logs its lifecycle, its keys, its back, its results and its retained object under its name, its
 * class's without "Activity". Its saved state counts its saves, so that a restored child shows that its own state
 * came back. A second after its back it finishes, which finishes its group.
 */
public abstract class ChildActivity extends Activity {
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private int mSaves;

    String name() {
        String name = getClass().getSimpleName();
        return name.substring(0, name.length() - "Activity".length());
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mSaves = savedInstanceState != null ? savedInstanceState.getInt("saves") : 0;
        TabsApplication.log(name() + " onCreate, saved state " + (savedInstanceState != null) + ", saves " + mSaves
                + ", parent Tabs " + (getParent() instanceof TabsActivity) + ", isChild " + isChild() + ", orientation "
                + getResources().getConfiguration().orientation + ", last non-config "
                + getLastNonConfigurationInstance());
        TextView text = new TextView(this);
        text.setText(name());
        setContentView(text);
    }

    @Override
    protected void onRestart() {
        super.onRestart();
        TabsApplication.log(name() + " onRestart");
    }

    @Override
    protected void onStart() {
        super.onStart();
        TabsApplication.log(name() + " onStart");
    }

    @Override
    protected void onPostCreate(Bundle savedInstanceState) {
        super.onPostCreate(savedInstanceState);
        TabsApplication.log(name() + " onPostCreate");
    }

    @Override
    protected void onResume() {
        super.onResume();
        TabsApplication.log(name() + " onResume");
    }

    @Override
    protected void onPause() {
        super.onPause();
        TabsApplication.log(name() + " onPause");
    }

    @Override
    protected void onStop() {
        super.onStop();
        TabsApplication.log(name() + " onStop");
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        outState.putInt("saves", ++mSaves);
        TabsApplication.log(name() + " onSaveInstanceState, saves " + mSaves);
    }

    /** Starts PickActivity for a result: a child's start goes through its group, startActivityFromChild. */
    void askForResult() {
        TabsApplication.log(name() + " starts Pick for a result");
        startActivityForResult(new Intent(this, PickActivity.class), 7);
    }

    void finishLater(long delayMillis) {
        mHandler.postDelayed(() -> {
            TabsApplication.log(name() + " finishes");
            finish();
        }, delayMillis);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        TabsApplication.log(name() + " onActivityResult " + requestCode + ", result " + resultCode + ", picked "
                + (data != null ? data.getStringExtra("picked") : null));
    }

    @Override
    public Object onRetainNonConfigurationInstance() {
        TabsApplication.log(name() + " onRetainNonConfigurationInstance");
        return name() + "'s object from orientation " + getResources().getConfiguration().orientation;
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        TabsApplication.log(name() + " onKeyDown " + KeyEvent.keyCodeToString(keyCode));
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        TabsApplication.log(name() + " onKeyUp " + KeyEvent.keyCodeToString(keyCode));
        return super.onKeyUp(keyCode, event);
    }

    @Override
    public void onBackPressed() {
        TabsApplication.log(name() + " onBackPressed");
        super.onBackPressed();
        finishLater(1000);
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        TabsApplication.log(name() + " onDestroy, finishing " + isFinishing());
    }
}
