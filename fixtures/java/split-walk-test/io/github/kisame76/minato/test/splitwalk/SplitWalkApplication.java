package io.github.kisame76.minato.test.splitwalk;

import android.app.Application;
import android.content.pm.ApplicationInfo;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * The split walk test: an app installed as a split set whose JNI library comes, compressed, from its ABI config split
 * (extractNativeLibs true), as Play serves such an app. It logs what the app sees of the set in forms only, with its
 * code path as {@code <code>}: the set's ApplicationInfo fields, its class loader's class path and native library
 * directories (the app's, then the system's), java.library.path and what each of its folders is, then its JNI
 * library's lines: which of the set's files /proc/self/maps lists, the names its own library
 * goes by, and where the app's libraries stand in the whole module list. Lines that differ by device (counts, the
 * module list's order, each file's mappings) go to the tag split-walk-test-device, which a comparison only shows.
 */
public class SplitWalkApplication extends Application {
    private static final String TAG = "split-walk-test";
    private static final String DEVICE = "split-walk-test-device";
    private static final String DEVICE_PREFIX = "device ";

    private static native String walk(String codePath);

    @Override
    public void onCreate() {
        super.onCreate();
        ApplicationInfo info = getApplicationInfo();
        String code = new File(info.sourceDir).getParent();
        // Android 15's form (PackageManagerServiceUtils.getNextCodePath): two halves of 16 random bytes, URL-safe
        // base64 with padding.
        String random = "[A-Za-z0-9_-]{22}==";
        boolean android = Pattern.matches(
                "/data/app/~~" + random + "/" + Pattern.quote(getPackageName()) + "-" + random, code);
        Log.i(TAG, "code path: " + (android ? "/data/app/~~<r>/<package>-<r>" : "other"));
        Log.i(TAG, "sourceDir: " + masked(info.sourceDir, code));
        Log.i(TAG, "publicSourceDir: " + masked(info.publicSourceDir, code));
        Log.i(TAG, "splitNames: " + joined(info.splitNames, null));
        Log.i(TAG, "splitSourceDirs: " + joined(info.splitSourceDirs, code));
        Log.i(TAG, "splitPublicSourceDirs: " + joined(info.splitPublicSourceDirs, code));
        Log.i(TAG, "nativeLibraryDir: " + masked(info.nativeLibraryDir, code));
        Log.i(TAG, "extractNativeLibs: " + ((info.flags & ApplicationInfo.FLAG_EXTRACT_NATIVE_LIBS) != 0));
        // BaseDexClassLoader's toString, whose directories are the loader's own, then the system's
        // (java.library.path): "<class>[DexPathList[[zip file "<path>", ...],nativeLibraryDirectories=[...]]]".
        ClassLoader loader = getClassLoader();
        String text = loader.toString();
        Log.i(TAG, "class loader: " + loader.getClass().getName());
        List<String> zips = new ArrayList<>();
        Matcher zip = Pattern.compile("zip file \"([^\"]*)\"").matcher(text);
        while (zip.find()) {
            zips.add(masked(zip.group(1), code));
        }
        Log.i(TAG, "class path: " + String.join(", ", zips));
        Matcher directories = Pattern.compile("nativeLibraryDirectories=\\[([^\\]]*)\\]").matcher(text);
        if (directories.find()) {
            // The app's own directories (below its code path) and the system's, each on a line of its own.
            List<String> forms = new ArrayList<>();
            List<String> systems = new ArrayList<>();
            for (String directory : directories.group(1).split(", ")) {
                String form = masked(directory, code);
                (form.startsWith("<code>") ? forms : systems).add(form);
            }
            Log.i(TAG, "library path: " + String.join(", ", forms));
            Log.i(TAG, "system library path: " + String.join(", ", systems));
        } else {
            Log.i(TAG, "library path: not in the class loader's text");
        }
        // The system's part of that list: java.library.path, which libcore takes from the linker's default library
        // path (android_get_LD_LIBRARY_PATH), and what each of its folders is, as DexPathList keeps folders only.
        String system = System.getProperty("java.library.path");
        Log.i(TAG, "java.library.path: " + (system == null ? "null" : system));
        if (system != null && !system.isEmpty()) {
            for (String folder : system.split(":")) {
                Log.i(TAG, "folder " + folder + ": " + kind(folder));
            }
        }
        System.loadLibrary("split-walk-test");
        for (String line : walk(code).split("\n")) {
            if (line.startsWith(DEVICE_PREFIX)) {
                Log.i(DEVICE, line.substring(DEVICE_PREFIX.length()));
            } else {
                Log.i(TAG, line);
            }
        }
        Log.i(TAG, "done");
    }

    /** What stat says `path` is: "folder", "other file", or the errno's name. */
    private static String kind(String path) {
        try {
            StructStat status = Os.stat(path);
            return OsConstants.S_ISDIR(status.st_mode) ? "folder" : "other file";
        } catch (ErrnoException e) {
            String name = OsConstants.errnoName(e.errno);
            return name != null ? name : "errno " + e.errno;
        }
    }

    /** `path` with the app's code path as <code>, else as it is; "null" for none. */
    private static String masked(String path, String code) {
        if (path == null) {
            return "null";
        }
        if (code != null && (path.equals(code) || path.startsWith(code + "/"))) {
            return "<code>" + path.substring(code.length());
        }
        return path;
    }

    private static String joined(String[] values, String code) {
        if (values == null) {
            return "null";
        }
        List<String> forms = new ArrayList<>();
        for (String value : values) {
            forms.add(code != null ? masked(value, code) : value);
        }
        return String.join(", ", forms);
    }
}
