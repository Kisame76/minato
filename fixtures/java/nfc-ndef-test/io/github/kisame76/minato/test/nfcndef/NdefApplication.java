package io.github.kisame76.minato.test.nfcndef;

import android.app.Application;
import android.nfc.FormatException;
import android.nfc.NdefMessage;
import android.nfc.NdefRecord;
import android.os.Parcel;
import android.util.Log;

import java.util.Arrays;

/**
 * nfc-ndef-test: NFC's NDEF data on a phone without an NFC adapter, as apps that write tags or read NDEF bytes from
 * another app use it: the record builders (text, URI, MIME, external, application), a message of them and its bytes,
 * those bytes parsed back, a parcel round trip, a smart poster's URI, a chunked record, and malformed bytes and
 * parcels, each with the exception and message Android gives.
 */
public final class NdefApplication extends Application {
    private static final String TAG = "nfc-ndef-test";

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

    private static String hex(byte[] bytes) {
        if (bytes == null) {
            return "null";
        }
        StringBuilder text = new StringBuilder();
        for (byte b : bytes) {
            text.append(String.format("%02x", b & 0xff));
        }
        return text.length() == 0 ? "-" : text.toString();
    }

    private static String record(NdefRecord record) {
        return "tnf " + record.getTnf() + ", type " + hex(record.getType()) + ", id " + hex(record.getId())
                + ", payload " + hex(record.getPayload()) + ", mime " + record.toMimeType() + ", uri "
                + record.toUri();
    }

    private static byte[] bytes(int... values) {
        byte[] out = new byte[values.length];
        for (int i = 0; i < values.length; i++) {
            out[i] = (byte) values[i];
        }
        return out;
    }

    /** A message read from a parcel of these ints. */
    private static NdefMessage fromParcel(int... ints) {
        Parcel bad = Parcel.obtain();
        try {
            for (int value : ints) {
                bad.writeInt(value);
            }
            bad.setDataPosition(0);
            return NdefMessage.CREATOR.createFromParcel(bad);
        } finally {
            bad.recycle();
        }
    }

    private interface Probe {
        Object run() throws Exception;
    }

    private static void attempt(String name, Probe probe) {
        try {
            Object result = probe.run();
            Log.i(TAG, name + ": returned " + (result instanceof NdefMessage
                    ? ((NdefMessage) result).getRecords().length + " records" : String.valueOf(result)));
        } catch (Exception e) {
            Log.i(TAG, name + ": " + e.getClass().getName() + ": " + e.getMessage());
        }
    }

    private void probeAll() throws Exception {
        NdefRecord text = NdefRecord.createTextRecord("en", "hello");
        NdefRecord uri = NdefRecord.createUri("https://www.example.com/a");
        NdefRecord mime = NdefRecord.createMime("Text/Plain", bytes(1, 2, 3));
        NdefRecord external = NdefRecord.createExternal("Example.com", "Type", bytes(4));
        NdefRecord application = NdefRecord.createApplicationRecord("io.example.app");
        NdefRecord empty = new NdefRecord(NdefRecord.TNF_EMPTY, null, null, null);
        Log.i(TAG, "text record: " + record(text));
        Log.i(TAG, "uri record: " + record(uri));
        Log.i(TAG, "mime record: " + record(mime));
        Log.i(TAG, "external record: " + record(external));
        Log.i(TAG, "application record: " + record(application));
        Log.i(TAG, "empty record: " + record(empty));
        Log.i(TAG, "text record bytes: " + hex(text.toByteArray()));

        NdefMessage message = new NdefMessage(text, uri, mime, external, application);
        byte[] data = message.toByteArray();
        Log.i(TAG, "message bytes: " + hex(data) + ", length " + data.length + ", byte array length "
                + message.getByteArrayLength());
        NdefMessage parsed = new NdefMessage(data);
        Log.i(TAG, "message parsed back: " + parsed.getRecords().length + " records, equal " + parsed.equals(message)
                + ", same hash " + (parsed.hashCode() == message.hashCode()) + ", same bytes "
                + Arrays.equals(parsed.toByteArray(), data));
        Log.i(TAG, "message string: " + new NdefMessage(text));
        Log.i(TAG, "record from its bytes: equal " + new NdefRecord(text.toByteArray()).equals(text));

        Parcel parcel = Parcel.obtain();
        try {
            message.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            NdefMessage copy = NdefMessage.CREATOR.createFromParcel(parcel);
            Log.i(TAG, "parcel round trip: equal " + copy.equals(message) + ", contents " + message.describeContents());
        } finally {
            parcel.recycle();
        }

        NdefRecord poster = new NdefRecord(NdefRecord.TNF_WELL_KNOWN, NdefRecord.RTD_SMART_POSTER, null,
                new NdefMessage(uri).toByteArray());
        Log.i(TAG, "smart poster: uri " + poster.toUri());
        byte[] chunked = bytes(0xb2, 10, 2, 't', 'e', 'x', 't', '/', 'p', 'l', 'a', 'i', 'n', 'a', 'b',
                0x36, 0, 1, 'c', 0x56, 0, 1, 'd');
        Log.i(TAG, "chunked record: " + record(new NdefMessage(chunked).getRecords()[0]));

        attempt("malformed empty", () -> new NdefMessage(new byte[0]));
        attempt("malformed no MB flag", () -> new NdefMessage(bytes(0x51, 1, 0, 'T')));
        attempt("malformed second MB flag", () -> new NdefMessage(bytes(0x91, 1, 0, 'T', 0xd1, 1, 0, 'T')));
        attempt("malformed no ME flag", () -> new NdefMessage(bytes(0x91, 1, 0, 'T')));
        attempt("malformed trailing data", () -> new NdefMessage(bytes(0xd1, 1, 0, 'T', 0)));
        attempt("malformed short payload", () -> new NdefMessage(bytes(0xd1, 1, 5, 'T', 1, 2)));
        attempt("malformed huge payload", () -> new NdefMessage(bytes(0xc1, 1, 0x7f, 0xff, 0xff, 0xff, 'T')));
        attempt("malformed length with the top bit set", () -> new NdefMessage(bytes(0xc1, 1, 0xff, 0xff, 0xff, 0xff,
                'T')));
        attempt("malformed payload at the limit", () -> new NdefMessage(bytes(0xc1, 1, 0x00, 0xa0, 0x00, 0x00, 'T')));
        attempt("malformed payload one over the limit", () -> new NdefMessage(bytes(0xc1, 1, 0x00, 0xa0, 0x00, 0x01,
                'T')));
        attempt("malformed unchanged first", () -> new NdefMessage(bytes(0xd6, 0, 0)));
        attempt("malformed ME in chunk", () -> new NdefMessage(bytes(0xf2, 1, 0, 'x')));
        attempt("malformed IL in later chunk", () -> new NdefMessage(bytes(0xb2, 1, 0, 'x', 0x5e, 0, 0, 1, 'i')));
        attempt("malformed type in later chunk", () -> new NdefMessage(bytes(0xb2, 1, 0, 'x', 0x56, 1, 0, 'y')));
        attempt("malformed chunk without type", () -> new NdefMessage(bytes(0xb2, 0, 0, 0x56, 0, 0)));
        attempt("malformed later chunk not unchanged", () -> new NdefMessage(bytes(0xb2, 1, 0, 'x', 0x52, 0, 0)));
        attempt("malformed chunks cut before the last", () -> new NdefMessage(bytes(0xb2, 1, 0, 'x')));
        attempt("malformed empty with type", () -> new NdefMessage(bytes(0xd0, 1, 0, 'x')));
        attempt("malformed unknown with type", () -> new NdefMessage(bytes(0xd5, 1, 0, 'x')));
        attempt("malformed id length past end", () -> new NdefMessage(bytes(0xd9, 1, 0, 0xff, 'T')));
        attempt("malformed null", () -> new NdefMessage((byte[]) null));
        attempt("record from two records", () -> new NdefRecord(bytes(0x91, 1, 0, 'T', 0x51, 1, 0, 'T')));
        attempt("message of no records", () -> new NdefMessage(new NdefRecord[0]));
        attempt("record of tnf 8", () -> new NdefRecord((short) 8, null, null, null));
        attempt("text record of a 64-byte language", () -> NdefRecord.createTextRecord(
                "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijkl", "x"));
        attempt("mime record without a slash", () -> NdefRecord.createMime("plain", null));
        attempt("mime record without a minor type", () -> NdefRecord.createMime("text/", null));
        attempt("uri record of an empty uri", () -> NdefRecord.createUri(""));
        attempt("application record of an empty name", () -> NdefRecord.createApplicationRecord(""));
        attempt("uri record with prefix 0x24", () -> new NdefRecord(NdefRecord.TNF_WELL_KNOWN, NdefRecord.RTD_URI,
                null, bytes(0x24, 'a')).toUri());
        attempt("uri record with prefix 0x80", () -> new NdefRecord(NdefRecord.TNF_WELL_KNOWN, NdefRecord.RTD_URI,
                null, bytes(0x80, 'a')).toUri());
        attempt("smart poster of broken bytes", () -> new NdefRecord(NdefRecord.TNF_WELL_KNOWN,
                NdefRecord.RTD_SMART_POSTER, null, bytes(0xd1, 1, 9, 'U')).toUri());

        attempt("parcel with a wrong array length", () -> {
            Parcel bad = Parcel.obtain();
            try {
                bad.writeInt(1); // the message's record count
                bad.writeInt(1); // the typed array's length
                bad.writeInt(1); // the record is there
                bad.writeInt(NdefRecord.TNF_WELL_KNOWN);
                bad.writeInt(2); // the type's length
                bad.writeByteArray(bytes('T', 'U', 'V'));
                bad.setDataPosition(0);
                return NdefMessage.CREATOR.createFromParcel(bad);
            } finally {
                bad.recycle();
            }
        });
        attempt("parcel with a negative length", () -> {
            Parcel bad = Parcel.obtain();
            try {
                bad.writeInt(1);
                bad.writeInt(1);
                bad.writeInt(1);
                bad.writeInt(NdefRecord.TNF_WELL_KNOWN);
                bad.writeInt(-1);
                bad.setDataPosition(0);
                return NdefMessage.CREATOR.createFromParcel(bad);
            } finally {
                bad.recycle();
            }
        });
        attempt("parcel with an absent record", () -> fromParcel(1, 1, 0));
        attempt("parcel whose count differs from its array", () -> fromParcel(2, 1, 1, NdefRecord.TNF_EMPTY));
        attempt("parcel with a negative count", () -> fromParcel(-1));
        attempt("parcel with tnf 6", () -> {
            Parcel bad = Parcel.obtain();
            try {
                bad.writeInt(1);
                bad.writeInt(1);
                bad.writeInt(1);
                bad.writeInt(NdefRecord.TNF_UNCHANGED);
                for (int i = 0; i < 3; i++) {
                    bad.writeInt(0);
                    bad.writeByteArray(new byte[0]);
                }
                bad.setDataPosition(0);
                return NdefMessage.CREATOR.createFromParcel(bad);
            } finally {
                bad.recycle();
            }
        });
        attempt("parcel of no records", () -> {
            Parcel bad = Parcel.obtain();
            try {
                bad.writeInt(0);
                bad.setDataPosition(0);
                return NdefMessage.CREATOR.createFromParcel(bad);
            } finally {
                bad.recycle();
            }
        });
    }
}
