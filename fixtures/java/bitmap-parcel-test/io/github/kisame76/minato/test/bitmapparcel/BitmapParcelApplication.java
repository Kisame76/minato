package io.github.kisame76.minato.test.bitmapparcel;

import android.app.Application;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.graphics.Bitmap;
import android.graphics.ColorSpace;
import android.graphics.Gainmap;
import android.graphics.Rect;
import android.graphics.Region;
import android.os.Bundle;
import android.os.Parcel;
import android.util.Log;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

/**
 * The test of Bitmap, Gainmap and Region in a Parcel, as Intents, Bundles, notifications, the package installer and
 * image libraries parcel them. Round trips of a small bitmap (its pixels in the parcel) and a large one (above 12 KiB:
 * a shared memory region the parcel carries as a file descriptor), mutable and immutable, of every config, with a
 * density, a color space and a gain map; a recycled bitmap; a Bundle and an Intent with a bitmap; marshall of both
 * sizes; a package installer session's app icon; a Region. Then parcels cut short or with a lying field, which must
 * fail as Android fails, without reading or allocating past what the parcel holds. Every part catches what it throws
 * and logs the exception's class, so a part that fails shows as a line and the next part still runs. The lines under
 * the tag bitmap-parcel-test hold on every Android device; an exception's message goes to bitmap-parcel-test-device,
 * which is only shown. Ends with "done".
 */
public class BitmapParcelApplication extends Application {
    static final String TAG = "bitmap-parcel-test";
    /** The app's configuration density, which a new bitmap takes (ConfigurationController.updateDefaultDensity). */
    static int appDensity;

    /** An image of `width` x `height` whose every pixel differs from its neighbours. */
    static Bitmap image(int width, int height, Bitmap.Config config) {
        Bitmap image = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                image.setPixel(x, y, 0xFF000000 | (x * 16 % 256) << 16 | (y * 16 % 256) << 8 | (x + y) * 8 % 256);
            }
        }
        return config == Bitmap.Config.ARGB_8888 ? image : image.copy(config, true);
    }

    static int[] pixels(Bitmap bitmap) {
        Bitmap readable = bitmap.getConfig() == Bitmap.Config.HARDWARE
                ? bitmap.copy(Bitmap.Config.ARGB_8888, false) : bitmap;
        int[] pixels = new int[readable.getWidth() * readable.getHeight()];
        readable.getPixels(pixels, 0, readable.getWidth(), 0, 0, readable.getWidth(), readable.getHeight());
        return pixels;
    }

    static String describe(Bitmap bitmap) {
        ColorSpace space = bitmap.getColorSpace();
        return bitmap.getConfig() + " " + bitmap.getWidth() + "x" + bitmap.getHeight() + ", mutable "
                + bitmap.isMutable() + ", density " + density(bitmap) + ", color space "
                + (space == null ? "none" : space.getName()) + ", gainmap " + bitmap.hasGainmap();
    }

    /**
     * The app's density by name (a new bitmap's), so that a bitmap that keeps it reads the same on every device; any
     * other density as its number.
     */
    static String density(Bitmap bitmap) {
        int density = bitmap.getDensity();
        return density == appDensity ? "the app's" : String.valueOf(density);
    }

    /** Writes `bitmap` to a parcel and reads it back, as Parcel.writeParcelable and readParcelable do. */
    static Bitmap roundTrip(String name, Bitmap bitmap) {
        Parcel parcel = Parcel.obtain();
        try {
            parcel.writeParcelable(bitmap, 0);
            boolean descriptors = parcel.hasFileDescriptors();
            parcel.setDataPosition(0);
            Bitmap read = parcel.readParcelable(Bitmap.class.getClassLoader(), Bitmap.class);
            // asShared gives the bitmap itself only when it is immutable and in shared memory already.
            String shared = read.isMutable() ? "no" : String.valueOf(read.asShared() == read);
            Log.i(TAG, name + ": " + describe(read) + ", descriptors " + descriptors + ", shared memory " + shared
                    + ", pixels same " + Arrays.equals(pixels(bitmap), pixels(read)));
            return read;
        } finally {
            parcel.recycle();
        }
    }

    private static void largeMutable() {
        Bitmap original = image(128, 128, Bitmap.Config.ARGB_8888);
        Bitmap read = roundTrip("large mutable", original);
        read.setPixel(0, 0, 0xFFFFFFFF);
        Log.i(TAG, "large mutable: the read copy is its own: original " + String.format("%08X",
                original.getPixel(0, 0)) + ", copy " + String.format("%08X", read.getPixel(0, 0)));
    }

    private static void colorSpaceAndDensity() {
        Bitmap bitmap = Bitmap.createBitmap(8, 8, Bitmap.Config.ARGB_8888, true,
                ColorSpace.get(ColorSpace.Named.DISPLAY_P3));
        bitmap.eraseColor(0xFF336699);
        bitmap.setDensity(320);
        roundTrip("Display P3 at density 320", bitmap);
    }

    private static void gainmap() {
        Bitmap contents = Bitmap.createBitmap(4, 4, Bitmap.Config.ARGB_8888);
        contents.eraseColor(0xFF808080);
        Gainmap gainmap = new Gainmap(contents);
        gainmap.setRatioMax(4f, 4f, 4f);
        gainmap.setDisplayRatioForFullHdr(4f);
        Bitmap base = image(8, 8, Bitmap.Config.ARGB_8888);
        base.setGainmap(gainmap);
        Bitmap read = roundTrip("gainmap", base);
        Gainmap got = read.getGainmap();
        Log.i(TAG, "gainmap: ratio max " + got.getRatioMax()[0] + ", display ratio " + got.getDisplayRatioForFullHdr()
                + ", contents " + got.getGainmapContents().getWidth() + "x" + got.getGainmapContents().getHeight()
                + ", contents same " + Arrays.equals(pixels(contents), pixels(got.getGainmapContents())));
    }

    private static void recycled() {
        Bitmap bitmap = image(8, 8, Bitmap.Config.ARGB_8888);
        bitmap.recycle();
        Parcel parcel = Parcel.obtain();
        try {
            bitmap.writeToParcel(parcel, 0);
            Log.i(TAG, "recycled: written");
        } finally {
            parcel.recycle();
        }
    }

    private static void bundle() {
        Bitmap image = image(128, 128, Bitmap.Config.ARGB_8888);
        Bundle bundle = new Bundle();
        bundle.putInt("count", 7);
        bundle.putParcelable("image", image);
        bundle.putString("name", "after");
        Parcel parcel = Parcel.obtain();
        try {
            parcel.writeBundle(bundle);
            parcel.setDataPosition(0);
            Bundle read = parcel.readBundle(Bitmap.class.getClassLoader());
            Bitmap got = read.getParcelable("image", Bitmap.class);
            Log.i(TAG, "Bundle: count " + read.getInt("count") + ", name " + read.getString("name") + ", image "
                    + got.getWidth() + "x" + got.getHeight() + ", pixels same "
                    + Arrays.equals(pixels(image), pixels(got)));
        } finally {
            parcel.recycle();
        }
    }

    private static void intent() {
        Bitmap image = image(16, 16, Bitmap.Config.ARGB_8888);
        Intent intent = new Intent("io.github.kisame76.minato.test.bitmapparcel.SHOW")
                .putExtra("before", 1).putExtra("image", image).putExtra("after", "kept");
        Parcel parcel = Parcel.obtain();
        try {
            intent.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            Intent read = Intent.CREATOR.createFromParcel(parcel);
            read.setExtrasClassLoader(Bitmap.class.getClassLoader());
            Bitmap got = read.getParcelableExtra("image", Bitmap.class);
            Log.i(TAG, "Intent: before " + read.getIntExtra("before", 0) + ", after " + read.getStringExtra("after")
                    + ", image pixels same " + Arrays.equals(pixels(image), pixels(got)));
        } finally {
            parcel.recycle();
        }
    }

    /** marshall gives a parcel's bytes, which a parcel with a file descriptor has none of. */
    private static void marshall(String name, Bitmap bitmap) {
        Parcel parcel = Parcel.obtain();
        Parcel again = Parcel.obtain();
        try {
            bitmap.writeToParcel(parcel, 0);
            byte[] bytes = parcel.marshall();
            again.unmarshall(bytes, 0, bytes.length);
            again.setDataPosition(0);
            Bitmap read = Bitmap.CREATOR.createFromParcel(again);
            Log.i(TAG, name + ": " + read.getWidth() + "x" + read.getHeight() + ", pixels same "
                    + Arrays.equals(pixels(bitmap), pixels(read)));
        } finally {
            parcel.recycle();
            again.recycle();
        }
    }

    private void appIcon() throws Exception {
        PackageInstaller installer = getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams params =
                new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        Bitmap icon = image(64, 64, Bitmap.Config.ARGB_8888);
        params.setAppIcon(icon);
        params.setAppLabel("Icon");
        int id = installer.createSession(params);
        try {
            PackageInstaller.SessionInfo info = installer.getSessionInfo(id);
            Bitmap got = info.getAppIcon();
            Log.i(TAG, "app icon: label " + info.getAppLabel() + ", icon " + (got == null ? "none"
                    : got.getWidth() + "x" + got.getHeight() + ", pixels same "
                    + Arrays.equals(pixels(icon), pixels(got))));
        } finally {
            installer.abandonSession(id);
        }
    }

    private static void region() {
        Region region = new Region();
        region.op(new Rect(0, 0, 4, 4), Region.Op.UNION);
        region.op(new Rect(8, 8, 12, 12), Region.Op.UNION);
        Parcel parcel = Parcel.obtain();
        try {
            region.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            Region read = Region.CREATOR.createFromParcel(parcel);
            Log.i(TAG, "Region: equal " + region.equals(read) + ", bounds " + read.getBounds().toShortString());
        } finally {
            parcel.recycle();
        }
    }

    /** A Region parcel of `count` ints, `written` of them there. */
    private static void regionLie(String name, int count, int written) {
        Parcel parcel = Parcel.obtain();
        try {
            parcel.writeInt(count);
            for (int i = 0; i < written; i++) parcel.writeInt(i * 4);
            parcel.setDataPosition(0);
            Region read = Region.CREATOR.createFromParcel(parcel);
            Log.i(TAG, name + ": a region, empty " + read.isEmpty() + ", bounds " + read.getBounds().toShortString());
        } finally {
            parcel.recycle();
        }
    }

    /** Where the fields of a bitmap parcel start: past the color space's bytes, which an sRGB bitmap has. */
    static int fields(ByteBuffer data) {
        int length = data.getInt(12);
        return 16 + (length > 0 ? (length + 3) & ~3 : 0);
    }

    /** Reads a bitmap back from `bytes` with the int at `at` set to `value` (no change for at < 0), `length` long. */
    private static void lie(String name, byte[] original, int at, int value, int length) {
        byte[] bytes = Arrays.copyOf(original, original.length);
        if (at >= 0) ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN).putInt(at, value);
        Parcel parcel = Parcel.obtain();
        try {
            parcel.unmarshall(bytes, 0, length);
            parcel.setDataPosition(0);
            Bitmap read = Bitmap.CREATOR.createFromParcel(parcel);
            Log.i(TAG, name + ": a bitmap, " + read.getConfig() + " " + read.getWidth() + "x" + read.getHeight());
        } catch (Throwable e) {
            Log.i(TAG, name + ": " + e.getClass().getName());
            Log.i(TAG + "-device", name + ": " + e.getMessage());
        } finally {
            parcel.recycle();
        }
    }

    private static void lies() {
        Parcel parcel = Parcel.obtain();
        byte[] bytes;
        try {
            image(8, 8, Bitmap.Config.ARGB_8888).writeToParcel(parcel, 0);
            bytes = parcel.marshall();
        } finally {
            parcel.recycle();
        }
        ByteBuffer data = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        int at = fields(data);
        int end = bytes.length;
        Log.i(TAG, "lies: a small bitmap's parcel is " + end + " bytes, its fields start at " + at + ", blob type "
                + data.getInt(at + 16) + ", blob length " + data.getInt(at + 20));
        lie("unknown color type", bytes, 4, 99, end);
        lie("width beyond its rows", bytes, at, 1000, end);
        lie("negative width", bytes, at, -8, end);
        lie("height beyond the blob", bytes, at + 4, 64, end);
        lie("rows shorter than the width", bytes, at + 8, 4, end);
        lie("unknown blob type", bytes, at + 16, 7, end);
        lie("blob length past the end", bytes, at + 20, 0x7FFFFFFF, end);
        lie("blob length negative", bytes, at + 20, -5, end);
        lie("blob length null", bytes, at + 20, -1, end);
        lie("blob length zero", bytes, at + 20, 0, end);
        lie("color space length past the end", bytes, 12, 0x7FFFFFFF, end);
        lie("cut after the fields", bytes, -1, 0, at + 16);
        lie("cut inside the pixels", bytes, -1, 0, end - 64);
        lie("cut to nothing", bytes, -1, 0, 0);
        lie("whole", bytes, -1, 0, end);
    }

    /**
     * A large bitmap's parcel carries its pixels as a file descriptor: after the fields, the blob type (16), the
     * region's size (20), the descriptor's null marker (24), then the descriptor. Reads it back with the int at
     * `offset` past the fields set to `value` (no change for offset < 0).
     */
    private static void sharedLie(String name, int offset, int value) {
        Parcel parcel = Parcel.obtain();
        try {
            image(128, 128, Bitmap.Config.ARGB_8888).writeToParcel(parcel, 0);
            parcel.setDataPosition(12);
            int csLength = parcel.readInt();
            int at = 16 + (csLength > 0 ? (csLength + 3) & ~3 : 0);
            parcel.setDataPosition(at + 16);
            int type = parcel.readInt();
            int size = parcel.readInt();
            if (offset >= 0) {
                parcel.setDataPosition(at + offset);
                parcel.writeInt(value);
            }
            parcel.setDataPosition(0);
            Bitmap read = Bitmap.CREATOR.createFromParcel(parcel);
            Log.i(TAG, name + ": blob type " + type + ", size " + size + ", a bitmap " + read.getWidth() + "x"
                    + read.getHeight() + ", pixels same "
                    + Arrays.equals(pixels(image(128, 128, Bitmap.Config.ARGB_8888)), pixels(read)));
        } catch (Throwable e) {
            Log.i(TAG, name + ": " + e.getClass().getName());
            Log.i(TAG + "-device", name + ": " + e.getMessage());
        } finally {
            parcel.recycle();
        }
    }

    private static void part(String name, ThrowingRunnable body) {
        try {
            body.run();
        } catch (Throwable e) {
            Log.i(TAG, name + ": " + e.getClass().getName());
            Log.i(TAG + "-device", name + ": " + e.getMessage());
        }
    }

    interface ThrowingRunnable {
        void run() throws Exception;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        appDensity = getResources().getConfiguration().densityDpi;
        part("small immutable", () -> roundTrip("small immutable", image(8, 8, Bitmap.Config.ARGB_8888)
                .copy(Bitmap.Config.ARGB_8888, false)));
        part("small mutable", () -> roundTrip("small mutable", image(8, 8, Bitmap.Config.ARGB_8888)));
        part("large immutable", () -> {
            Bitmap read = roundTrip("large immutable", image(128, 128, Bitmap.Config.ARGB_8888)
                    .copy(Bitmap.Config.ARGB_8888, false));
            roundTrip("large immutable, read and parcelled again", read);
        });
        part("large mutable", BitmapParcelApplication::largeMutable);
        part("asShared", () -> {
            Bitmap shared = image(128, 128, Bitmap.Config.ARGB_8888).asShared();
            Log.i(TAG, "asShared: mutable " + shared.isMutable() + ", itself again " + (shared.asShared() == shared));
            roundTrip("asShared", shared);
        });
        part("RGB_565", () -> roundTrip("RGB_565", image(16, 16, Bitmap.Config.RGB_565)));
        part("ALPHA_8", () -> {
            Bitmap alpha = Bitmap.createBitmap(8, 8, Bitmap.Config.ALPHA_8);
            alpha.eraseColor(0x80000000);
            roundTrip("ALPHA_8", alpha);
        });
        part("RGBA_F16", () -> roundTrip("RGBA_F16", image(8, 8, Bitmap.Config.RGBA_F16)));
        part("HARDWARE", () -> roundTrip("HARDWARE", image(8, 8, Bitmap.Config.ARGB_8888)
                .copy(Bitmap.Config.HARDWARE, false)));
        part("Display P3 at density 320", BitmapParcelApplication::colorSpaceAndDensity);
        part("gainmap", BitmapParcelApplication::gainmap);
        part("recycled", BitmapParcelApplication::recycled);
        part("Bundle", BitmapParcelApplication::bundle);
        part("Intent", BitmapParcelApplication::intent);
        part("marshall small", () -> marshall("marshall small", image(8, 8, Bitmap.Config.ARGB_8888)));
        part("marshall large", () -> marshall("marshall large", image(128, 128, Bitmap.Config.ARGB_8888)));
        part("app icon", this::appIcon);
        part("Region", BitmapParcelApplication::region);
        part("region of 3 ints", () -> regionLie("region of 3 ints", 3, 3));
        part("region length past the end", () -> regionLie("region length past the end", 0x7FFFFFFF, 4));
        part("region cut short", () -> regionLie("region cut short", 8, 4));
        part("lies", BitmapParcelApplication::lies);
        sharedLie("shared, as written", -1, 0);
        sharedLie("shared, size below the image", 20, 16);
        sharedLie("shared, size negative", 20, -1);
        // A size above the region's pages (64 KiB): ashmem's mmap refuses it, a memfd's would map it.
        sharedLie("shared, size above the region", 20, 65536 + 16384);
        sharedLie("shared, no descriptor", 24, 0);
        Log.i(TAG, "done");
    }
}
