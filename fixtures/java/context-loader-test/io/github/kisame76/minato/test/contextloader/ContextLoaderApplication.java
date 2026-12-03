package io.github.kisame76.minato.test.contextloader;

import android.app.Application;
import android.content.Context;
import android.util.Log;

import java.net.URL;

/**
 * The context class loader of the app's threads. Android sets it to the app's class loader on the main thread before
 * it makes the Application (LoadedApk.initializeJavaContextClassLoader), and a new thread takes the one of the thread
 * that made it, so a library that loads through Thread.getContextClassLoader, as ServiceLoader.load and JAXP's
 * factories do, finds the app's classes and the entries of its APK. Checked in attachBaseContext, in onCreate and on a
 * thread made in onCreate: whether the loader is the one that loaded this class, whether it loads Helper, and whether
 * it finds the APK's assets/context-loader-test.txt as a resource, the way ServiceLoader finds a META-INF/services
 * entry. Then the app loader's parent, which Android's ApplicationLoaders makes the boot class path's loader. Each line
 * goes to the log under the tag "context-loader-test".
 */
public class ContextLoaderApplication extends Application {
    static final String TAG = "context-loader-test";
    static final String HELPER = "io.github.kisame76.minato.test.contextloader.Helper";
    static final String ASSET = "assets/context-loader-test.txt";

    /** The calling thread's context class loader, as three lines that begin with `where`. */
    static void check(String where) {
        ClassLoader loader = Thread.currentThread().getContextClassLoader();
        Log.i(TAG, where + ": context loader is the app's: "
                + (loader == ContextLoaderApplication.class.getClassLoader()));
        Log.i(TAG, where + ": Helper through it: " + load(loader));
        Log.i(TAG, where + ": asset through it: " + find(loader));
    }

    /** "loads", or the simple name of what loading Helper through `loader` threw. */
    static String load(ClassLoader loader) {
        if (loader == null) {
            return "no loader";
        }
        try {
            loader.loadClass(HELPER);
            return "loads";
        } catch (Throwable thrown) {
            return thrown.getClass().getSimpleName();
        }
    }

    /** Where `loader` finds the asset: in the APK (a URL that ends in "!/" and its name), elsewhere, or not at all. */
    static String find(ClassLoader loader) {
        if (loader == null) {
            return "no loader";
        }
        URL url = loader.getResource(ASSET);
        if (url == null) {
            return "missing";
        }
        return url.toString().endsWith("!/" + ASSET) ? "found in the APK" : "found elsewhere";
    }

    /**
     * The app loader's parent: its class, whether it is the system class loader's parent and the loader of a framework
     * class (Application), and what is above it. Code that walks the loaders of an app or tells framework classes from
     * its own by their loader sees these.
     */
    static void parents() {
        ClassLoader parent = ContextLoaderApplication.class.getClassLoader().getParent();
        Log.i(TAG, "the app loader's parent: " + (parent == null ? "none" : parent.getClass().getName()));
        Log.i(TAG, "it is the system loader's parent: " + (parent == ClassLoader.getSystemClassLoader().getParent()));
        Log.i(TAG, "it is Application's loader: " + (parent == Application.class.getClassLoader()));
        ClassLoader above = parent == null ? null : parent.getParent();
        Log.i(TAG, "above it: " + (above == null ? "none" : above.getClass().getName()));
    }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        check("attachBaseContext");
    }

    @Override
    public void onCreate() {
        super.onCreate();
        check("onCreate");
        Thread thread = new Thread(() -> check("new thread"), "context-loader-worker");
        thread.start();
        try {
            thread.join();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        parents();
        Log.i(TAG, "done");
    }
}
