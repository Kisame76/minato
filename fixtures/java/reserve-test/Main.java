// reserve-test: the address space two engines of Android apps reserve at their start, beside ART's running heap.
// dalvikvm runs it as dalvikvm64 -Xint does on Android 15, with its JNI library libreserve-test.so
// (fixtures/suite/libreserve-test.c), which makes the reservations as Dart's heap (every release Flutter app) and
// Hermes' heap (React Native) make them on Android, and both print the same lines. ART's heap holds 64 MiB of arrays
// across the reservations and a collection after them, and their contents are checked at the end.
public class Main {
    static final int ARRAYS = 64, SIZE = 1 << 20;

    public static void main(String[] args) {
        System.loadLibrary("reserve-test");
        byte[][] held = new byte[ARRAYS][];
        for (int i = 0; i < ARRAYS / 2; i++) {
            held[i] = filled(i);
        }
        System.out.println("ART heap: " + ARRAYS / 2 + " MiB held");
        System.out.println("dart: " + dart());
        System.out.println("hermes runtime 1: " + hermes());
        System.out.println("hermes runtime 2: " + hermes());
        Runtime.getRuntime().gc();
        for (int i = ARRAYS / 2; i < ARRAYS; i++) {
            held[i] = filled(i);
        }
        int intact = 0;
        for (int i = 0; i < ARRAYS; i++) {
            if (held[i][0] == (byte) i && held[i][SIZE - 1] == (byte) ~i) intact++;
        }
        System.out.println("ART heap after a collection: " + intact + " of " + ARRAYS + " MiB intact");
        System.out.println("released: " + release() + " reservations");
    }

    static byte[] filled(int index) {
        byte[] array = new byte[SIZE];
        array[0] = (byte) index;
        array[SIZE - 1] = (byte) ~index;
        return array;
    }

    static native String dart();

    static native String hermes();

    static native int release();
}
