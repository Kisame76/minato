package io.github.kisame76.minato.test.tasklists;

import android.app.Application;

/**
 * The task lists in the application's onCreate: Android's task already holds the record of the activity the start
 * launches, before the app's process exists.
 */
public class TaskListsApplication extends Application {
    @Override
    public void onCreate() {
        super.onCreate();
        Tasks.log("in the application's onCreate", this, -1);
    }
}
