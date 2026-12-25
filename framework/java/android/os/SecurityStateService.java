/*
 * The security state service: the ISecurityStateManager of system_server, local in the app's process, which
 * ServiceManager's table gives as "security_state" and SecurityStateManager asks. getGlobalSecurityState fills its
 * Bundle by the rules of Android 15's SecurityStateManagerService, from what Minato already answers, so no level is
 * made up: the system's patch level is Build.VERSION.SECURITY_PATCH; the vendor's is the property
 * ro.vendor.build.security_patch, "" when unset, as it is in Minato and in the reference emulator; the kernel version
 * is the x.y.z at the start of uname's release; the module metadata provider of the platform's configuration and each
 * WebView provider map to their version names, "" for a package the package manager does not know (Minato has no
 * module metadata package); the configuration's security state packages, empty in AOSP's, add nothing. Minato's one
 * WebView provider is the package its WebView reports (WebViewPackage). It is AIDL's Default class, as the device
 * identifiers service is.
 */
package android.os;

import android.app.ActivityThread;
import android.app.Application;
import android.content.pm.PackageManager;
import android.content.res.Resources;
import android.system.Os;

import com.android.internal.minato.webkit.WebViewPackage;

import java.util.regex.Matcher;
import java.util.regex.Pattern;

public final class SecurityStateService extends ISecurityStateManager.Default {
    /** Android 15's ro.vendor.build.security_patch and kernel release pattern (SecurityStateManagerService). */
    private static final String VENDOR_SECURITY_PATCH_PROPERTY_KEY = "ro.vendor.build.security_patch";
    private static final Pattern KERNEL_RELEASE_PATTERN = Pattern.compile("(\\d+\\.\\d+\\.\\d+)(.*)");

    private final Binder mBinder = new Binder();

    private SecurityStateService() {
        mBinder.attachInterface(this, ISecurityStateManager.Stub.DESCRIPTOR);
    }

    /** ServiceManager's maker for "security_state": the Binder that carries a new service. */
    public static IBinder newBinder() {
        return new SecurityStateService().asBinder();
    }

    @Override
    public IBinder asBinder() {
        return mBinder;
    }

    @Override
    public Bundle getGlobalSecurityState() {
        Bundle state = new Bundle();
        state.putString(SecurityStateManager.KEY_SYSTEM_SPL, Build.VERSION.SECURITY_PATCH);
        state.putString(SecurityStateManager.KEY_VENDOR_SPL,
                SystemProperties.get(VENDOR_SECURITY_PATCH_PROPERTY_KEY, ""));
        Resources system = Resources.getSystem();
        String provider = system.getString(com.android.internal.R.string.config_defaultModuleMetadataProvider);
        if (!provider.isEmpty()) {
            state.putString(provider, versionName(provider));
        }
        state.putString(SecurityStateManager.KEY_KERNEL_VERSION, kernelVersion());
        state.putString(WebViewPackage.PACKAGE_NAME, versionName(WebViewPackage.PACKAGE_NAME));
        for (String name : system.getStringArray(com.android.internal.R.array.config_securityStatePackages)) {
            state.putString(name, versionName(name));
        }
        return state;
    }

    /** The package's version name as the package manager gives it, "" for a package it does not know. */
    private static String versionName(String packageName) {
        Application application = ActivityThread.currentApplication();
        if (application == null || packageName.isEmpty()) {
            return "";
        }
        try {
            return application.getPackageManager().getPackageInfo(packageName, 0).versionName;
        } catch (PackageManager.NameNotFoundException e) {
            return "";
        }
    }

    /** The x.y.z at the start of uname's release, "" when it has none. */
    private static String kernelVersion() {
        Matcher matcher = KERNEL_RELEASE_PATTERN.matcher(Os.uname().release);
        return matcher.matches() ? matcher.group(1) : "";
    }
}
