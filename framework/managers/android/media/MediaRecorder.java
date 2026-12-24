// The written part of MediaRecorder (ADR-0073: camera2's StreamConfigurationMap and OutputConfiguration compare an
// output's class with MediaRecorder.class), which tools/managergen joins with the API's methods and constants. Minato
// records nothing to a file yet (ADR-0073 decision 11, a named limit): a recorder takes its settings and opens no
// file, prepare throws the IOException of a failed native prepare, as on a device whose encoder cannot be set up, and
// what needs a prepared or running recorder (start, stop, pause, resume, setNextOutputFile, getSurface) throws
// Android's IllegalStateException.
import android.view.Surface;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;

class MediaRecorder {
    /** @hide AOSP's value annotations, which EncoderProfiles' methods carry (source only). */
    @Retention(RetentionPolicy.SOURCE)
    public @interface OutputFormatValues {}

    /** @hide */
    @Retention(RetentionPolicy.SOURCE)
    public @interface VideoEncoderValues {}

    /** @hide */
    @Retention(RetentionPolicy.SOURCE)
    public @interface AudioEncoderValues {}

    public final class AudioSource {
        /** @hide */
        public static final int AUDIO_SOURCE_INVALID = -1;
        /** @hide */
        public static final int ECHO_REFERENCE = 1997;
        /** @hide */
        public static final int RADIO_TUNER = 1998;
        /** @hide */
        public static final int HOTWORD = 1999;
        /** @hide */
        public static final int ULTRASOUND = 2000;
    }

    /** @hide AOSP's, which AudioAttributes and AudioRecordingConfiguration log a capture's source with. */
    public static final String toLogFriendlyAudioSource(int source) {
        switch (source) {
            case AudioSource.DEFAULT: return "DEFAULT";
            case AudioSource.MIC: return "MIC";
            case AudioSource.VOICE_UPLINK: return "VOICE_UPLINK";
            case AudioSource.VOICE_DOWNLINK: return "VOICE_DOWNLINK";
            case AudioSource.VOICE_CALL: return "VOICE_CALL";
            case AudioSource.CAMCORDER: return "CAMCORDER";
            case AudioSource.VOICE_RECOGNITION: return "VOICE_RECOGNITION";
            case AudioSource.VOICE_COMMUNICATION: return "VOICE_COMMUNICATION";
            case AudioSource.REMOTE_SUBMIX: return "REMOTE_SUBMIX";
            case AudioSource.UNPROCESSED: return "UNPROCESSED";
            case AudioSource.ECHO_REFERENCE: return "ECHO_REFERENCE";
            case AudioSource.VOICE_PERFORMANCE: return "VOICE_PERFORMANCE";
            case AudioSource.RADIO_TUNER: return "RADIO_TUNER";
            case AudioSource.HOTWORD: return "HOTWORD";
            case AudioSource.ULTRASOUND: return "ULTRASOUND";
            case AudioSource.AUDIO_SOURCE_INVALID: return "AUDIO_SOURCE_INVALID";
            default: return "unknown source " + source;
        }
    }

    public void prepare() throws IllegalStateException, IOException {
        throw new IOException("prepare failed.");
    }

    public void start() throws IllegalStateException {
        throw new IllegalStateException();
    }

    public void stop() throws IllegalStateException {
        throw new IllegalStateException();
    }

    public void pause() throws IllegalStateException {
        throw new IllegalStateException();
    }

    public void resume() throws IllegalStateException {
        throw new IllegalStateException();
    }

    public void setNextOutputFile(FileDescriptor fd) throws IOException {
        throw new IllegalStateException();
    }

    public void setNextOutputFile(File file) throws IOException {
        throw new IllegalStateException();  // before the file is opened, so none is made
    }

    public Surface getSurface() {
        throw new IllegalStateException("not in recording state");
    }
}
