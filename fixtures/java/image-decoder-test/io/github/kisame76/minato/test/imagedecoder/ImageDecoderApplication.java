package io.github.kisame76.minato.test.imagedecoder;

import android.app.Application;
import android.content.ContentResolver;
import android.content.res.AssetFileDescriptor;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.ImageDecoder;
import android.graphics.drawable.AnimatedImageDrawable;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;

/**
 * The test of ImageDecoder's sources that open a file descriptor, as image loaders and photo pickers decode: a File
 * (twice from the same source, and at half size), a file Uri and a content Uri of the app's own provider through the
 * ContentResolver, a raw resource's android.resource Uri (a descriptor into the APK at the resource's offset), an
 * asset's descriptor and a file's descriptor with an offset and a length through a Callable, a descriptor the app
 * closes once the header is decoded, and an animated GIF from a File that is deleted after decoding and through a
 * descriptor. Then a missing file and a file that is no image. Every part catches what it throws and logs the
 * exception's class, so a part that fails shows as a line and the next part still runs. The lines under the tag
 * image-decoder-test hold on every Android device; an exception's message goes to image-decoder-test-device, which is
 * only shown. Ends with "done".
 */
public class ImageDecoderApplication extends Application {
    static final String TAG = "image-decoder-test";
    static final String AUTHORITY = "io.github.kisame76.minato.test.imagedecoder.images";
    // assets/quarters.png and res/raw/quarters.png, an 8x8 image's quarters: top left, top right, bottom left, bottom
    // right.
    static final int[] QUARTERS = {0xFFFF8000, 0xFF0080FF, 0xFF20C040, 0xFFC020A0};
    // The bytes before and after the PNG in embedded.bin, which a descriptor's offset and length leave out.
    static final int BEFORE = 37, AFTER = 29;

    /** Whether every pixel of `bitmap` is the image's quarter at (x * scale, y * scale). */
    private static boolean right(Bitmap bitmap, int scale) {
        for (int y = 0; y < bitmap.getHeight(); y++) {
            for (int x = 0; x < bitmap.getWidth(); x++) {
                if (bitmap.getPixel(x, y) != QUARTERS[(y * scale / 4) * 2 + x * scale / 4]) return false;
            }
        }
        return true;
    }

    /** Decodes `source` into a software bitmap, whose pixels getPixel reads, and logs its size and pixels. */
    private static void still(String name, ImageDecoder.Source source) throws IOException {
        Bitmap bitmap = ImageDecoder.decodeBitmap(source,
                (decoder, info, unused) -> decoder.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE));
        Log.i(TAG, name + ": " + bitmap.getWidth() + "x" + bitmap.getHeight() + ", pixels right "
                + right(bitmap, 1));
    }

    private static void half(ImageDecoder.Source source) throws IOException {
        Bitmap bitmap = ImageDecoder.decodeBitmap(source, (decoder, info, unused) -> {
            decoder.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE);
            decoder.setTargetSize(info.getSize().getWidth() / 2, info.getSize().getHeight() / 2);
        });
        Log.i(TAG, "File at half size: " + bitmap.getWidth() + "x" + bitmap.getHeight() + ", pixels right "
                + right(bitmap, 2));
    }

    /** The app closes its descriptor once the header is decoded: the decoder reads the pixels through its own. */
    private static void closedAfterHeader(File png) throws IOException {
        AssetFileDescriptor asset = new AssetFileDescriptor(
                ParcelFileDescriptor.open(png, ParcelFileDescriptor.MODE_READ_ONLY), 0,
                AssetFileDescriptor.UNKNOWN_LENGTH);
        boolean[] closed = {false};
        Bitmap bitmap = ImageDecoder.decodeBitmap(ImageDecoder.createSource(() -> asset), (decoder, info, unused) -> {
            decoder.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE);
            try {
                asset.close();
                closed[0] = true;
            } catch (IOException e) {
                Log.i(TAG + "-device", "close: " + e);
            }
        });
        Log.i(TAG, "descriptor closed by the app after the header: closed " + closed[0] + ", " + bitmap.getWidth()
                + "x" + bitmap.getHeight() + ", pixels right " + right(bitmap, 1));
    }

    /** Draws `drawable`'s current frame into a 2x2 bitmap and gives its top left pixel. */
    private static String frame(Drawable drawable) {
        Bitmap target = Bitmap.createBitmap(2, 2, Bitmap.Config.ARGB_8888);
        drawable.setBounds(0, 0, 2, 2);
        drawable.draw(new Canvas(target));
        return String.format("%08X", target.getPixel(0, 0));
    }

    private static void animatedFromFile(File gif) throws IOException {
        Drawable drawable = ImageDecoder.decodeDrawable(ImageDecoder.createSource(gif));
        boolean deleted = gif.delete();
        AnimatedImageDrawable animated = (AnimatedImageDrawable) drawable;
        Log.i(TAG, "animated GIF from a File: " + drawable.getClass().getSimpleName() + ", "
                + drawable.getIntrinsicWidth() + "x" + drawable.getIntrinsicHeight() + ", repeat count "
                + animated.getRepeatCount() + ", file deleted " + deleted + ", first frame " + frame(drawable));
        animated.start();
        boolean started = animated.isRunning();
        animated.stop();
        Log.i(TAG, "animated GIF from a File: running after start " + started + ", after stop "
                + animated.isRunning() + ", frame " + frame(drawable));
    }

    private static void animatedFromDescriptor(File gif) throws IOException {
        AssetFileDescriptor asset = new AssetFileDescriptor(
                ParcelFileDescriptor.open(gif, ParcelFileDescriptor.MODE_READ_ONLY), 0,
                AssetFileDescriptor.UNKNOWN_LENGTH);
        Drawable drawable = ImageDecoder.decodeDrawable(ImageDecoder.createSource(() -> asset));
        asset.close();
        Log.i(TAG, "animated GIF through a descriptor the app then closed: " + drawable.getClass().getSimpleName()
                + ", " + drawable.getIntrinsicWidth() + "x" + drawable.getIntrinsicHeight() + ", first frame "
                + frame(drawable));
    }

    private static void notAnImage(File file) throws IOException {
        try {
            still("not an image", ImageDecoder.createSource(file));
        } catch (ImageDecoder.DecodeException e) {
            Log.i(TAG, "not an image: " + e.getClass().getName() + ", error " + e.getError());
            Log.i(TAG + "-device", "not an image: " + e.getMessage());
        }
    }

    /** A 2x2 GIF of two frames, red then blue, 100 ms each, looping: each pixel a literal code after a clear code. */
    static byte[] gif() {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int[] head = {'G', 'I', 'F', '8', '9', 'a', 2, 0, 2, 0, 0x81, 0, 0,
                0xFF, 0, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0xFF, 0xFF,
                0x21, 0xFF, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0};
        for (int b : head) out.write(b);
        for (int color = 0; color < 2; color++) {
            int[] frame = {0x21, 0xF9, 4, 0x04, 10, 0, 0, 0, 0x2C, 0, 0, 0, 0, 2, 0, 2, 0, 0, 2};
            for (int b : frame) out.write(b);
            int acc = 0, bits = 0;
            ByteArrayOutputStream data = new ByteArrayOutputStream();
            int[] codes = {4, color, 4, color, 4, color, 4, color, 5};
            for (int code : codes) {
                acc |= code << bits;
                bits += 3;
                while (bits >= 8) {
                    data.write(acc & 0xFF);
                    acc >>>= 8;
                    bits -= 8;
                }
            }
            if (bits > 0) data.write(acc & 0xFF);
            out.write(data.size());
            byte[] bytes = data.toByteArray();
            out.write(bytes, 0, bytes.length);
            out.write(0);
        }
        out.write(0x3B);
        return out.toByteArray();
    }

    private static void write(File file, byte[]... parts) throws IOException {
        try (FileOutputStream out = new FileOutputStream(file)) {
            for (byte[] part : parts) out.write(part);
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

    private void run() throws IOException {
        File files = getFilesDir();
        ByteArrayOutputStream read = new ByteArrayOutputStream();
        try (InputStream in = getAssets().open("quarters.png")) {
            byte[] buffer = new byte[4096];
            for (int n; (n = in.read(buffer)) > 0; ) read.write(buffer, 0, n);
        }
        byte[] png = read.toByteArray();
        File quarters = new File(files, "quarters.png");
        File embedded = new File(files, "embedded.bin");
        File text = new File(files, "text.png");
        write(quarters, png);
        write(embedded, new byte[BEFORE], png, new byte[AFTER]);
        write(text, "not an image\n".getBytes());
        write(new File(files, "frames.gif"), gif());
        write(new File(files, "frames-2.gif"), gif());

        ContentResolver resolver = getContentResolver();
        ImageDecoder.Source file = ImageDecoder.createSource(quarters);
        part("File", () -> still("File", file));
        part("File, the same source again", () -> still("File, the same source again", file));
        part("File at half size", () -> half(ImageDecoder.createSource(quarters)));
        part("file Uri", () -> still("file Uri", ImageDecoder.createSource(resolver, Uri.fromFile(quarters))));
        part("content Uri", () -> still("content Uri",
                ImageDecoder.createSource(resolver, Uri.parse("content://" + AUTHORITY + "/quarters.png"))));
        part("raw resource Uri", () -> still("raw resource Uri", ImageDecoder.createSource(resolver,
                Uri.parse(ContentResolver.SCHEME_ANDROID_RESOURCE + "://" + getPackageName() + "/raw/quarters"))));
        part("asset descriptor", () -> still("asset descriptor",
                ImageDecoder.createSource(() -> getAssets().openFd("quarters.png"))));
        part("descriptor with an offset and a length", () -> still("descriptor with an offset and a length",
                ImageDecoder.createSource(() -> new AssetFileDescriptor(
                        ParcelFileDescriptor.open(embedded, ParcelFileDescriptor.MODE_READ_ONLY), BEFORE,
                        png.length))));
        part("descriptor closed by the app after the header", () -> closedAfterHeader(quarters));
        part("animated GIF from a File", () -> animatedFromFile(new File(files, "frames.gif")));
        part("animated GIF through a descriptor", () -> animatedFromDescriptor(new File(files, "frames-2.gif")));
        part("missing file", () -> still("missing file", ImageDecoder.createSource(new File(files, "missing.png"))));
        part("not an image", () -> notAnImage(text));
    }

    @Override
    public void onCreate() {
        super.onCreate();
        part("setup", this::run);
        Log.i(TAG, "done");
    }
}
