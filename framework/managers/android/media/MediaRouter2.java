// The written part of MediaRouter2, the media transfer router that androidx.mediarouter's MediaRoute2Provider and
// Media3's suitable output checker ask: one router per process, whose only route is the system route, the phone's own
// output: AudioManager's built-in speaker and the legacy MediaRouter's default route, with the volume AudioManager
// gives [verified: media-router2-test on apk-runner-35]. No route provider runs here, so no other route appears, a
// transfer to any other route fails, the system session is the only controller and casting is not offered. The
// instances that control another app's routing need MEDIA_CONTENT_CONTROL or MEDIA_ROUTING_CONTROL, signature
// permissions that no app holds here: they throw the SecurityException Android's media router service throws.
// The routes and the controller's routes read AudioManager whenever they are asked. A volume change sends no
// onRoutesChanged or onRoutesUpdated here, where Android's service sends them [verified: media-router2-test, on
// apk-runner-35 the step brings one onRoutesUpdated]: nothing tells this router of a change, and our AudioManager does
// not set a stream's volume yet.
import android.content.Context;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.TextUtils;
import android.util.Log;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Consumer;

class MediaRouter2 {
    private static final String TAG = "MR2";
    private static final Object sRouterLock = new Object();
    private static MediaRouter2 sInstance;

    /** The system route provider's id and its route's and session's, as Android 15 names them. */
    private static final String SYSTEM_PROVIDER_ID = "com.android.server.media/.SystemMediaRoute2Provider";
    private static final String SYSTEM_SESSION_ID = "SYSTEM_SESSION";

    private final Context mContext;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Object mLock = new Object();
    private final RoutingController mSystemController;
    private final CopyOnWriteArrayList<RouteCallbackRecord> mRouteCallbackRecords = new CopyOnWriteArrayList<>();
    private final CopyOnWriteArrayList<TransferCallbackRecord> mTransferCallbackRecords =
            new CopyOnWriteArrayList<>();
    private final CopyOnWriteArrayList<ControllerCallbackRecord> mControllerCallbackRecords =
            new CopyOnWriteArrayList<>();
    private final CopyOnWriteArrayList<ListingCallbackRecord> mListingCallbackRecords = new CopyOnWriteArrayList<>();
    private final Map<String, MediaRoute2Info> mPreviousFilteredRoutes = new HashMap<>();
    private final Map<Integer, ScanRequest> mScanRequests = new HashMap<>();
    private final AtomicInteger mNextScanId = new AtomicInteger(1);
    private volatile RouteDiscoveryPreference mDiscoveryPreference = RouteDiscoveryPreference.EMPTY;
    private RouteListingPreference mRouteListingPreference;
    private boolean mRegistered;
    private volatile OnGetControllerHintsListener mOnGetControllerHintsListener;

    private MediaRouter2(Context context) {
        mContext = context;
        mSystemController = new RoutingController(new RoutingSessionInfo.Builder(SYSTEM_SESSION_ID,
                context.getPackageName()).setProviderId(SYSTEM_PROVIDER_ID).setSystemSession(true)
                .addSelectedRoute(MediaRoute2Info.ROUTE_ID_DEFAULT).build());
    }

    public static MediaRouter2 getInstance(Context context) {
        Objects.requireNonNull(context, "context must not be null");
        synchronized (sRouterLock) {
            if (sInstance == null) {
                Context application = context.getApplicationContext();
                sInstance = new MediaRouter2(application != null ? application : context);
            }
            return sInstance;
        }
    }

    /**
     * @hide The system API's instance for another app's routing: as Android 15 answers an app without
     * MEDIA_CONTENT_CONTROL or MEDIA_ROUTING_CONTROL, null for an empty package name, else the service's exception.
     */
    public static MediaRouter2 getInstance(Context context, String clientPackageName) {
        try {
            return proxyInstance(context, clientPackageName);
        } catch (IllegalArgumentException e) {
            Log.e(TAG, "Package " + clientPackageName + " not found. Ignoring.");
            return null;
        }
    }

    public static MediaRouter2 getInstance(Context context, String clientPackageName, Executor executor,
            Runnable onInstanceInvalidatedListener) {
        Objects.requireNonNull(executor, "Executor must not be null");
        Objects.requireNonNull(onInstanceInvalidatedListener, "onInstanceInvalidatedListener must not be null.");
        return proxyInstance(context, clientPackageName);
    }

    /** AOSP's checks, then the media router service's answer to a caller that holds neither permission. */
    private static MediaRouter2 proxyInstance(Context context, String clientPackageName) {
        Objects.requireNonNull(context, "context must not be null");
        if (TextUtils.isEmpty(clientPackageName)) {
            throw new IllegalArgumentException("clientPackageName must not be null or empty");
        }
        throw new SecurityException("Must hold MEDIA_CONTENT_CONTROL or MEDIA_ROUTING_CONTROL permissions.");
    }

    /** The phone's own output, read from AudioManager each time, so that no second volume is kept. */
    private MediaRoute2Info systemRoute() {
        AudioManager audio = mContext.getSystemService(AudioManager.class);
        return new MediaRoute2Info.Builder(MediaRoute2Info.ROUTE_ID_DEFAULT, MediaRouter.SYSTEM_ROUTE_NAME)
                .setProviderId(SYSTEM_PROVIDER_ID).setSystemRoute(true)
                .setType(MediaRoute2Info.TYPE_BUILTIN_SPEAKER)
                .addFeature(MediaRoute2Info.FEATURE_LIVE_AUDIO).addFeature(MediaRoute2Info.FEATURE_LOCAL_PLAYBACK)
                .setConnectionState(MediaRoute2Info.CONNECTION_STATE_CONNECTED)
                .setVolumeHandling(audio.isVolumeFixed() ? MediaRoute2Info.PLAYBACK_VOLUME_FIXED
                        : MediaRoute2Info.PLAYBACK_VOLUME_VARIABLE)
                .setVolume(audio.getStreamVolume(AudioManager.STREAM_MUSIC))
                .setVolumeMax(audio.getStreamMaxVolume(AudioManager.STREAM_MUSIC)).build();
    }

    private List<MediaRoute2Info> routesWithIds(List<String> ids) {
        MediaRoute2Info route = systemRoute();
        List<MediaRoute2Info> routes = new ArrayList<>();
        for (String id : ids) {
            if (id.equals(route.getId())) routes.add(route);
        }
        return routes;
    }

    public void registerRouteCallback(Executor executor, RouteCallback routeCallback,
            RouteDiscoveryPreference preference) {
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(routeCallback, "callback must not be null");
        Objects.requireNonNull(preference, "preference must not be null");
        RouteCallbackRecord record = new RouteCallbackRecord(executor, routeCallback, preference);
        mRouteCallbackRecords.remove(record);
        mRouteCallbackRecords.addIfAbsent(record);
        synchronized (mLock) {
            registerIfNeededLocked();
            updateDiscoveryPreferenceLocked();
        }
    }

    public void unregisterRouteCallback(RouteCallback routeCallback) {
        Objects.requireNonNull(routeCallback, "callback must not be null");
        if (!mRouteCallbackRecords.remove(new RouteCallbackRecord(null, routeCallback, null))) {
            Log.w(TAG, "unregisterRouteCallback: Ignoring unknown callback");
            return;
        }
        synchronized (mLock) {
            updateDiscoveryPreferenceLocked();
            unregisterIfNeededLocked(false);
        }
    }

    /**
     * As the media router service answers a router's first registration: it sends the routes and the system session,
     * which differs from the one the router started with, so that the controller callbacks hear of the system
     * controller once.
     */
    private void registerIfNeededLocked() {
        if (mRegistered) return;
        mRegistered = true;
        mHandler.post(() -> notifyControllerUpdated(mSystemController));
    }

    /**
     * AOSP's: the router leaves the service once no route callback and no scan keeps it (a scan stopping counts as
     * none), so that a later registration hears of the system controller again [verified: media-router2-test].
     */
    private void unregisterIfNeededLocked(boolean scanStopping) {
        if (mRegistered && mRouteCallbackRecords.isEmpty() && (mScanRequests.isEmpty() || scanStopping)) {
            mRegistered = false;
        }
    }

    /**
     * AOSP's: the preferences of every route callback together, and the routes they let through, taken now and handed
     * to the main thread, as AOSP's updateFilteredRoutesLocked hands them, so that a callback put in the place of the
     * last one hears the routes go and come back [verified: media-router2-test].
     */
    private void updateDiscoveryPreferenceLocked() {
        List<RouteDiscoveryPreference> preferences = new ArrayList<>();
        for (RouteCallbackRecord record : mRouteCallbackRecords) {
            preferences.add(record.mPreference);
        }
        RouteDiscoveryPreference preference = new RouteDiscoveryPreference.Builder(preferences).build();
        if (Objects.equals(mDiscoveryPreference, preference)) return;
        mDiscoveryPreference = preference;
        List<MediaRoute2Info> routes = filteredRoutes();
        mHandler.post(() -> dispatchFilteredRoutesUpdated(routes));
    }

    /**
     * The routes the callbacks' joined preference lets through, the system route built when asked, so that its
     * volume is AudioManager's now, as the system controller's routes are.
     */
    private List<MediaRoute2Info> filteredRoutes() {
        MediaRoute2Info route = systemRoute();
        return passes(route, mDiscoveryPreference) ? Collections.singletonList(route) : Collections.emptyList();
    }

    private static boolean passes(MediaRoute2Info route, RouteDiscoveryPreference preference) {
        if (!route.hasAnyFeatures(preference.getPreferredFeatures())) return false;
        return preference.getAllowedPackages().isEmpty()
                || (route.getPackageName() != null && preference.getAllowedPackages().contains(route.getPackageName()));
    }

    private List<MediaRoute2Info> filtered(List<MediaRoute2Info> routes, RouteDiscoveryPreference preference) {
        List<MediaRoute2Info> result = new ArrayList<>();
        for (MediaRoute2Info route : routes) {
            if (passes(route, preference)) result.add(route);
        }
        return result;
    }

    /** AOSP's, on the main thread: the added, removed and changed routes since the last call, then all of them. */
    private void dispatchFilteredRoutesUpdated(List<MediaRoute2Info> routes) {
        List<MediaRoute2Info> added = new ArrayList<>();
        List<MediaRoute2Info> removed = new ArrayList<>();
        List<MediaRoute2Info> changed = new ArrayList<>();
        List<String> ids = new ArrayList<>();
        for (MediaRoute2Info route : routes) {
            ids.add(route.getId());
            MediaRoute2Info previous = mPreviousFilteredRoutes.get(route.getId());
            if (previous == null) {
                added.add(route);
            } else if (!previous.equals(route)) {
                changed.add(route);
            }
        }
        for (MediaRoute2Info previous : new ArrayList<>(mPreviousFilteredRoutes.values())) {
            if (!ids.contains(previous.getId())) removed.add(previous);
        }
        for (MediaRoute2Info route : removed) mPreviousFilteredRoutes.remove(route.getId());
        for (MediaRoute2Info route : added) mPreviousFilteredRoutes.put(route.getId(), route);
        for (MediaRoute2Info route : changed) mPreviousFilteredRoutes.put(route.getId(), route);
        for (RouteCallbackRecord record : mRouteCallbackRecords) {
            List<MediaRoute2Info> addedHere = filtered(added, record.mPreference);
            List<MediaRoute2Info> removedHere = filtered(removed, record.mPreference);
            List<MediaRoute2Info> changedHere = filtered(changed, record.mPreference);
            if (!addedHere.isEmpty()) record.mExecutor.execute(() -> record.mRouteCallback.onRoutesAdded(addedHere));
            if (!removedHere.isEmpty()) {
                record.mExecutor.execute(() -> record.mRouteCallback.onRoutesRemoved(removedHere));
            }
            if (!changedHere.isEmpty()) {
                record.mExecutor.execute(() -> record.mRouteCallback.onRoutesChanged(changedHere));
            }
        }
        if (added.isEmpty() && removed.isEmpty() && changed.isEmpty()) return;
        for (RouteCallbackRecord record : mRouteCallbackRecords) {
            List<MediaRoute2Info> here = filtered(routes, record.mPreference);
            record.mExecutor.execute(() -> record.mRouteCallback.onRoutesUpdated(here));
        }
    }

    public void registerRouteListingPreferenceUpdatedCallback(Executor executor,
            Consumer<RouteListingPreference> routeListingPreferenceCallback) {
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(routeListingPreferenceCallback, "callback must not be null");
        ListingCallbackRecord record = new ListingCallbackRecord(executor, routeListingPreferenceCallback);
        mListingCallbackRecords.remove(record);
        mListingCallbackRecords.add(record);
    }

    public void unregisterRouteListingPreferenceUpdatedCallback(Consumer<RouteListingPreference> callback) {
        Objects.requireNonNull(callback, "callback must not be null");
        if (!mListingCallbackRecords.remove(new ListingCallbackRecord(null, callback))) {
            Log.w(TAG, "unregisterRouteListingPreferenceUpdatedCallback: Ignoring an unknown callback");
        }
    }

    /** The app's preference is kept and its listeners are told; no output switcher reads it here. */
    public void setRouteListingPreference(RouteListingPreference routeListingPreference) {
        synchronized (mLock) {
            if (Objects.equals(mRouteListingPreference, routeListingPreference)) return;
            mRouteListingPreference = routeListingPreference;
            registerIfNeededLocked();
        }
        for (ListingCallbackRecord record : mListingCallbackRecords) {
            record.mExecutor.execute(() -> record.mCallback.accept(routeListingPreference));
        }
    }

    public RouteListingPreference getRouteListingPreference() {
        synchronized (mLock) {
            return mRouteListingPreference;
        }
    }

    /** No output switcher is shown: the phone's own output is the only one there is. */
    public boolean showSystemOutputSwitcher() {
        return false;
    }

    public List<MediaRoute2Info> getRoutes() {
        return filteredRoutes();
    }

    public void registerTransferCallback(Executor executor, TransferCallback callback) {
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(callback, "callback must not be null");
        if (!mTransferCallbackRecords.addIfAbsent(new TransferCallbackRecord(executor, callback))) {
            Log.w(TAG, "registerTransferCallback: Ignoring the same callback");
        }
    }

    public void unregisterTransferCallback(TransferCallback callback) {
        Objects.requireNonNull(callback, "callback must not be null");
        if (!mTransferCallbackRecords.remove(new TransferCallbackRecord(null, callback))) {
            Log.w(TAG, "unregisterTransferCallback: Ignoring an unknown callback");
        }
    }

    public void registerControllerCallback(Executor executor, ControllerCallback callback) {
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(callback, "callback must not be null");
        if (!mControllerCallbackRecords.addIfAbsent(new ControllerCallbackRecord(executor, callback))) {
            Log.w(TAG, "registerControllerCallback: Ignoring the same callback");
        }
    }

    public void unregisterControllerCallback(ControllerCallback callback) {
        Objects.requireNonNull(callback, "callback must not be null");
        if (!mControllerCallbackRecords.remove(new ControllerCallbackRecord(null, callback))) {
            Log.w(TAG, "unregisterControllerCallback: Ignoring an unknown callback");
        }
    }

    public void setOnGetControllerHintsListener(OnGetControllerHintsListener listener) {
        mOnGetControllerHintsListener = listener;
    }

    /**
     * AOSP's local router: a route no provider offers fails; the system route is already the system session's, so
     * choosing it again changes nothing.
     */
    public void transferTo(MediaRoute2Info route) {
        Log.v(TAG, "Transferring to route: " + route);
        if (!route.getId().equals(systemRoute().getId())) {
            for (TransferCallbackRecord record : mTransferCallbackRecords) {
                record.mExecutor.execute(() -> record.mTransferCallback.onTransferFailure(route));
            }
        }
    }

    /** The current controller is the system controller, whose release changes nothing. */
    public void stop() {
        mSystemController.release();
    }

    /** A proxy router's (another app's routing); this one is the app's own, as on Android. */
    public void setRouteVolume(MediaRoute2Info route, int volume) {
        Objects.requireNonNull(route, "route must not be null");
        throw new UnsupportedOperationException("setRouteVolume is only supported by proxy routers. See javadoc.");
    }

    public RoutingController getSystemController() {
        return mSystemController;
    }

    public RoutingController getController(String id) {
        Objects.requireNonNull(id, "id must not be null");
        return id.equals(mSystemController.getId()) ? mSystemController : null;
    }

    public List<RoutingController> getControllers() {
        List<RoutingController> controllers = new ArrayList<>();
        controllers.add(mSystemController);
        return controllers;
    }

    /** AOSP's counts: a screen-off scan needs MEDIA_ROUTING_CONTROL, which the service checks first. */
    public ScanToken requestScan(ScanRequest scanRequest) {
        Objects.requireNonNull(scanRequest, "scanRequest must not be null.");
        if (scanRequest.isScreenOffScan()) {
            throw new SecurityException("Screen off scan requires MEDIA_ROUTING_CONTROL");
        }
        ScanToken token = new ScanToken(mNextScanId.getAndIncrement());
        synchronized (mLock) {
            registerIfNeededLocked();
            mScanRequests.put(token.mId, scanRequest);
        }
        return token;
    }

    public void cancelScanRequest(ScanToken token) {
        Objects.requireNonNull(token, "token must not be null");
        synchronized (mLock) {
            if (mScanRequests.remove(token.mId) == null) {
                throw new IllegalArgumentException("The token does not match any active scan request");
            }
            if (mScanRequests.isEmpty()) unregisterIfNeededLocked(true);
        }
    }

    private void notifyControllerUpdated(RoutingController controller) {
        for (ControllerCallbackRecord record : mControllerCallbackRecords) {
            record.mExecutor.execute(() -> record.mCallback.onControllerUpdated(controller));
        }
    }

    public abstract static class RouteCallback {
        public RouteCallback() {
        }

        @Deprecated
        public void onRoutesAdded(List<MediaRoute2Info> routes) {
        }

        @Deprecated
        public void onRoutesRemoved(List<MediaRoute2Info> routes) {
        }

        @Deprecated
        public void onRoutesChanged(List<MediaRoute2Info> routes) {
        }

        public void onRoutesUpdated(List<MediaRoute2Info> routes) {
        }
    }

    public abstract static class TransferCallback {
        public TransferCallback() {
        }

        public void onTransfer(RoutingController oldController, RoutingController newController) {
        }

        public void onTransferFailure(MediaRoute2Info requestedRoute) {
        }

        public void onStop(RoutingController controller) {
        }
    }

    public abstract static class ControllerCallback {
        public ControllerCallback() {
        }

        public void onControllerUpdated(RoutingController controller) {
        }
    }

    /** The system session's controller: never released, its volume fixed, as Android's system session is. */
    public class RoutingController {
        private final RoutingSessionInfo mSessionInfo;

        /** @hide */
        RoutingController(RoutingSessionInfo sessionInfo) {
            mSessionInfo = sessionInfo;
        }

        public String getId() {
            return mSessionInfo.getId();
        }

        public Bundle getControlHints() {
            return mSessionInfo.getControlHints();
        }

        public List<MediaRoute2Info> getSelectedRoutes() {
            return routesWithIds(mSessionInfo.getSelectedRoutes());
        }

        public List<MediaRoute2Info> getSelectableRoutes() {
            return routesWithIds(mSessionInfo.getSelectableRoutes());
        }

        public List<MediaRoute2Info> getDeselectableRoutes() {
            return routesWithIds(mSessionInfo.getDeselectableRoutes());
        }

        public List<MediaRoute2Info> getTransferableRoutes() {
            return routesWithIds(mSessionInfo.getTransferableRoutes());
        }

        /** No transfer has happened: the system session was never moved. */
        public boolean wasTransferInitiatedBySelf() {
            return false;
        }

        public RoutingSessionInfo getRoutingSessionInfo() {
            return mSessionInfo;
        }

        public int getVolumeHandling() {
            return mSessionInfo.getVolumeHandling();
        }

        public int getVolumeMax() {
            return mSessionInfo.getVolumeMax();
        }

        public int getVolume() {
            return mSessionInfo.getVolume();
        }

        public boolean isReleased() {
            return false;
        }

        /** AOSP's checks; the system session has no other route to select. */
        public void selectRoute(MediaRoute2Info route) {
            Objects.requireNonNull(route, "route must not be null");
            if (getSelectedRoutes().contains(route)) {
                Log.w(TAG, "Ignoring selecting a route that is already selected. route=" + route);
                return;
            }
            Log.w(TAG, "Ignoring selecting a non-selectable route=" + route);
        }

        public void deselectRoute(MediaRoute2Info route) {
            Objects.requireNonNull(route, "route must not be null");
            if (!getSelectedRoutes().contains(route)) {
                Log.w(TAG, "Ignoring deselecting a route that is not selected. route=" + route);
                return;
            }
            Log.w(TAG, "Ignoring deselecting a non-deselectable route=" + route);
        }

        public void setVolume(int volume) {
            Log.w(TAG, "setVolume: The routing session has fixed volume. Ignoring.");
        }

        /** The system controller is never released. */
        public void release() {
        }
    }

    public static final class ScanRequest {
        private final boolean mIsScreenOffScan;

        /** @hide */
        ScanRequest(boolean isScreenOffScan) {
            mIsScreenOffScan = isScreenOffScan;
        }

        public boolean isScreenOffScan() {
            return mIsScreenOffScan;
        }

        public static final class Builder {
            private boolean mIsScreenOffScan;

            public Builder() {
            }

            public Builder setScreenOffScan(boolean isScreenOffScan) {
                mIsScreenOffScan = isScreenOffScan;
                return this;
            }

            public ScanRequest build() {
                return new ScanRequest(mIsScreenOffScan);
            }
        }
    }

    public static final class ScanToken {
        private final int mId;

        /** @hide */
        ScanToken(int id) {
            mId = id;
        }
    }

    private static final class RouteCallbackRecord {
        final Executor mExecutor;
        final RouteCallback mRouteCallback;
        final RouteDiscoveryPreference mPreference;

        RouteCallbackRecord(Executor executor, RouteCallback routeCallback, RouteDiscoveryPreference preference) {
            mExecutor = executor;
            mRouteCallback = routeCallback;
            mPreference = preference;
        }

        @Override
        public boolean equals(Object other) {
            return other instanceof RouteCallbackRecord
                    && ((RouteCallbackRecord) other).mRouteCallback == mRouteCallback;
        }

        @Override
        public int hashCode() {
            return mRouteCallback.hashCode();
        }
    }

    private static final class TransferCallbackRecord {
        final Executor mExecutor;
        final TransferCallback mTransferCallback;

        TransferCallbackRecord(Executor executor, TransferCallback transferCallback) {
            mExecutor = executor;
            mTransferCallback = transferCallback;
        }

        @Override
        public boolean equals(Object other) {
            return other instanceof TransferCallbackRecord
                    && ((TransferCallbackRecord) other).mTransferCallback == mTransferCallback;
        }

        @Override
        public int hashCode() {
            return mTransferCallback.hashCode();
        }
    }

    private static final class ControllerCallbackRecord {
        final Executor mExecutor;
        final ControllerCallback mCallback;

        ControllerCallbackRecord(Executor executor, ControllerCallback callback) {
            mExecutor = executor;
            mCallback = callback;
        }

        @Override
        public boolean equals(Object other) {
            return other instanceof ControllerCallbackRecord
                    && ((ControllerCallbackRecord) other).mCallback == mCallback;
        }

        @Override
        public int hashCode() {
            return mCallback.hashCode();
        }
    }

    private static final class ListingCallbackRecord {
        final Executor mExecutor;
        final Consumer<RouteListingPreference> mCallback;

        ListingCallbackRecord(Executor executor, Consumer<RouteListingPreference> callback) {
            mExecutor = executor;
            mCallback = callback;
        }

        @Override
        public boolean equals(Object other) {
            return other instanceof ListingCallbackRecord && ((ListingCallbackRecord) other).mCallback == mCallback;
        }

        @Override
        public int hashCode() {
            return mCallback.hashCode();
        }
    }
}
