package io.github.kisame76.minato.test.contextmenu;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.graphics.Color;
import android.os.Bundle;
import android.os.IBinder;
import android.util.Log;
import android.view.ContextMenu;
import android.view.Menu;
import android.view.MenuItem;
import android.view.SubMenu;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.AbsListView;
import android.widget.AdapterView;
import android.widget.BaseAdapter;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;

import java.util.function.Consumer;

/**
 * The activity of context-menu-test: a small view at the top and a list below it, both registered for a context menu.
 * Once its window has the focus it says where to long-press, the middle of the list's third item ("ready: long press
 * at x,y"). That long press shows the list's menu as a popup at the touch, with the item's AdapterContextMenuInfo, and
 * the activity says to press back ("ready: press back"), which closes the popup. Each step first logs whether the
 * window has the focus, which a popup or a dialog takes and gives back. Once the focus is back after the popup,
 * each step 800 ms after the one before: the view's menu as a popup at a point (showContextMenu(x, y)), its "More"
 * submenu, whose "Share" is selected through the submenu, as a tap on it does; then openContextMenu, a dialog list
 * without a point, whose "Copy" is selected; then the dialog once more, which closeContextMenu closes. Then it binds
 * instances "a", "b" and "a" again of an isolated service, logs whose binders are the same once all three connected,
 * listens for cross-window blur and adds a screen recording callback, and logs "done".
 */
public class MenuActivity extends Activity {
    static final String TAG = "context-menu-test";
    static final int COPY = 1;
    static final int PASTE = 2;
    static final int MORE = 3;
    static final int SHARE = 4;
    static final long STEP_MS = 800;
    static final int ITEM_PX = 300;
    static final int ITEMS = 5;

    private View mTarget;
    private ListView mList;
    private SubMenu mMore;
    private boolean mReady;
    private boolean mPopupShown;
    private boolean mBackDone;

    /** The list's items, with ids that are not their positions. */
    final class Items extends BaseAdapter {
        @Override
        public int getCount() {
            return ITEMS;
        }

        @Override
        public Object getItem(int position) {
            return "Item " + position;
        }

        @Override
        public long getItemId(int position) {
            return 100 + position;
        }

        @Override
        public View getView(int position, View convertView, ViewGroup parent) {
            TextView view = convertView instanceof TextView ? (TextView) convertView : new TextView(MenuActivity.this);
            view.setText((String) getItem(position));
            view.setLayoutParams(new AbsListView.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ITEM_PX));
            return view;
        }
    }

    @Override
    protected void onCreate(Bundle state) {
        setTheme(android.R.style.Theme_DeviceDefault_NoActionBar);
        super.onCreate(state);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        mTarget = new View(this);
        mTarget.setBackgroundColor(Color.rgb(0x20, 0x60, 0xa0));
        content.addView(mTarget, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 200));
        mList = new ListView(this);
        mList.setAdapter(new Items());
        content.addView(mList, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(content);
        registerForContextMenu(mTarget);
        registerForContextMenu(mList);
        Log.i(TAG, "registered, long clickable " + mTarget.isLongClickable() + " " + mList.isLongClickable());
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus && mPopupShown && !mBackDone) {
            mBackDone = true;
            later(this::showAtPoint);
        }
        if (!hasFocus || mReady) {
            return;
        }
        mReady = true;
        mList.post(() -> {
            View third = mList.getChildAt(2);
            int[] at = new int[2];
            third.getLocationOnScreen(at);
            Log.i(TAG, "ready: long press at " + (at[0] + third.getWidth() / 2) + "," + (at[1] + third.getHeight() / 2));
        });
    }

    @Override
    public void onCreateContextMenu(ContextMenu menu, View view, ContextMenu.ContextMenuInfo info) {
        super.onCreateContextMenu(menu, view, info);
        menu.setHeaderTitle("Target");
        menu.add(Menu.NONE, COPY, 0, "Copy");
        menu.add(Menu.NONE, PASTE, 1, "Paste");
        mMore = menu.addSubMenu(Menu.NONE, MORE, 2, "More");
        mMore.add(Menu.NONE, SHARE, 0, "Share");
        String of = view == mList ? "the list" : view == mTarget ? "the view" : "another view";
        String about = "no info";
        if (info instanceof AdapterView.AdapterContextMenuInfo) {
            AdapterView.AdapterContextMenuInfo item = (AdapterView.AdapterContextMenuInfo) info;
            about = "position " + item.position + ", id " + item.id + ", the item's view "
                    + (item.targetView == mList.getChildAt(item.position - mList.getFirstVisiblePosition()));
        } else if (info != null) {
            about = "info " + info.getClass().getName();
        }
        Log.i(TAG, "create for " + of + ", " + about + ", items " + menu.size());
        if (view == mList && !mPopupShown) {
            mPopupShown = true;
            mList.post(() -> Log.i(TAG, "ready: press back"));
        }
    }

    @Override
    public boolean onContextItemSelected(MenuItem item) {
        Log.i(TAG, "selected " + item.getTitle() + " (" + item.getItemId() + "), info " + (item.getMenuInfo() != null));
        return true;
    }

    @Override
    public void onContextMenuClosed(Menu menu) {
        Log.i(TAG, "closed, items " + menu.size());
    }

    /**
     * The step 800 ms after this one, which first logs whether the window has the focus: read then, not as it comes,
     * because no API orders the focus a closed dialog gives back against the dialog's dismiss message: Android 15
     * delivers the dismiss message first, Minato the focus (a known difference of Minato's window host).
     */
    private void later(Runnable step) {
        mTarget.postDelayed(() -> {
            Log.i(TAG, "window focus " + hasWindowFocus());
            step.run();
        }, STEP_MS);
    }

    private void showAtPoint() {
        Log.i(TAG, "shown at a point " + mTarget.showContextMenu(mTarget.getWidth() / 2f, mTarget.getHeight() / 2f));
        later(this::openSubmenu);
    }

    private void openSubmenu() {
        Log.i(TAG, "open More: " + getWindow().performContextMenuIdentifierAction(MORE, 0));
        later(this::selectShare);
    }

    private void selectShare() {
        Log.i(TAG, "select Share in More: " + mMore.performIdentifierAction(SHARE, 0));
        later(this::showDialog);
    }

    private void showDialog() {
        openContextMenu(mTarget);
        Log.i(TAG, "dialog opened");
        later(this::selectCopy);
    }

    private void selectCopy() {
        Log.i(TAG, "select Copy: " + getWindow().performContextMenuIdentifierAction(COPY, 0));
        later(this::showAndClose);
    }

    private void showAndClose() {
        openContextMenu(mTarget);
        Log.i(TAG, "dialog opened again");
        later(this::close);
    }

    private void close() {
        closeContextMenu();
        Log.i(TAG, "closed by the activity");
        later(() -> {
            Log.i(TAG, "select after close: " + getWindow().performContextMenuIdentifierAction(COPY, 0));
            bindInstances();
        });
    }

    /** A connection that keeps its binder and, once all three connected, goes on. */
    final class Connection implements ServiceConnection {
        IBinder mBinder;

        @Override
        public void onServiceConnected(ComponentName name, IBinder binder) {
            mBinder = binder;
            Log.i(TAG, "connected " + name.getShortClassName());
            if (mA.mBinder != null && mB.mBinder != null && mA2.mBinder != null) {
                Log.i(TAG, "binders: a and a again the same " + (mA.mBinder == mA2.mBinder) + ", a and b the same "
                        + (mA.mBinder == mB.mBinder));
                unbindService(mA);
                unbindService(mB);
                unbindService(mA2);
                later(MenuActivity.this::windowAnswers);
            }
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
        }
    }

    private final Connection mA = new Connection();
    private final Connection mB = new Connection();
    private final Connection mA2 = new Connection();

    private void bindInstances() {
        Intent service = new Intent(this, IsolatedService.class);
        Log.i(TAG, "bind a " + bindIsolatedService(service, BIND_AUTO_CREATE, "a", getMainExecutor(), mA));
        Log.i(TAG, "bind b " + bindIsolatedService(service, BIND_AUTO_CREATE, "b", getMainExecutor(), mB));
        Log.i(TAG, "bind a again " + bindIsolatedService(service, BIND_AUTO_CREATE, "a", getMainExecutor(), mA2));
    }

    private void windowAnswers() {
        WindowManager wm = getWindowManager();
        Log.i(TAG, "blur enabled " + wm.isCrossWindowBlurEnabled());
        Consumer<Boolean> blur = new Consumer<Boolean>() {
            @Override
            public void accept(Boolean enabled) {
                Log.i(TAG, "blur listener " + enabled);
                wm.removeCrossWindowBlurEnabledListener(this);
            }
        };
        wm.addCrossWindowBlurEnabledListener(blur);
        Log.i(TAG, "blur listener added");
        Consumer<Integer> recording = state -> Log.i(TAG, "screen recording changed " + state);
        Log.i(TAG, "screen recording state " + wm.addScreenRecordingCallback(getMainExecutor(), recording));
        wm.removeScreenRecordingCallback(recording);
        later(() -> Log.i(TAG, "done"));
    }
}
