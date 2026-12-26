#!/usr/bin/env bash
# Checks ADR-0045 decision 3's generated managers: tools/managergen writes AudioManager from core/api/current.txt
# and every public class of the Connectivity (with its T part) and Wi-Fi modules' API files, with the hand files of
# framework/managers, into build/managers/gen; and, as compile-only stubs in build/managers/stubs, the core types
# they reach through their signatures, as android.jar would give them; a stub leaves out a member that names a type
# in no API file (another module's). libcore's and ICU's API files are the libraries': their types are the boot
# jars'. location/api/current.txt gives the location types the Wi-Fi module names. Then:
#   - javac 17 compiles both against the boot jars' system image (tools/build-framework.sh), as framework.jar's
#     classes are, with every warning an error but those the API's own signatures bring: deprecated types, raw
#     types, generic varargs, and Throwables without a serialVersionUID, which no API file lists. A hand file's
#     bodies may call framework.jar's own types, as they do in its build (TrafficStats' Log, StrictMode and
#     Process): its classes and stubs.jar stand behind the sources;
#   - each of the three managers has the hidden ctor (android.content.Context) that SystemServiceRegistry calls.
# AudioDeviceInfo is among the generated classes, as AudioManager's hand file makes its devices; AudioTrack is
# not, as its hand file calls AudioFormat's hidden members, which framework.jar's build has (tools/framework-check.sh).
# Nor is Spatializer: framework.jar takes AOSP's own (framework/sources.txt), whose hidden ctor AudioManager's hand
# file calls, so its stub is left out, as framework.jar's build leaves out the stub of a type it defines, and
# classes.jar's class stands behind the hand file.
# Nor is MediaSessionManager, whose signatures name the media module's Session2Token, in no API file here (the
# module's are not fetched): framework.jar's build compiles it against our placeholder of that class.
# The stubs never go into framework.jar; ADR-0039 b3/c's build of frameworks/base takes their place. Prints the
# counts of classes, methods and stubs.
# Needs the API files of tools/fetch-sources.py --set framework, libcore's of --set art, and build/framework/system,
# classes.jar and stubs.jar of tools/build-framework.sh.
# Usage: tools/managers-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

JDK=$(echo build/tools/jdk-17/*/Contents/Home)
SOURCES=build/sources
OUT=build/managers
LIBCORE=$SOURCES/libcore/api/current.txt
ICU=$SOURCES/icu/android_icu4j/api/public/current.txt
LOCATION=$SOURCES/location_api/location/api/current.txt
CORE=$SOURCES/frameworks_base_api/core/api/current.txt
CONNECTIVITY=$SOURCES/connectivity_api/framework/api/current.txt
CONNECTIVITY_T=$SOURCES/connectivity_t_api/framework-t/api/current.txt
WIFI=$SOURCES/wifi_api/framework/api/current.txt
BLUETOOTH=$SOURCES/bluetooth_api/framework/api/current.txt
NFC=$SOURCES/nfc_api/nfc/api/current.txt
PERMISSION=$SOURCES/permission_api/framework-s/api/current.txt
for needed in "$JDK/bin/javac" "$LIBCORE" "$ICU" "$LOCATION" "$CORE" "$CONNECTIVITY" "$CONNECTIVITY_T" "$WIFI" "$BLUETOOTH" "$NFC" "$PERMISSION" \
    build/framework/system build/framework/classes.jar build/framework/stubs.jar build/art/java/all-classes.jar; do
  if [[ ! -e "$needed" ]]; then
    echo "$needed is missing: tools/fetch-sources.py --set framework and --set art, tools/build-art.sh and" \
      "tools/build-framework.sh make it." >&2
    exit 1
  fi
done

rm -rf "$OUT"
mkdir -p "$OUT/classes"
python3 tools/managergen/managergen.py --library-api "$LIBCORE" --library-api "$ICU" \
  --api "$CORE" --api "$LOCATION" --all-of "$CONNECTIVITY" --all-of "$CONNECTIVITY_T" --all-of "$WIFI" \
  --api "$BLUETOOTH" --api "$NFC" --api "$PERMISSION" \
  --class android.media.AudioManager --class android.telephony.TelephonyManager \
  --class android.media.MediaRouter --class android.media.MediaRouter2 \
  --class android.telephony.SubscriptionManager \
  --class android.telecom.TelecomManager --class android.telephony.CarrierConfigManager \
  --class android.media.midi.MidiManager --class android.media.projection.MediaProjectionManager \
  --class android.telephony.SubscriptionInfo --class android.telecom.PhoneAccount \
  --class android.media.midi.MidiDevice --class android.media.projection.MediaProjection \
  --class android.bluetooth.BluetoothManager --class android.bluetooth.BluetoothAdapter \
  --class android.bluetooth.BluetoothDevice --class android.bluetooth.BluetoothProfile \
  --class android.os.DropBoxManager \
  --class android.bluetooth.BluetoothGatt --class android.bluetooth.BluetoothGattCallback \
  --class android.bluetooth.BluetoothGattService --class android.bluetooth.BluetoothGattCharacteristic \
  --class android.bluetooth.BluetoothGattDescriptor --class android.bluetooth.BluetoothGattServer \
  --class android.bluetooth.BluetoothGattServerCallback --class android.bluetooth.BluetoothSocket \
  --class android.bluetooth.BluetoothServerSocket --class android.bluetooth.BluetoothClass \
  --class android.bluetooth.le.BluetoothLeScanner --class android.bluetooth.le.BluetoothLeAdvertiser \
  --class android.bluetooth.le.ScanCallback --class android.bluetooth.le.ScanFilter \
  --class android.bluetooth.le.ScanRecord --class android.bluetooth.le.ScanResult \
  --class android.bluetooth.le.ScanSettings --class android.bluetooth.le.AdvertiseCallback \
  --class android.bluetooth.le.AdvertiseData --class android.bluetooth.le.AdvertiseSettings \
  --class android.nfc.NfcManager --class android.nfc.NfcAdapter --class android.app.role.RoleManager \
  --class android.hardware.fingerprint.FingerprintManager --class android.app.GrammaticalInflectionManager \
  --class android.print.PrintManager --class android.widget.ShareActionProvider \
  --class android.service.quicksettings.TileService --class android.service.quicksettings.Tile \
  --class android.drm.DrmManagerClient --class android.drm.DrmConvertedStatus --class android.drm.DrmErrorEvent \
  --class android.drm.DrmEvent --class android.drm.DrmInfo --class android.drm.DrmInfoEvent \
  --class android.drm.DrmInfoRequest --class android.drm.DrmInfoStatus --class android.drm.DrmRights \
  --class android.drm.DrmStore --class android.drm.DrmSupportInfo --class android.drm.DrmUtils \
  --class android.drm.ProcessedData \
  --class android.telephony.PhoneStateListener --class android.telephony.TelephonyCallback \
  --class android.media.AudioDeviceInfo --class android.os.Vibrator \
  --class android.app.ActivityOptions --class android.app.BroadcastOptions --class android.app.SearchManager \
  --class android.app.admin.DevicePolicyManager --class android.app.WallpaperManager \
  --class android.content.pm.LauncherApps --class android.content.pm.LauncherActivityInfo \
  --class android.widget.Toolbar --class android.app.VoiceInteractor \
  --class android.window.SplashScreen \
  --class android.app.LocaleManager --class android.os.storage.OnObbStateChangeListener \
  --class android.net.http.SslCertificate \
  --class android.net.TransportInfo --class android.net.IpPrefix --class android.net.RouteInfo \
  --class android.net.DhcpInfo --class android.net.http.SslError --class android.telephony.BarringInfo \
  --class android.telephony.ims.ImsReasonInfo \
  --class android.telephony.PreciseDataConnectionState --class android.telephony.TelephonyDisplayInfo \
  --class android.hardware.lights.LightsManager \
  --class android.os.VibratorManager --class android.net.wifi.WifiInfo --class android.net.wifi.WifiConfiguration \
  --class android.net.wifi.hotspot2.PasspointConfiguration --class android.net.wifi.SoftApConfiguration \
  --class android.net.wifi.WifiNetworkSpecifier --class android.net.wifi.WifiNetworkSuggestion \
  --class android.net.wifi.WifiSsid --class android.net.wifi.WpsInfo \
  --class android.credentials.GetCredentialRequest \
  --class android.credentials.GetCredentialResponse \
  --class android.media.AudioDeviceCallback \
  --class android.media.AudioMixerAttributes \
  --class android.net.IpSecManager \
  --class android.net.ProxyInfo \
  --class android.net.SocketKeepalive \
  --class android.os.VibrationAttributes \
  --class android.service.notification.ZenPolicy \
  --class android.telecom.PhoneAccountHandle \
  --class android.telephony.IccOpenLogicalChannelResponse \
  --class android.telephony.NetworkScan \
  --class android.telephony.NetworkScanRequest \
  --class android.telephony.ServiceState \
  --class android.telephony.SignalStrength \
  --class android.telephony.SignalStrengthUpdateRequest \
  --class android.telephony.TelephonyScanManager \
  --class android.telephony.VisualVoicemailSmsFilterSettings \
  --class android.view.inputmethod.InputMethodInfo \
  --class android.view.inputmethod.InputMethodSubtype \
  --class android.view.translation.TranslationCapability \
  --class android.media.RemoteControlClient \
  --class android.media.RemoteController \
  --class android.service.notification.ZenDeviceEffects \
  --class android.telephony.CellLocation \
  --class android.view.inputmethod.ConnectionlessHandwritingCallback \
  --class android.app.AutomaticZenRule \
  --class android.service.notification.Condition \
  --class android.view.translation.ViewTranslationRequest \
  --placeholder android.view.SurfaceControl \
  --placeholder android.graphics.SurfaceTexture \
  --placeholder android.graphics.Movie \
  --placeholder android.view.WindowId \
  --placeholder android.window.InputTransferToken \
  --placeholder android.window.TrustedPresentationThresholds \
  --placeholder android.os.SharedMemory \
  --placeholder android.os.MemoryFile \
  --placeholder android.view.displayhash.DisplayHashResultCallback \
  --class android.view.contentcapture.ContentCaptureSession \
  --hand framework/managers --out "$OUT/gen" --references-out "$OUT/stubs"
# framework.jar's own types that a hand file calls beyond the API: no stub stands in for them.
rm -f "$OUT/stubs/android/media/Spatializer.java"
rm -f "$OUT/stubs/android/media/MediaRoute2Info.java" "$OUT/stubs/android/media/RoutingSessionInfo.java" \
  "$OUT/stubs/android/media/RouteDiscoveryPreference.java"

# The boot jars' java.base exports only the JDK's packages; framework.jar's classes see the rest, as on Android.
"$JDK/bin/jar" tf build/art/java/all-classes.jar | sed -n 's|/[^/]*\.class$||p' | sort -u \
  | grep -v '^javax\{0,1\}/' | tr / . | sed 's|.*|--add-exports java.base/&=ALL-UNNAMED|' > "$OUT/exports"
# java.base holds android.annotation, so that the classpath's types of that package are hidden: its annotations from
# classes.jar and stubs.jar patch java.base, as tools/build-framework.sh's do.
mkdir -p "$OUT/annotations"
for jar in build/framework/stubs.jar build/framework/classes.jar; do
  (cd "$OUT/annotations" && "$OLDPWD/$JDK/bin/jar" xf "$OLDPWD/$jar" android/annotation)
done
find "$OUT/gen" "$OUT/stubs" framework/java/com/android/minato/services -name '*.java' | sort > "$OUT/sources"
"$JDK/bin/javac" -J-Xmx4g -source 17 -target 17 --system=build/framework/system @"$OUT/exports" \
  --patch-module java.base="$OUT/annotations" \
  -XDstringConcat=inline -encoding UTF-8 -Xlint:all,-deprecation,-rawtypes,-unchecked,-serial -Werror \
  -Xmaxerrs 1000 -classpath build/framework/classes.jar:build/framework/stubs.jar -d "$OUT/classes" \
  @"$OUT/sources"

failed=0
for manager in android.media.AudioManager android.net.ConnectivityManager android.net.wifi.WifiManager \
    android.telephony.TelephonyManager; do
  if "$JDK/bin/javap" -p -cp "$OUT/classes" "$manager" | grep -qF "  public $manager(android.content.Context);"; then
    echo "ok    $manager has its hidden ctor (Context)"
  else
    echo "FAIL  $manager lacks the hidden ctor (Context) SystemServiceRegistry calls"
    failed=$((failed + 1))
  fi
done
generated=$(find "$OUT/gen" -name '*.java' | wc -l | tr -d ' ')
stubs=$(find "$OUT/stubs" -name '*.java' | wc -l | tr -d ' ')
methods=$(grep -rh 'Unwritten.log(' "$OUT/gen" | wc -l | tr -d ' ')
echo "managers check: $generated classes with $methods generated bodies, $stubs compile-only stubs"
[[ $failed -eq 0 ]] || { echo "managers check: $failed failed"; exit 1; }
echo "managers check: fine"
