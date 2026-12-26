/*
 * Ours: android.provider.CloudMediaProvider under AOSP's name, the MediaProvider module's class, which is not fetched,
 * written from its public API in the SDK's android.jar; the optional methods for the picker's search, media sets and
 * capabilities are left out, as no picker calls them here. A cloud media app declares one for Android's photo picker,
 * which binds it with MANAGE_CLOUD_MEDIA_PROVIDERS. Minato's picker binds no cloud provider, so the class is here for
 * the app that declares one to start: its provider is created and attached as any other, and nothing calls it. The
 * entry points that only the picker uses (call, query, openFile, openTypedAssetFile) refuse with
 * UnsupportedOperationException, as do the writes, which Android's refuses too. Android's attachInfo also checks the
 * provider's declaration (exported, the picker's permission); that check is not repeated here.
 */
package android.provider;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.content.pm.ProviderInfo;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.graphics.Point;
import android.net.Uri;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.view.Surface;

import java.io.FileNotFoundException;

public abstract class CloudMediaProvider extends ContentProvider {
    private static final String NOT_BOUND = "Minato's photo picker binds no cloud media provider";

    public CloudMediaProvider() {
    }

    @Override
    public final void attachInfo(Context context, ProviderInfo info) {
        super.attachInfo(context, info);
    }

    /** The media collection's identity and its last sync generation, which the picker reads to sync. */
    public abstract Bundle onGetMediaCollectionInfo(Bundle extras);

    public abstract Cursor onQueryMedia(Bundle extras);

    public abstract Cursor onQueryDeletedMedia(Bundle extras);

    /** Optional: a provider without albums keeps this default. */
    public Cursor onQueryAlbums(Bundle extras) {
        throw new UnsupportedOperationException("queryAlbums not supported");
    }

    public abstract AssetFileDescriptor onOpenPreview(String mediaId, Point size, Bundle extras,
            CancellationSignal signal) throws FileNotFoundException;

    public abstract ParcelFileDescriptor onOpenMedia(String mediaId, Bundle extras, CancellationSignal signal)
            throws FileNotFoundException;

    /** Optional: a provider without previews of video keeps this default. */
    public CloudMediaSurfaceController onCreateCloudMediaSurfaceController(Bundle config,
            CloudMediaSurfaceStateChangedCallback callback) {
        return null;
    }

    @Override
    public final Bundle call(String method, String arg, Bundle extras) {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final Uri canonicalize(Uri uri) {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs,
            String sortOrder) {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs,
            String sortOrder, CancellationSignal signal) {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final Cursor query(Uri uri, String[] projection, Bundle queryArgs, CancellationSignal signal) {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final String getType(Uri uri) {
        throw new UnsupportedOperationException("getType not supported");
    }

    @Override
    public final ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final ParcelFileDescriptor openFile(Uri uri, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final AssetFileDescriptor openTypedAssetFile(Uri uri, String mimeTypeFilter, Bundle opts)
            throws FileNotFoundException {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final AssetFileDescriptor openTypedAssetFile(Uri uri, String mimeTypeFilter, Bundle opts,
            CancellationSignal signal) throws FileNotFoundException {
        throw new UnsupportedOperationException(NOT_BOUND);
    }

    @Override
    public final Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException("Insert not supported");
    }

    @Override
    public final int delete(Uri uri, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("Delete not supported");
    }

    @Override
    public final int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("Update not supported");
    }

    /** What a provider hands the picker to play a video preview on the picker's surfaces. */
    public abstract static class CloudMediaSurfaceController {
        public CloudMediaSurfaceController() {
        }

        public abstract void onPlayerCreate();

        public abstract void onPlayerRelease();

        public abstract void onSurfaceCreated(int surfaceId, Surface surface, String mediaId);

        public abstract void onSurfaceChanged(int surfaceId, int format, int width, int height);

        public abstract void onSurfaceDestroyed(int surfaceId);

        public abstract void onMediaPlay(int surfaceId);

        public abstract void onMediaPause(int surfaceId);

        public abstract void onMediaSeekTo(int surfaceId, long timestampMillis);

        public abstract void onConfigChange(Bundle config);

        public abstract void onDestroy();
    }

    /** The picker's end of a preview: a provider reports its playback here; with no picker nobody listens. */
    public static final class CloudMediaSurfaceStateChangedCallback {
        public static final int PLAYBACK_STATE_BUFFERING = 1;
        public static final int PLAYBACK_STATE_READY = 2;
        public static final int PLAYBACK_STATE_STARTED = 3;
        public static final int PLAYBACK_STATE_PAUSED = 4;
        public static final int PLAYBACK_STATE_COMPLETED = 5;
        public static final int PLAYBACK_STATE_ERROR_RETRIABLE_FAILURE = 6;
        public static final int PLAYBACK_STATE_ERROR_PERMANENT_FAILURE = 7;
        public static final int PLAYBACK_STATE_MEDIA_SIZE_CHANGED = 8;

        CloudMediaSurfaceStateChangedCallback() {
        }

        public void setPlaybackState(int surfaceId, int playbackState, Bundle playbackStateInfo) {
        }
    }
}
