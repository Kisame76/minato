package io.github.kisame76.minato.test.tabactivity;

import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.graphics.Point;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.provider.CloudMediaProvider;

import java.io.FileNotFoundException;

/**
 * A cloud media provider declared as Android asks: the app's start installs it before the Application's onCreate,
 * and only the system's photo picker would query it, which never happens here.
 */
public class PhotosProvider extends CloudMediaProvider {
    @Override
    public boolean onCreate() {
        TabsApplication.log("PhotosProvider onCreate, context " + (getContext() != null));
        return true;
    }

    @Override
    public Cursor onQueryMedia(Bundle extras) {
        TabsApplication.log("PhotosProvider onQueryMedia");
        return null;
    }

    @Override
    public Cursor onQueryDeletedMedia(Bundle extras) {
        TabsApplication.log("PhotosProvider onQueryDeletedMedia");
        return null;
    }

    @Override
    public Bundle onGetMediaCollectionInfo(Bundle extras) {
        TabsApplication.log("PhotosProvider onGetMediaCollectionInfo");
        return new Bundle();
    }

    @Override
    public AssetFileDescriptor onOpenPreview(String mediaId, Point size, Bundle extras, CancellationSignal signal)
            throws FileNotFoundException {
        throw new FileNotFoundException(mediaId);
    }

    @Override
    public ParcelFileDescriptor onOpenMedia(String mediaId, Bundle extras, CancellationSignal signal)
            throws FileNotFoundException {
        throw new FileNotFoundException(mediaId);
    }
}
