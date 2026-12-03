package io.github.kisame76.minato.test.tasklists;

import android.app.ActivityManager;
import android.app.ActivityManager.AppTask;
import android.app.ActivityManager.RecentTaskInfo;
import android.app.ActivityManager.RunningTaskInfo;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

import java.util.List;
import java.util.TreeSet;

/**
 * What ActivityManager's task lists show an app of its own task, logged under the tag "task-lists-test". An app
 * without GET_TASKS sees only its own tasks; each line holds only what is the same on every run (the task's id is
 * compared, never printed).
 */
final class Tasks {
    static final String TAG = "task-lists-test";

    private Tasks() {
    }

    /** The three lists' sizes and their first entries, each line starting with `where`. */
    @SuppressWarnings("deprecation")
    static void log(String where, Context context, int activityTaskId) {
        ActivityManager manager = context.getSystemService(ActivityManager.class);
        List<RunningTaskInfo> running = manager.getRunningTasks(5);
        List<RecentTaskInfo> recent = manager.getRecentTasks(5, 0);
        List<AppTask> app = manager.getAppTasks();
        Log.i(TAG, where + ": running tasks " + size(running) + ", recent tasks " + size(recent) + ", app tasks "
                + size(app));
        if (running != null && !running.isEmpty()) {
            RunningTaskInfo task = running.get(0);
            Log.i(TAG, where + ": running: " + task(task.baseActivity, task.topActivity, task.numActivities,
                    task.isRunning) + ", id is the task's: " + (task.id == task.taskId) + taskId(task.taskId,
                    activityTaskId));
        }
        if (recent != null && !recent.isEmpty()) {
            RecentTaskInfo task = recent.get(0);
            Log.i(TAG, where + ": recent: " + task(task.baseActivity, task.topActivity, task.numActivities,
                    task.isRunning) + ", id and persistent id are the task's: " + (task.id == task.taskId
                    && task.persistentId == task.taskId) + taskId(task.taskId, activityTaskId));
        }
        if (app != null && !app.isEmpty()) {
            RecentTaskInfo task;
            try {
                task = app.get(0).getTaskInfo();
            } catch (RuntimeException thrown) {
                Log.i(TAG, where + ": app task: " + thrown.getClass().getSimpleName());
                return;
            }
            Log.i(TAG, where + ": app task: " + task(task.baseActivity, task.topActivity, task.numActivities,
                    task.isRunning) + ", base intent " + intent(task.baseIntent) + taskId(task.taskId,
                    activityTaskId));
        }
    }

    private static String size(List<?> list) {
        return list == null ? "null" : String.valueOf(list.size());
    }

    private static String task(ComponentName base, ComponentName top, int activities, boolean isRunning) {
        return "base " + name(base) + ", top " + name(top) + ", activities " + activities + ", running " + isRunning;
    }

    /** Whether the entry's task is the activity's (Activity.getTaskId); nothing outside an activity. */
    private static String taskId(int taskId, int activityTaskId) {
        return activityTaskId == -1 ? "" : ", the activity's task: " + (taskId == activityTaskId);
    }

    private static String intent(Intent intent) {
        if (intent == null) {
            return "null";
        }
        TreeSet<String> categories = intent.getCategories() == null ? new TreeSet<>()
                : new TreeSet<>(intent.getCategories());
        return intent.getAction() + " " + categories + " " + name(intent.getComponent());
    }

    private static String name(ComponentName component) {
        return component == null ? "null" : component.getShortClassName();
    }
}
