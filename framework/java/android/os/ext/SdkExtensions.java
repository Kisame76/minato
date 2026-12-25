package android.os.ext;

import android.os.SystemProperties;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;

/**
 * The versions of the SDK extensions, as Android 15's SdkExtensions answers them: the extension versions the system
 * image carries, read from the build.version.extensions.* properties (13 each when a property is not set, as the
 * emulator image of Android 15 answers), 0 for a number that is no extension. Two are deliberate deviations from the
 * emulator image. Minato has no Ad Services module, so its version is 0, as on a device without it, and libraries
 * that check it first (androidx.privacysandbox.ads) take the absent path. Minato has no android.net.http either, the
 * HttpEngine that S extension version 7 brings, so the S extension's version is 6, the last one without it: Cronet
 * counts the platform's HttpEngine as a provider when that version is 7 or more and then calls
 * HttpEngine.getVersionString(), which here would be a NoClassDefFoundError out of new CronetEngine.Builder. With 6,
 * Cronet takes the provider it carries itself (its own network stack, or its fallback over HttpURLConnection).
 */
public final class SdkExtensions {
    /** The extension of the Android Ad Services module. */
    public static final int AD_SERVICES = 1_000_000;

    /** The version Android 15's emulator image reports for each extension it has (apk-runner-35, 2026-11-03). */
    private static final int CURRENT = 13;

    /** The last S extension version without android.net.http, which Minato does not have. */
    private static final int S_WITHOUT_HTTP_ENGINE = 6;

    private static final Map<Integer, Integer> sVersions = versions();

    private SdkExtensions() {
    }

    private static Map<Integer, Integer> versions() {
        Map<Integer, Integer> map = new HashMap<>();
        map.put(30, SystemProperties.getInt("build.version.extensions.r", CURRENT));
        map.put(31, S_WITHOUT_HTTP_ENGINE);
        map.put(33, SystemProperties.getInt("build.version.extensions.t", CURRENT));
        map.put(34, SystemProperties.getInt("build.version.extensions.u", CURRENT));
        map.put(35, SystemProperties.getInt("build.version.extensions.v", CURRENT));
        map.put(AD_SERVICES, 0);
        return Collections.unmodifiableMap(map);
    }

    public static int getExtensionVersion(int extension) {
        if (extension < 30) {
            throw new IllegalArgumentException("not a valid extension: " + extension);
        }
        Integer version = sVersions.get(extension);
        return version == null ? 0 : version;
    }

    public static Map<Integer, Integer> getAllExtensionVersions() {
        return sVersions;
    }
}
