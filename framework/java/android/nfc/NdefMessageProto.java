/*
 * Our stand-in for the class the proto compiler generates from frameworks/base's core/proto/android/nfc/ndef.proto at
 * android-15.0.0_r1 (not fetched), with the field NdefMessage.dumpDebug writes: its repeated message ndef_records = 1,
 * encoded as android.util.proto.ProtoStream numbers its fields (count << 40 | type << 32 | number).
 */
package android.nfc;

import android.util.proto.ProtoStream;

/** @hide */
public final class NdefMessageProto {
    private NdefMessageProto() {
    }

    public static final long NDEF_RECORDS = ProtoStream.FIELD_COUNT_REPEATED | ProtoStream.FIELD_TYPE_MESSAGE | 1;
}
