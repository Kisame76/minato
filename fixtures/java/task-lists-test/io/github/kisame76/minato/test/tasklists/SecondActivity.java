package io.github.kisame76.minato.test.tasklists;

import android.app.Activity;
import android.app.ActivityManager;
import android.util.Log;

/**
 * The task lists with two activities in the task, the counts the lists take, then the app task's
 * finishAndRemoveTask: the second activity, the top, pauses as a finishing one.
 */
public class SecondActivity extends Activity {
    private boolean mFinishing;

    @Override
    @SuppressWarnings("deprecation")
    protected void onResume() {
        super.onResume();
        if (mFinishing) {
            return;
        }
        Tasks.log("in the second activity", this, getTaskId());
        ActivityManager manager = getSystemService(ActivityManager.class);
        String recentNegative;
        try {
            recentNegative = String.valueOf(manager.getRecentTasks(-1, 0).size());
        } catch (IllegalArgumentException thrown) {
            recentNegative = thrown.getClass().getSimpleName();
        }
        Log.i(Tasks.TAG, "running tasks of at most 0: " + manager.getRunningTasks(0).size()
                + ", recent tasks of at most 0: " + manager.getRecentTasks(0, 0).size() + ", of at most -1: "
                + recentNegative);
        mFinishing = true;
        manager.getAppTasks().get(0).finishAndRemoveTask();
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (mFinishing) {
            Log.i(Tasks.TAG, "after finishAndRemoveTask the second activity pauses, finishing: " + isFinishing());
            Log.i(Tasks.TAG, "done");
        }
    }
}
