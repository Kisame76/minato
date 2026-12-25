/*
 * Our stand-in for the class the proto compiler generates from frameworks/base's core/proto/android/nfc/ndef.proto at
 * android-15.0.0_r1 (not fetched), with the fields NdefRecord.dumpDebug writes: optional bytes type = 1, optional bytes
 * id = 2 and optional int32 payload_bytes = 3, encoded as android.util.proto.ProtoStream numbers its fields
 * (count << 40 | type << 32 | number).
 */
package android.nfc;

import android.util.proto.ProtoStream;

/** @hide */
public final class NdefRecordProto {
    private NdefRecordProto() {
    }

    public static final long TYPE = ProtoStream.FIELD_COUNT_SINGLE | ProtoStream.FIELD_TYPE_BYTES | 1;
    public static final long ID = ProtoStream.FIELD_COUNT_SINGLE | ProtoStream.FIELD_TYPE_BYTES | 2;
    public static final long PAYLOAD_BYTES = ProtoStream.FIELD_COUNT_SINGLE | ProtoStream.FIELD_TYPE_INT32 | 3;
}
