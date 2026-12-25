// The written part of MediaRecorder (audio recording to a file), which tools/managergen joins with the API's methods:
// recording from the microphone to a file, AAC-LC in MPEG-4 or 3GPP, over the natives of
// android_media_MediaRecorder.cpp (ours: libmediandk's AAC encoder and muxer, fed from an input stream of libaaudio,
// which needs RECORD_AUDIO's runtime grant). The states, checks and exceptions are AOSP's at android-15.0.0_r1: the
// Java class's (the output file, kept as a path, a File or a descriptor until prepare opens it), its JNI's (an
// argument out of range is IllegalArgumentException; an invalid state is IllegalStateException without a message; any
// other failure the call's own exception with "<call> failed."), the client's state machine (libmedia's
// mediarecorder.cpp: idle, initialized, data source configured, prepared, recording, and the error state after a
// failed call) and the service's permission check (setAudioSource without RECORD_AUDIO's grant fails; a remote submix
// or the radio tuner needs a system permission). One call at a time, as under the service's lock: a release waits for a
// stop on another thread. The limits (setMaxDuration, setMaxFileSize) end the recording's input
// as MPEG4Writer's do and tell the OnInfoListener. Not written, so logged once: video, the OnErrorListener, routing,
// metrics, the next output file, and every output format and encoder other than MPEG-4 or 3GPP with AAC, for which
// prepare fails as Android's does for a combination it cannot record. The hidden members are those the taken AOSP
// files call (AudioAttributes and AudioRecordingConfiguration name a source; EncoderProfiles names the annotations).
import android.Manifest;
import android.content.pm.PackageManager;
import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.util.Objects;

class MediaRecorder {
    private static final String TAG = "MediaRecorder";

    // The client's states (mediarecorder.cpp's media_recorder_states): a set of bits, the error state none of them.
    private static final int STATE_ERROR = 0;
    private static final int STATE_IDLE = 1;
    private static final int STATE_INITIALIZED = 1 << 1;
    private static final int STATE_DATASOURCE_CONFIGURED = 1 << 2;
    private static final int STATE_PREPARED = 1 << 3;
    private static final int STATE_RECORDING = 1 << 4;

    // The ends of the native enums (mediarecorder.h, system/audio.h) that the JNI checks the arguments against.
    private static final int AUDIO_SOURCE_COUNT = AudioSource.VOICE_PERFORMANCE + 1;
    private static final int AUDIO_SOURCE_FM_TUNER = AudioSource.RADIO_TUNER;
    private static final int OUTPUT_FORMAT_LIST_END = 12;
    private static final int AUDIO_ENCODER_LIST_END = 8;

    private final android.content.Context mContext;
    private int mState = STATE_IDLE;
    private boolean mAudioSourceSet;
    private boolean mAudioEncoderSet;
    private boolean mOutputFileSet;
    private int mOutputFormat = OutputFormat.DEFAULT;
    private int mAudioEncoder = AudioEncoder.DEFAULT;
    /** StagefrightRecorder's defaults: 8 kHz, mono; a bit rate of 0 is the encoder's own. */
    private int mSampleRate = 8000;
    private int mChannels = 1;
    private int mBitRate;
    private int mMaxDurationMs;
    private long mMaxFileSize;
    private boolean mReleased;
    private OnInfoListener mOnInfoListener;
    /** AOSP's: the events' handler, on the creating thread's looper or else the main one. */
    private final Handler mEventHandler;
    private String mPath;
    private File mFile;
    private FileDescriptor mFd;
    /** The service's copy of the output (MediaRecorderClient dups it), from prepare until stop, reset or release. */
    private FileDescriptor mOutput;
    /** The native recording, 0 when none runs. */
    private long mNative;
    /** The largest sample from the last getMaxAmplitude to the stop, for the next one. */
    private int mLastAmplitude;

    /** As AOSP's (deprecated): a recorder for the app's own context. */
    @Deprecated
    public MediaRecorder() {
        this(android.app.ActivityThread.currentApplication());
    }

    public MediaRecorder(android.content.Context context) {
        mContext = Objects.requireNonNull(context);
        final Looper own = Looper.myLooper();
        final Looper looper = own != null ? own : Looper.getMainLooper();
        mEventHandler = looper == null ? null : new Handler(looper) {
            @Override
            public void handleMessage(Message message) {
                if (mReleased) {
                    Log.w(TAG, "mediarecorder went away with unhandled events");
                } else if (mOnInfoListener != null) {
                    mOnInfoListener.onInfo(MediaRecorder.this, message.arg1, message.arg2);
                }
            }
        };
    }

    public synchronized void setAudioSource(int audioSource) throws IllegalStateException {
        if (audioSource < AudioSource.DEFAULT
                || (audioSource >= AUDIO_SOURCE_COUNT && audioSource != AUDIO_SOURCE_FM_TUNER)) {
            throw new IllegalArgumentException("Invalid audio source");
        }
        alive();
        if (mState == STATE_IDLE) {
            mState = STATE_INITIALIZED;  // the client's init()
        }
        if (mAudioSourceSet || (mState & STATE_INITIALIZED) == 0) {
            throw new IllegalStateException();
        }
        if (!recordingAllowed(audioSource)) {
            // The service answers PERMISSION_DENIED; the client keeps the error state.
            mState = STATE_ERROR;
            throw new RuntimeException("setAudioSource failed.");
        }
        mAudioSourceSet = true;
    }

    public synchronized void setOutputFormat(int outputFormat) throws IllegalStateException {
        if (outputFormat < OutputFormat.DEFAULT || outputFormat >= OUTPUT_FORMAT_LIST_END) {
            throw new IllegalArgumentException("Invalid output format");
        }
        alive();
        if ((mState & STATE_INITIALIZED) == 0) {
            throw new IllegalStateException();
        }
        mOutputFormat = outputFormat;
        mState = STATE_DATASOURCE_CONFIGURED;
    }

    public synchronized void setAudioEncoder(int audioEncoder) throws IllegalStateException {
        if (audioEncoder < AudioEncoder.DEFAULT || audioEncoder >= AUDIO_ENCODER_LIST_END) {
            throw new IllegalArgumentException("Invalid audio encoder");
        }
        alive();
        if (!mAudioSourceSet || mAudioEncoderSet || (mState & STATE_DATASOURCE_CONFIGURED) == 0) {
            throw new IllegalStateException();
        }
        mAudioEncoder = audioEncoder;
        mAudioEncoderSet = true;
    }

    public synchronized void setAudioSamplingRate(int samplingRate) {
        if (samplingRate <= 0) {
            throw new IllegalArgumentException("Audio sampling rate is not positive");
        }
        parameter();
        mSampleRate = samplingRate;
    }

    public synchronized void setAudioChannels(int numChannels) {
        if (numChannels <= 0) {
            throw new IllegalArgumentException("Number of channels is not positive");
        }
        parameter();
        if (numChannels > 2) {
            // StagefrightRecorder takes one or two channels; anything else is BAD_VALUE.
            throw new RuntimeException("setParameter failed.");
        }
        mChannels = numChannels;
    }

    public synchronized void setAudioEncodingBitRate(int bitRate) {
        if (bitRate <= 0) {
            throw new IllegalArgumentException("Audio encoding bit rate is not positive");
        }
        parameter();
        mBitRate = bitRate;
    }

    public synchronized void setMaxDuration(int max_duration_ms) throws IllegalArgumentException {
        parameter();
        if (max_duration_ms > 0 && max_duration_ms <= 100) {
            throw new RuntimeException("setMaxDuration failed.");  // StagefrightRecorder: too short
        }
        mMaxDurationMs = Math.max(0, max_duration_ms);
    }

    public synchronized void setMaxFileSize(long max_filesize_bytes) throws IllegalArgumentException {
        parameter();
        if (max_filesize_bytes > 0 && max_filesize_bytes <= 1024) {
            throw new RuntimeException("setMaxFileSize failed.");  // StagefrightRecorder: too small
        }
        mMaxFileSize = Math.max(0, max_filesize_bytes);
    }

    /** The JNI's answer without a video source of SURFACE, as video is not recorded here. */
    public synchronized android.view.Surface getSurface() {
        alive();
        throw new IllegalStateException("failed to get surface");
    }

    public void setOnInfoListener(OnInfoListener listener) {
        mOnInfoListener = listener;
    }

    /**
     * Called by the native recording's thread at a limit and at the input's end: what the listener hears. Not
     * synchronized, as a stop, which is, waits for that thread.
     */
    private void onRecordingInfo(int what, int extra) {
        if (mEventHandler != null) {
            mEventHandler.sendMessage(mEventHandler.obtainMessage(0, what, extra));
        }
    }

    public synchronized void setOutputFile(FileDescriptor fd) throws IllegalStateException {
        mPath = null;
        mFile = null;
        mFd = fd;
    }

    public synchronized void setOutputFile(File file) {
        mPath = null;
        mFd = null;
        mFile = file;
    }

    public synchronized void setOutputFile(String path) throws IllegalStateException {
        mFd = null;
        mFile = null;
        mPath = path;
    }

    /** As AOSP's: the output opened (a path or a File, for reading and writing), handed on, then the prepare. */
    public synchronized void prepare() throws IllegalStateException, IOException {
        if (mPath != null) {
            try (RandomAccessFile file = new RandomAccessFile(mPath, "rw")) {
                setOutput(file.getFD());
            }
        } else if (mFd != null) {
            setOutput(mFd);
        } else if (mFile != null) {
            try (RandomAccessFile file = new RandomAccessFile(mFile, "rw")) {
                setOutput(file.getFD());
            }
        } else {
            throw new IOException("No valid output file");
        }
        alive();
        if ((mState & STATE_DATASOURCE_CONFIGURED) == 0 || (mAudioSourceSet && !mAudioEncoderSet)) {
            throw new IllegalStateException();
        }
        // StagefrightRecorder takes DEFAULT as THREE_GPP.
        final boolean container = mOutputFormat == OutputFormat.MPEG_4 || mOutputFormat == OutputFormat.THREE_GPP
                || mOutputFormat == OutputFormat.DEFAULT;
        if (!mAudioSourceSet || !container || mAudioEncoder != AudioEncoder.AAC) {
            Log.w(TAG, "Minato records audio as AAC in MPEG-4 or 3GPP only: output format " + mOutputFormat
                    + ", audio encoder " + mAudioEncoder + (mAudioSourceSet ? "" : ", no audio source"));
            mState = STATE_ERROR;
            throw new IOException("prepare failed.");
        }
        mState = STATE_PREPARED;
    }

    public synchronized void start() throws IllegalStateException {
        alive();
        if ((mState & STATE_PREPARED) == 0) {
            throw new IllegalStateException();
        }
        mNative = nativeStart(mOutput, mSampleRate, mChannels, mBitRate,
                mOutputFormat != OutputFormat.MPEG_4, mMaxDurationMs, mMaxFileSize);
        if (mNative == 0) {
            // No grant, a rate or channels the encoder refuses, or no encoder: Android's start failure.
            mState = STATE_ERROR;
            throw new RuntimeException("start failed.");
        }
        mState = STATE_RECORDING;
    }

    public synchronized void stop() throws IllegalStateException {
        alive();
        if ((mState & STATE_RECORDING) == 0) {
            throw new IllegalStateException();
        }
        mLastAmplitude = Math.max(0, nativeMaxAmplitude(mNative));
        final int status = nativeStop(mNative);
        mNative = 0;
        if (status < 0) {
            Log.e(TAG, "stop failed: " + status);
            mState = STATE_ERROR;
            throw new RuntimeException("stop failed.");
        }
        cleanUp();
        mState = STATE_IDLE;
    }

    /** What the microphone hears until resume is not in the file; a second pause changes nothing. */
    public synchronized void pause() throws IllegalStateException {
        setPaused(true);
    }

    public synchronized void resume() throws IllegalStateException {
        setPaused(false);
    }

    private void setPaused(boolean paused) {
        alive();
        if ((mState & STATE_RECORDING) == 0) {
            throw new IllegalStateException();
        }
        nativePause(mNative, paused);
    }

    /**
     * The largest absolute sample since the last call, 0 at the first one and when nothing recorded. After a stop,
     * StagefrightRecorder keeps its audio source: the first call gives what was left.
     */
    public synchronized int getMaxAmplitude() throws IllegalStateException {
        alive();
        if (mNative != 0) {
            return Math.max(0, nativeMaxAmplitude(mNative));
        }
        final int last = mLastAmplitude;
        mLastAmplitude = 0;
        return last;
    }

    public synchronized void reset() {
        alive();
        if (mNative != 0) {
            nativeRelease(mNative);
            mNative = 0;
        }
        if (mEventHandler != null) {
            mEventHandler.removeCallbacksAndMessages(null);  // as AOSP's: no news of the recording that is gone
        }
        cleanUp();
        mLastAmplitude = 0;
        // StagefrightRecorder's reset: the parameters back to their defaults.
        mSampleRate = 8000;
        mChannels = 1;
        mBitRate = 0;
        mMaxDurationMs = 0;
        mMaxFileSize = 0;
        mState = STATE_IDLE;
    }

    public synchronized void release() {
        if (mNative != 0) {
            nativeRelease(mNative);
            mNative = 0;
        }
        cleanUp();
        mReleased = true;
    }

    /** A recorder that its app forgot closes the microphone and its file, as AOSP's native_finalize. */
    @Override
    protected void finalize() {
        release();
    }

    /** As the JNI's: a released recorder has no native side, so every call but release is an invalid state. */
    private void alive() {
        if (mReleased) {
            throw new IllegalStateException();
        }
    }

    /** The client's setParameters: refused while prepared or recording. */
    private void parameter() {
        alive();
        if ((mState & (STATE_PREPARED | STATE_RECORDING)) != 0) {
            throw new IllegalStateException();
        }
    }

    /** The JNI's setOutputFileFD and the client's setOutputFile, which keeps a copy of a writable descriptor. */
    private void setOutput(FileDescriptor fd) throws IOException {
        if (fd == null) {
            throw new IllegalArgumentException();
        }
        alive();
        if (mOutputFileSet || (mState & STATE_DATASOURCE_CONFIGURED) == 0) {
            throw new IllegalStateException();
        }
        try {
            final int flags = Os.fcntlInt(fd, OsConstants.F_GETFL, 0);
            if ((flags & (OsConstants.O_RDWR | OsConstants.O_WRONLY)) == 0) {
                mState = STATE_ERROR;
                throw new IOException("setOutputFile failed.");
            }
        } catch (ErrnoException e) {
            Log.e(TAG, "fcntl of the output failed: " + e.getMessage());
        }
        try {
            mOutput = Os.dup(fd);
        } catch (ErrnoException e) {
            mState = STATE_ERROR;
            throw new IOException("setOutputFile failed.");
        }
        try {
            Os.ftruncate(mOutput, 0);  // StagefrightRecorder: "start with a clean, empty file"
        } catch (ErrnoException e) {
            Log.w(TAG, "truncating the output failed: " + e.getMessage());  // it goes on, as Android's
        }
        mOutputFileSet = true;
    }

    /**
     * The service's own check at setAudioSource (MediaRecorderClient: recordingAllowed, and the system permissions of
     * the remote submix and the radio tuner, which no app holds on Minato).
     */
    private boolean recordingAllowed(int audioSource) {
        if (audioSource == AudioSource.REMOTE_SUBMIX || audioSource == AUDIO_SOURCE_FM_TUNER) {
            return false;
        }
        return mContext.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }

    /** The client's doCleanUp: no source, encoder or output any more, the default format; the output closed. */
    private void cleanUp() {
        mAudioSourceSet = false;
        mAudioEncoderSet = false;
        mOutputFileSet = false;
        mOutputFormat = OutputFormat.DEFAULT;
        mAudioEncoder = AudioEncoder.DEFAULT;
        if (mOutput != null) {
            try {
                Os.close(mOutput);
            } catch (ErrnoException e) {
                Log.e(TAG, "close of the output failed: " + e.getMessage());
            }
            mOutput = null;
        }
    }

    /** Opens the encoder and the microphone and records to {@code fd}: a handle, or 0 when it cannot start. */
    private native long nativeStart(FileDescriptor fd, int sampleRateInHz, int channelCount, int aacBitRate,
            boolean threeGpp, int maxDurationMs, long maxFileSize);

    /** Stops: the last units and the file's end written, the microphone stopped. 0, or a negative errno. */
    private native int nativeStop(long handle);

    /** Ends a recording that was not stopped; the file has what was recorded so far. */
    private native void nativeRelease(long handle);

    /** Leaves the microphone out of the file, or takes it again. */
    private native int nativePause(long handle, boolean paused);

    /** The largest absolute sample since the last call, 0 at the first. */
    private native int nativeMaxAmplitude(long handle);

    /** @hide As AOSP's: a source's name for the logs. */
    public static final String toLogFriendlyAudioSource(int source) {
        switch (source) {
            case AudioSource.DEFAULT:
                return "DEFAULT";
            case AudioSource.MIC:
                return "MIC";
            case AudioSource.VOICE_UPLINK:
                return "VOICE_UPLINK";
            case AudioSource.VOICE_DOWNLINK:
                return "VOICE_DOWNLINK";
            case AudioSource.VOICE_CALL:
                return "VOICE_CALL";
            case AudioSource.CAMCORDER:
                return "CAMCORDER";
            case AudioSource.VOICE_RECOGNITION:
                return "VOICE_RECOGNITION";
            case AudioSource.VOICE_COMMUNICATION:
                return "VOICE_COMMUNICATION";
            case AudioSource.REMOTE_SUBMIX:
                return "REMOTE_SUBMIX";
            case AudioSource.UNPROCESSED:
                return "UNPROCESSED";
            case AudioSource.ECHO_REFERENCE:
                return "ECHO_REFERENCE";
            case AudioSource.VOICE_PERFORMANCE:
                return "VOICE_PERFORMANCE";
            case AudioSource.RADIO_TUNER:
                return "RADIO_TUNER";
            case AudioSource.HOTWORD:
                return "HOTWORD";
            case AudioSource.ULTRASOUND:
                return "ULTRASOUND";
            case AudioSource.AUDIO_SOURCE_INVALID:
                return "AUDIO_SOURCE_INVALID";
            default:
                return "unknown source " + source;
        }
    }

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

    /** @hide */
    public @interface OutputFormatValues {
    }

    /** @hide */
    public @interface VideoEncoderValues {
    }

    /** @hide */
    public @interface AudioEncoderValues {
    }
}
