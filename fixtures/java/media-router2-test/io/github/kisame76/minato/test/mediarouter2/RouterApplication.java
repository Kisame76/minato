package io.github.kisame76.minato.test.mediarouter2;

import android.app.Application;
import android.content.Context;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.media.MediaRoute2Info;
import android.media.MediaRouter;
import android.media.MediaRouter2;
import android.media.RouteDiscoveryPreference;
import android.media.RouteListingPreference;
import android.media.RoutingSessionInfo;
import android.util.Log;

import java.lang.reflect.InvocationTargetException;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * media-router2-test: MediaRouter2 on a phone with no route provider, as androidx.mediarouter's MediaRoute2Provider
 * (an app that declares MediaTransferReceiver) and Media3's DefaultSuitableOutputChecker ask it: one instance per
 * process, the three callbacks, the routes, the system controller with the phone's own output (beside the audio
 * manager's built-in speaker and the legacy router's default route), a transfer to a route nobody offers, stop, the
 * route listing preference, a scan, and the privileged instances an app without the permission asks for. Names,
 * ids and counts that differ by device go to media-router2-test-device.
 */
public final class RouterApplication extends Application {
    private static final String TAG = "media-router2-test";
    private static final String DEVICE = TAG + "-device";

    private final AtomicInteger mRouteUpdates = new AtomicInteger();
    private final AtomicInteger mControllerUpdates = new AtomicInteger();
    private volatile CountDownLatch mTransferAnswer = new CountDownLatch(1);
    private volatile String mTransfer = "none";
    private volatile MediaRouter2 mRouter;

    @Override
    public void onCreate() {
        super.onCreate();
        new Thread(this::probe, "probes").start();
    }

    private void probe() {
        try {
            probeAll();
        } catch (Throwable e) {
            Log.i(TAG, "probe ended: " + e);
        }
        Log.i(TAG, "done");
    }

    private static String route(MediaRoute2Info route) {
        return "type " + route.getType() + ", system " + route.isSystemRoute() + ", features "
                + route.getFeatures() + ", connection " + route.getConnectionState() + ", volume handling "
                + route.getVolumeHandling() + ", suitability " + route.getSuitabilityStatus();
    }

    private void probeAll() throws Exception {
        MediaRouter2 router = MediaRouter2.getInstance(this);
        mRouter = router;
        Log.i(TAG, "instance: " + (router != null) + ", the same again " + (router == MediaRouter2.getInstance(this))
                + ", for the application context " + (router == MediaRouter2.getInstance(getApplicationContext())));
        privileged();

        Executor main = getMainExecutor();
        MediaRouter2.RouteCallback routes = new MediaRouter2.RouteCallback() {
            @Override
            public void onRoutesUpdated(List<MediaRoute2Info> list) {
                mRouteUpdates.incrementAndGet();
            }
        };
        MediaRouter2.TransferCallback transfers = new MediaRouter2.TransferCallback() {
            @Override
            public void onTransfer(MediaRouter2.RoutingController from, MediaRouter2.RoutingController to) {
                mTransfer = "transfer to the system controller " + (to == mRouter.getSystemController());
                mTransferAnswer.countDown();
            }

            @Override
            public void onTransferFailure(MediaRoute2Info requested) {
                mTransfer = "failure for the route asked " + requested.getId().equals("nobody's route");
                mTransferAnswer.countDown();
            }

            @Override
            public void onStop(MediaRouter2.RoutingController controller) {
                mTransfer = "stop of the system controller " + (controller == mRouter.getSystemController());
                mTransferAnswer.countDown();
            }
        };
        MediaRouter2.ControllerCallback controllers = new MediaRouter2.ControllerCallback() {
            @Override
            public void onControllerUpdated(MediaRouter2.RoutingController controller) {
                mControllerUpdates.incrementAndGet();
            }
        };
        RouteDiscoveryPreference preference = new RouteDiscoveryPreference.Builder(
                Arrays.asList(MediaRoute2Info.FEATURE_LIVE_AUDIO, MediaRoute2Info.FEATURE_LIVE_VIDEO), false).build();
        // The route callback last: its registration is what makes the router send the routes and the system
        // session, so that the other two are there whenever that answer comes.
        router.registerControllerCallback(main, controllers);
        router.registerTransferCallback(main, transfers);
        router.registerRouteCallback(main, routes, preference);
        Thread.sleep(1500);
        Log.i(TAG, "route updates after registering: " + mRouteUpdates.get() + ", controller updates "
                + mControllerUpdates.get());

        List<MediaRoute2Info> all = router.getRoutes();
        Log.i(TAG, "routes: " + all.size());
        for (MediaRoute2Info r : all) {
            Log.i(TAG, "route: " + route(r));
            Log.i(DEVICE, "route: id " + r.getId() + ", name " + r.getName());
        }

        MediaRouter2.RoutingController system = router.getSystemController();
        RoutingSessionInfo session = system.getRoutingSessionInfo();
        Log.i(TAG, "system controller: released " + system.isReleased() + ", the same again "
                + (system == router.getSystemController()) + ", control hints " + system.getControlHints()
                + ", transfer initiated by self " + system.wasTransferInitiatedBySelf());
        Log.i(TAG, "system session: id the controller's " + session.getId().equals(system.getId()) + ", selected "
                + session.getSelectedRoutes().size() + ", selectable " + session.getSelectableRoutes().size()
                + ", deselectable " + session.getDeselectableRoutes().size() + ", transferable "
                + session.getTransferableRoutes().size() + ", volume handling " + session.getVolumeHandling()
                + ", transfer reason " + session.getTransferReason() + ", control hints " + session.getControlHints());
        Log.i(DEVICE, "system session: id " + session.getId() + ", name " + session.getName() + ", client "
                + session.getClientPackageName());
        List<MediaRoute2Info> selected = system.getSelectedRoutes();
        Log.i(TAG, "system controller routes: selected " + selected.size() + ", selectable "
                + system.getSelectableRoutes().size() + ", deselectable " + system.getDeselectableRoutes().size()
                + ", transferable " + system.getTransferableRoutes().size());
        MediaRoute2Info output = selected.get(0);
        Log.i(TAG, "system route: " + route(output) + ", among the routes " + all.contains(output)
                + ", the session's " + output.getId().equals(session.getSelectedRoutes().get(0)));
        Log.i(DEVICE, "system route: id " + output.getId() + ", name " + output.getName());

        AudioManager audio = getSystemService(AudioManager.class);
        boolean speaker = false;
        for (AudioDeviceInfo device : audio.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
            speaker |= device.getType() == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER;
        }
        int max = audio.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
        int now = audio.getStreamVolume(AudioManager.STREAM_MUSIC);
        Log.i(TAG, "system route against the audio manager: a built-in speaker " + speaker + ", type built-in "
                + "speaker " + (output.getType() == MediaRoute2Info.TYPE_BUILTIN_SPEAKER) + ", volume max equal "
                + (output.getVolumeMax() == max) + ", volume equal " + (output.getVolume() == now));
        Log.i(TAG, "system controller's volume: handling " + system.getVolumeHandling() + ", max "
                + system.getVolumeMax() + ", volume " + system.getVolume() + ", the session's "
                + session.getVolumeMax() + " and " + session.getVolume());
        MediaRouter legacy = getSystemService(MediaRouter.class);
        MediaRouter.RouteInfo legacyRoute = legacy.getDefaultRoute();
        Log.i(TAG, "system route against the legacy router: name equal "
                + legacyRoute.getName(this).toString().contentEquals(output.getName()) + ", volume max equal "
                + (legacyRoute.getVolumeMax() == output.getVolumeMax()));
        system.setVolume(now);
        Log.i(TAG, "system controller's volume set to the same: stream volume unchanged "
                + (audio.getStreamVolume(AudioManager.STREAM_MUSIC) == now));
        // A volume step through the audio manager: the routes and the system controller's route then give the audio
        // manager's volume. Whether the stream moved and how many route updates came go to the device tag: our
        // AudioManager does not set a stream's volume yet.
        int step = now < max ? now + 1 : now - 1;
        int updatesBefore = mRouteUpdates.get();
        audio.setStreamVolume(AudioManager.STREAM_MUSIC, step, 0);
        Thread.sleep(1500);
        int stream = audio.getStreamVolume(AudioManager.STREAM_MUSIC);
        List<MediaRoute2Info> listed = router.getRoutes();
        List<MediaRoute2Info> controllerRoutes = system.getSelectedRoutes();
        Log.i(TAG, "after a volume step: the routes' volume is the audio manager's "
                + (listed.size() == 1 && listed.get(0).getVolume() == stream) + ", the system controller's route's "
                + (controllerRoutes.size() == 1 && controllerRoutes.get(0).getVolume() == stream));
        Log.i(DEVICE, "after a volume step: the stream moved " + (stream == step) + ", route updates "
                + (mRouteUpdates.get() - updatesBefore));
        audio.setStreamVolume(AudioManager.STREAM_MUSIC, now, 0);
        Thread.sleep(1500);

        List<MediaRouter2.RoutingController> list = router.getControllers();
        Log.i(TAG, "controllers: " + list.size() + ", the first the system controller "
                + (!list.isEmpty() && list.get(0).getId().equals(system.getId()))
                + ", by id " + (router.getController(system.getId()) != null) + ", unknown id "
                + router.getController("nobody's controller"));

        MediaRoute2Info nobody = new MediaRoute2Info.Builder("nobody's route", "Nobody's speaker")
                .addFeature(MediaRoute2Info.FEATURE_REMOTE_PLAYBACK).build();
        router.transferTo(nobody);
        Log.i(TAG, "transfer to a route nobody offers: " + (mTransferAnswer.await(2, TimeUnit.SECONDS) ? mTransfer
                : "no answer in 2 s"));
        mTransferAnswer = new CountDownLatch(1);
        mTransfer = "none";
        router.stop();
        Log.i(TAG, "stop: " + (mTransferAnswer.await(2, TimeUnit.SECONDS) ? mTransfer : "no answer in 2 s"));
        mTransferAnswer = new CountDownLatch(1);
        system.release();
        Log.i(TAG, "system controller released: " + system.isReleased() + ", the system controller again "
                + router.getSystemController().isReleased());

        Log.i(TAG, "route listing preference before: " + router.getRouteListingPreference());
        RouteListingPreference listing = new RouteListingPreference.Builder().build();
        router.setRouteListingPreference(listing);
        Log.i(TAG, "route listing preference set: " + listing.equals(router.getRouteListingPreference()));
        router.setRouteListingPreference(null);
        Log.i(TAG, "route listing preference cleared: " + router.getRouteListingPreference());

        MediaRouter2.ScanToken token = router.requestScan(new MediaRouter2.ScanRequest.Builder().build());
        Log.i(TAG, "scan: token " + (token != null));
        router.cancelScanRequest(token);
        try {
            router.cancelScanRequest(token);
            Log.i(TAG, "scan canceled again: returned");
        } catch (RuntimeException e) {
            Log.i(TAG, "scan canceled again: " + e);
        }
        try {
            router.requestScan(new MediaRouter2.ScanRequest.Builder().setScreenOffScan(true).build());
            Log.i(TAG, "screen-off scan: returned");
        } catch (RuntimeException e) {
            Log.i(TAG, "screen-off scan: " + e.getClass().getName() + ": "
                    + String.valueOf(e.getMessage()).replaceAll("[0-9]+", "N"));
        }

        router.unregisterRouteCallback(routes);
        router.unregisterTransferCallback(transfers);
        router.unregisterControllerCallback(controllers);
        try {
            router.unregisterRouteCallback(routes);
            Log.i(TAG, "route callback unregistered again: returned");
        } catch (RuntimeException e) {
            Log.i(TAG, "route callback unregistered again: " + e);
        }
        // A route callback after the last one went: whether the router hears of the system controller again. The
        // wait first lets the main thread hear of the last one's going, as Android's does before the next call here.
        Thread.sleep(1500);
        int controllersBefore = mControllerUpdates.get();
        AtomicInteger again = new AtomicInteger();
        MediaRouter2.RouteCallback second = new MediaRouter2.RouteCallback() {
            @Override
            public void onRoutesUpdated(List<MediaRoute2Info> list) {
                again.incrementAndGet();
            }
        };
        router.registerControllerCallback(main, controllers);
        router.registerRouteCallback(main, second, preference);
        Thread.sleep(1500);
        Log.i(TAG, "a route callback after the last one went: route updates " + again.get() + ", controller updates "
                + (mControllerUpdates.get() - controllersBefore) + ", routes " + router.getRoutes().size());
        // The main thread puts a route callback in the place of the last one: the routes go, then come back.
        AtomicInteger third = new AtomicInteger();
        MediaRouter2.RouteCallback swapped = new MediaRouter2.RouteCallback() {
            @Override
            public void onRoutesUpdated(List<MediaRoute2Info> list) {
                third.incrementAndGet();
            }
        };
        CountDownLatch swap = new CountDownLatch(1);
        main.execute(() -> {
            router.unregisterRouteCallback(second);
            router.registerRouteCallback(main, swapped, preference);
            swap.countDown();
        });
        swap.await(2, TimeUnit.SECONDS);
        Thread.sleep(1500);
        Log.i(TAG, "a route callback the main thread puts in the last one's place: route updates " + third.get()
                + ", routes " + router.getRoutes().size());
        router.unregisterRouteCallback(swapped);
        router.unregisterControllerCallback(controllers);
        Log.i(DEVICE, "route updates in all: " + mRouteUpdates.get() + ", controller updates "
                + mControllerUpdates.get());
    }

    /** getInstance for another app: the system API by reflection, the public one with its listener. */
    private void privileged() {
        try {
            Object other = MediaRouter2.class.getMethod("getInstance", Context.class, String.class)
                    .invoke(null, this, "com.android.settings");
            Log.i(TAG, "system API instance for another app: " + (other != null));
        } catch (InvocationTargetException e) {
            Log.i(TAG, "system API instance for another app: " + e.getCause().getClass().getName() + ": "
                    + String.valueOf(e.getCause().getMessage()).replaceAll("[0-9]+", "N"));
        } catch (ReflectiveOperationException e) {
            Log.i(TAG, "system API instance for another app: " + e);
        }
        try {
            MediaRouter2 other = MediaRouter2.getInstance(this, "com.android.settings", getMainExecutor(), () -> { });
            Log.i(TAG, "instance for another app: " + (other != null));
        } catch (RuntimeException e) {
            Log.i(TAG, "instance for another app: " + e.getClass().getName() + ": "
                    + String.valueOf(e.getMessage()).replaceAll("[0-9]+", "N"));
        }
    }
}
