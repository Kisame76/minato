package io.github.kisame76.minato.test.tabactivity;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.LocalActivityManager;
import android.app.TabActivity;
import android.app.slice.SliceManager;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Process;
import android.text.AndroidCharacter;
import android.text.TextUtils;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.widget.TabHost;

import java.util.Arrays;
import java.util.Collections;

/**
 * The launcher: a TabActivity with two tabs, whose children follow its lifecycle. Phase 0, after its first resume: it
 * switches to tab two and back and logs AndroidCharacter's and SliceManager's answers; tab one's child starts
 * PickActivity for a result, which comes back into the child through the group, then shows a dialog, whose window
 * takes the group's token; the group switches to tab two and asks for landscape, which relaunches it with its saved
 * state and its children's retained objects. Phase 1 asks for portrait again, phase 2 recreates the group. Phase 3
 * logs "ready: back" under the label with "-steps" once its window has the focus: the reference's back (a swipe from
 * the left edge, the Mac's back step) goes to the current tab's child, which finishes a second later, and with it the
 * group; 30 s without a back, the child finishes all the same. "done" ends the group's finishing destroy.
 */
public class TabsActivity extends TabActivity {
    private static final String NOTHING = "io.github.kisame76.minato.test.tabactivity.NOTHING";
    /** What the group does once PickActivity is gone: set before the start, run by Pick's destroy. */
    static Runnable sAfterPick;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Runnable mFallback = () -> {
        log("Tabs: no back came");
        ((ChildActivity) getLocalActivityManager().getCurrentActivity()).finishLater(0);
    };
    private int mPhase;
    private boolean mStepsPosted;
    private boolean mReady;

    private static void log(String line) {
        TabsApplication.log(line);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mPhase = savedInstanceState != null ? savedInstanceState.getInt("phase") : 0;
        log("Tabs onCreate, saved state " + (savedInstanceState != null) + ", phase " + mPhase + ", orientation "
                + getResources().getConfiguration().orientation + ", last non-config "
                + getLastNonConfigurationInstance());
        TabHost host = getTabHost();
        log("Tabs adds tab one");
        host.addTab(host.newTabSpec("one").setIndicator("One").setContent(new Intent(this, OneActivity.class)));
        log("Tabs adds tab two");
        host.addTab(host.newTabSpec("two").setIndicator("Two").setContent(new Intent(this, TwoActivity.class)));
        log("Tabs: current tab " + host.getCurrentTabTag() + ", " + host.getTabWidget().getTabCount() + " tabs");
    }

    @Override
    protected void onRestoreInstanceState(Bundle savedInstanceState) {
        log("Tabs onRestoreInstanceState, current tab " + getTabHost().getCurrentTabTag());
        super.onRestoreInstanceState(savedInstanceState);
        log("Tabs: restored, current tab " + getTabHost().getCurrentTabTag() + ", current id "
                + getLocalActivityManager().getCurrentId());
    }

    @Override
    protected void onRestart() {
        super.onRestart();
        log("Tabs onRestart");
    }

    @Override
    protected void onStart() {
        super.onStart();
        log("Tabs onStart");
    }

    @Override
    protected void onResume() {
        super.onResume();
        log("Tabs onResume");
        if (!mStepsPosted && mPhase < 3) {
            mStepsPosted = true;
            mHandler.post(mPhase == 0 ? this::steps : mPhase == 1 ? this::turnBack : this::recreateGroup);
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        log("Tabs onActivityResult " + requestCode + ", result " + resultCode);
    }

    @Override
    public Object onRetainNonConfigurationInstance() {
        log("Tabs onRetainNonConfigurationInstance");
        return "Tabs's object from phase " + mPhase;
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus && mPhase == 3 && !mReady) {
            mReady = true;
            Log.i(TabsApplication.TAG + "-steps", "ready: back");
            mHandler.postDelayed(mFallback, 30_000);
        }
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        outState.putInt("phase", mPhase + 1);
        log("Tabs onSaveInstanceState, current tab " + outState.getString("currentTab") + ", children "
                + (outState.getBundle("android:states") != null));
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        log("Tabs onKeyDown " + KeyEvent.keyCodeToString(keyCode));
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        log("Tabs onKeyUp " + KeyEvent.keyCodeToString(keyCode));
        return super.onKeyUp(keyCode, event);
    }

    @Override
    public void onBackPressed() {
        log("Tabs onBackPressed");
        super.onBackPressed();
    }

    @Override
    public void finishFromChild(Activity child) {
        log("Tabs finishFromChild " + child.getClass().getSimpleName());
        super.finishFromChild(child);
    }

    @Override
    protected void onPause() {
        super.onPause();
        log("Tabs onPause");
    }

    @Override
    protected void onStop() {
        super.onStop();
        log("Tabs onStop");
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        mHandler.removeCallbacks(mFallback);
        log("Tabs onDestroy, finishing " + isFinishing());
        if (isFinishing()) {
            log("done");
        }
    }

    private void steps() {
        TabHost host = getTabHost();
        LocalActivityManager activities = getLocalActivityManager();
        Activity one = activities.getActivity("one");
        describe("one", one);
        log("LocalActivityManager: current id " + activities.getCurrentId() + ", two made "
                + (activities.getActivity("two") != null));
        log("Tabs switches to two");
        host.setCurrentTab(1);
        log("Tabs: current tab " + host.getCurrentTabTag() + ", current id " + activities.getCurrentId());
        describe("two", activities.getActivity("two"));
        describe("one", one);
        log("Tabs switches to one");
        host.setCurrentTab(0);
        log("Tabs: current tab " + host.getCurrentTabTag() + ", current id " + activities.getCurrentId()
                + ", one the same instance " + (activities.getActivity("one") == one));
        androidCharacter();
        slices();
        sAfterPick = this::dialog;
        ((ChildActivity) one).askForResult();
    }

    /** After PickActivity's destroy: tab one's child shows a dialog, which goes away half a second after it shows. */
    private void dialog() {
        ChildActivity one = (ChildActivity) getLocalActivityManager().getActivity("one");
        IBinder tabs = getWindow().getAttributes().token;
        AlertDialog dialog = new AlertDialog.Builder(one).setMessage("One's dialog").create();
        dialog.setOnShowListener(shown -> {
            IBinder token = dialog.getWindow().getAttributes().token;
            log("One's dialog shown, its token Tabs's window's " + (token != null && token == tabs));
            mHandler.postDelayed(dialog::dismiss, 500);
        });
        dialog.setOnDismissListener(dismissed -> {
            log("One's dialog dismissed");
            mHandler.postDelayed(() -> {
                log("after the dialog: Tabs has window focus " + hasWindowFocus() + ", One " + one.hasWindowFocus());
                turn();
            }, 1000);
        });
        log("One shows a dialog");
        dialog.show();
    }

    private void turn() {
        log("Tabs switches to two");
        getTabHost().setCurrentTab(1);
        log("Tabs: current tab " + getTabHost().getCurrentTabTag());
        log("Tabs asks for landscape");
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE);
    }

    /** Phase 1, after the relaunch in landscape: the restored tab and child, then portrait again. */
    private void turnBack() {
        current();
        log("Tabs asks for portrait");
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
    }

    /** Phase 2, after the relaunch in portrait: the group recreates itself, as an app does for a theme. */
    private void recreateGroup() {
        current();
        log("Tabs recreates");
        recreate();
    }

    private void current() {
        LocalActivityManager activities = getLocalActivityManager();
        Activity current = activities.getCurrentActivity();
        log("Tabs: current tab " + getTabHost().getCurrentTabTag() + ", current id " + activities.getCurrentId()
                + ", its orientation " + (current != null ? current.getResources().getConfiguration().orientation : -1)
                + ", one made " + (activities.getActivity("one") != null) + ", two made "
                + (activities.getActivity("two") != null));
    }

    private void describe(String tag, Activity child) {
        if (child == null) {
            log(tag + ": no activity");
            return;
        }
        View decor = child.getWindow().getDecorView();
        log(tag + ": parent is Tabs " + (child.getParent() == this) + ", isChild " + child.isChild()
                + ", its window's container is Tabs's " + (child.getWindow().getContainer() == getWindow())
                + ", its decor in the tabs' content " + (decor.getParent() == getTabHost().getTabContentView())
                + ", visible " + (decor.getVisibility() == View.VISIBLE));
    }

    private void androidCharacter() {
        char[] text = "a\u05D01 \u0661\u061F(".toCharArray();
        byte[] directions = new byte[text.length];
        AndroidCharacter.getDirectionalities(text, directions, text.length);
        log("AndroidCharacter.getDirectionalities: " + Arrays.toString(directions));
        log("getDirectionalities past the array: " + TabsApplication.outcome(() -> {
            AndroidCharacter.getDirectionalities(text, new byte[2], text.length);
            return "no exception";
        }));
        char[] wide = "A\u3042\uFF71\u20AC\uAC00\u00E9\u2190".toCharArray();
        byte[] widths = new byte[wide.length];
        AndroidCharacter.getEastAsianWidths(wide, 0, wide.length, widths);
        log("getEastAsianWidths: " + Arrays.toString(widths));
        StringBuilder each = new StringBuilder();
        for (char c : wide) {
            each.append(' ').append(AndroidCharacter.getEastAsianWidth(c));
        }
        log("getEastAsianWidth:" + each);
        char[] brackets = "(a[b]<c>)\u00AB\u2264".toCharArray();
        boolean changed = AndroidCharacter.mirror(brackets, 0, brackets.length);
        log("mirror: " + changed + ", " + new String(brackets));
        log("mirror without brackets: " + AndroidCharacter.mirror("abc".toCharArray(), 0, 3));
        log("getMirror: " + AndroidCharacter.getMirror('(') + AndroidCharacter.getMirror('[')
                + AndroidCharacter.getMirror('a') + AndroidCharacter.getMirror('\u2264'));
        log("TextUtils.getReverse: " + TextUtils.getReverse("(ab]", 0, 4));
    }

    private void slices() {
        SliceManager slices = getSystemService(SliceManager.class);
        log("SliceManager: " + (slices != null ? "present" : "null"));
        if (slices == null) {
            return;
        }
        Uri none = Uri.parse("content://io.github.kisame76.minato.test.tabactivity.none/slice");
        log("getPinnedSlices: " + TabsApplication.outcome(() -> slices.getPinnedSlices().size()));
        log("getPinnedSpecs: " + TabsApplication.outcome(() -> slices.getPinnedSpecs(none).size()));
        log("bindSlice without a provider: "
                + TabsApplication.outcome(() -> slices.bindSlice(none, Collections.emptySet())));
        log("getSliceDescendants without a provider: "
                + TabsApplication.outcome(() -> slices.getSliceDescendants(none).size()));
        log("mapIntentToUri, nothing answers: "
                + TabsApplication.outcome(() -> slices.mapIntentToUri(new Intent(NOTHING))));
        log("bindSlice(Intent), nothing answers: "
                + TabsApplication.outcome(() -> slices.bindSlice(new Intent(NOTHING), Collections.emptySet())));
        log("checkSlicePermission: "
                + TabsApplication.outcome(() -> slices.checkSlicePermission(none, Process.myPid(), Process.myUid())));
        log("pinSlice without a provider: " + TabsApplication.outcome(() -> {
            slices.pinSlice(none, Collections.emptySet());
            return "pinned";
        }));
        log("unpinSlice: " + TabsApplication.outcome(() -> {
            slices.unpinSlice(none);
            return "unpinned";
        }));
    }
}
