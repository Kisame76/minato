package io.github.kisame76.minato.test.tasklists;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/** The launcher: starts the second activity in its task once. */
public class MainActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (savedInstanceState == null) {
            startActivity(new Intent(this, SecondActivity.class));
        }
    }
}
