// The written part of MediaRecorder, which tools/managergen joins with the API's methods: recording the microphone,
// what the app draws into the recorder's surface, or both to a file, AAC-LC and H.264 in MPEG-4 or 3GPP, over the
// natives of android_media_MediaRecorder.cpp (ours: libmediandk's encoders and muxer, fed from an input stream of
// libaaudio, which needs RECORD_AUDIO's runtime grant, and from the video encoder's input surface). The states, checks
// and exceptions are AOSP's at android-15.0.0_r1: the Java class's (the output file, kept as a path, a File or a
// descriptor until prepare opens it), its JNI's (an argument out of range is IllegalArgumentException; an invalid state
// is IllegalStateException without a message; any other failure the call's own exception with "<call> failed."), the
// client's state machine (libmedia's mediarecorder.cpp: idle, initialized, data source configured, prepared, recording,
// and the error state after a failed call) and the service's permission checks (setAudioSource without RECORD_AUDIO's
// grant and a camera as the source without CAMERA's fail; a remote submix or the radio tuner needs a system
// permission). One call at a time, as under the service's lock: a release waits for a stop on another thread. The
// limits (setMaxDuration, setMaxFileSize) end the recording's input as MPEG4Writer's do and tell the OnInfoListener.
// A camera as the source is the legacy Camera of setCamera, which its app has unlocked, or without one camera 0,
// opened for the recording and shown on setPreviewDisplay's surface; the camera is set up at the start, not at prepare,
// as StagefrightRecorder does, and draws into the video encoder's input surface (camera_recording.h).
// Not written, so logged once: the OnErrorListener, routing, metrics and the next output file. Every output format and
// encoder other than MPEG-4 or 3GPP with H.264 and AAC fails at prepare, as Android's does for a combination it cannot
// record. The hidden members are those the taken AOSP files call (AudioAttributes and AudioRecordingConfiguration name
// a source; EncoderProfiles names the annotations).
import android.Manifest;
import android.content.pm.PackageManager;
import android.hardware.Camera;
import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.view.Surface;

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
    private static final int VIDEO_SOURCE_LIST_END = VideoSource.SURFACE + 1;
    private static final int VIDEO_ENCODER_LIST_END = VideoEncoder.AV1 + 1;
    /** The output formats that no video goes into, from the first to before the last. */
    private static final int OUTPUT_FORMAT_AUDIO_ONLY_START = OutputFormat.AMR_NB;
    private static final int OUTPUT_FORMAT_AUDIO_ONLY_END = OutputFormat.AAC_ADTS + 1;

    private static final int DEFAULT_FRAME_RATE = 30;
    /**
     * What a camera's recording is clipped to, as media_profiles.xml bounds Android's H.264 encoder: the sizes of
     * camera_parameters.h's kVideoBounds, and the frame rates between a phone's usual least and the cameras' most.
     */
    private static final int MIN_CAMERA_FRAME_RATE = 15;
    private static final int MAX_CAMERA_FRAME_RATE = 30;
    private static final int MIN_CAMERA_WIDTH = 176;
    private static final int MAX_CAMERA_WIDTH = 1920;
    private static final int MIN_CAMERA_HEIGHT = 144;
    private static final int MAX_CAMERA_HEIGHT = 1080;
    /** StagefrightRecorder's kMaxHighSpeedFps. */
    private static final int MAX_FRAME_RATE = 1000;

    private final android.content.Context mContext;
    private int mState = STATE_IDLE;
    private boolean mAudioSourceSet;
    private boolean mAudioEncoderSet;
    private boolean mVideoSourceSet;
    private boolean mVideoEncoderSet;
    private boolean mOutputFileSet;
    private int mOutputFormat = OutputFormat.DEFAULT;
    private int mAudioEncoder = AudioEncoder.DEFAULT;
    /** StagefrightRecorder's defaults: 8 kHz, mono; a bit rate of 0 is the encoder's own. */
    private int mSampleRate = 8000;
    private int mChannels = 1;
    private int mBitRate;
    private int mVideoSource = VideoSource.DEFAULT;
    private int mVideoEncoder = VideoEncoder.DEFAULT;
    /** StagefrightRecorder's defaults: 176x144 at 192 kbit/s; the frame rate is the lowest camcorder profile's. */
    private int mVideoWidth = 176;
    private int mVideoHeight = 144;
    private int mVideoFrameRate = DEFAULT_FRAME_RATE;
    private int mVideoBitRate = 192000;
    private int mVideoProfile = -1;
    private int mVideoLevel = -1;
    private int mOrientation;
    /** Frames a second of the pictures' times; 0 without setCaptureRate. */
    private double mCaptureRate;
    /** Latitude and longitude. */
    private float[] mLocation;
    private Surface mPersistentSurface;
    /** setCamera's, for the next start; setPreviewDisplay's. */
    private Camera mCamera;
    private Surface mPreviewDisplay;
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
    /** The native recording and its camera's side, each 0 when none runs. */
    private long mNative;
    private long mNativeCamera;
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

    public synchronized void setVideoSource(int video_source) throws IllegalStateException {
        if (video_source < VideoSource.DEFAULT || video_source >= VIDEO_SOURCE_LIST_END) {
            throw new IllegalArgumentException("Invalid video source");
        }
        alive();
        if (mVideoSourceSet) {
            throw new IllegalStateException();
        }
        if (mState == STATE_IDLE) {
            mState = STATE_INITIALIZED;  // the client's init()
        }
        if ((mState & STATE_INITIALIZED) == 0) {
            throw new IllegalStateException();
        }
        if (video_source != VideoSource.SURFACE
                && mContext.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            // The service answers PERMISSION_DENIED; the client keeps the error state.
            mState = STATE_ERROR;
            throw new RuntimeException("setVideoSource failed.");
        }
        mVideoSource = video_source;
        mVideoSourceSet = true;
    }

    public synchronized void setOutputFormat(int outputFormat) throws IllegalStateException {
        if (outputFormat < OutputFormat.DEFAULT || outputFormat >= OUTPUT_FORMAT_LIST_END) {
            throw new IllegalArgumentException("Invalid output format");
        }
        alive();
        if ((mState & STATE_INITIALIZED) == 0 || (mVideoSourceSet && outputFormat >= OUTPUT_FORMAT_AUDIO_ONLY_START
                && outputFormat < OUTPUT_FORMAT_AUDIO_ONLY_END)) {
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

    public synchronized void setVideoEncoder(int video_encoder) throws IllegalStateException {
        if (video_encoder < VideoEncoder.DEFAULT || video_encoder >= VIDEO_ENCODER_LIST_END) {
            throw new IllegalArgumentException("Invalid video encoder");
        }
        alive();
        if (mVideoEncoderSet) {
            throw new IllegalStateException();
        }
        videoConfigured();
        mVideoEncoder = video_encoder;
        mVideoEncoderSet = true;
    }

    /** The client's check of the video calls: after setOutputFormat, before prepare, and with a video source. */
    private void videoConfigured() {
        if (!mVideoSourceSet || (mState & STATE_DATASOURCE_CONFIGURED) == 0) {
            throw new IllegalStateException();
        }
    }

    public synchronized void setVideoSize(int width, int height) throws IllegalStateException {
        alive();
        if (width <= 0 || height <= 0) {
            throw new IllegalArgumentException("invalid video size");
        }
        videoConfigured();
        mVideoWidth = width;
        mVideoHeight = height;
    }

    public synchronized void setVideoFrameRate(int rate) throws IllegalStateException {
        if (rate <= 0) {
            throw new IllegalArgumentException("invalid frame rate");
        }
        alive();
        videoConfigured();
        if (rate > MAX_FRAME_RATE) {
            mState = STATE_ERROR;
            throw new RuntimeException("setVideoFrameRate failed.");
        }
        mVideoFrameRate = rate;
    }

    public synchronized void setVideoEncodingBitRate(int bitRate) {
        if (bitRate <= 0) {
            throw new IllegalArgumentException("Video encoding bit rate is not positive");
        }
        parameter();
        mVideoBitRate = bitRate;
    }

    public synchronized void setVideoEncodingProfileLevel(int profile, int level) {
        if (profile < 0) {
            throw new IllegalArgumentException("Video encoding profile is not positive");
        }
        if (level < 0) {
            throw new IllegalArgumentException("Video encoding level is not positive");
        }
        parameter();
        mVideoProfile = profile;
        mVideoLevel = level;
    }

    /** As AOSP's: each of the profile's values with its own call. */
    public void setAudioProfile(EncoderProfiles.AudioProfile profile) {
        setAudioEncodingBitRate(profile.getBitrate());
        setAudioChannels(profile.getChannels());
        setAudioSamplingRate(profile.getSampleRate());
        setAudioEncoder(profile.getCodec());
    }

    public void setVideoProfile(EncoderProfiles.VideoProfile profile) {
        setVideoFrameRate(profile.getFrameRate());
        setVideoSize(profile.getWidth(), profile.getHeight());
        setVideoEncodingBitRate(profile.getBitrate());
        setVideoEncoder(profile.getCodec());
        if (profile.getProfile() >= 0) {
            setVideoEncodingProfileLevel(profile.getProfile(), 0);
        }
    }

    /** Time lapse or slow motion: the pictures' times are of {@code fps}, and play at the video's frame rate. */
    public synchronized void setCaptureRate(double fps) {
        parameter();
        if (!(fps >= 1.0 / 86400)) {
            throw new RuntimeException("setParameter failed.");  // StagefrightRecorder: less than a frame a day
        }
        mCaptureRate = fps;
    }

    public synchronized void setOrientationHint(int degrees) {
        if (degrees != 0 && degrees != 90 && degrees != 180 && degrees != 270) {
            throw new IllegalArgumentException("Unsupported angle: " + degrees);
        }
        parameter();
        mOrientation = degrees;
    }

    public synchronized void setLocation(float latitude, float longitude) {
        final int latitudex10000 = (int) (latitude * 10000 + 0.5);
        final int longitudex10000 = (int) (longitude * 10000 + 0.5);
        if (latitudex10000 > 900000 || latitudex10000 < -900000) {
            throw new IllegalArgumentException("Latitude: " + latitude + " out of range.");
        }
        if (longitudex10000 > 1800000 || longitudex10000 < -1800000) {
            throw new IllegalArgumentException("Longitude: " + longitude + " out of range");
        }
        parameter();
        mLocation = new float[] {latitude, longitude};
    }

    /** Where the camera shows its preview, from the start on; a surface source has no use for it. */
    public void setPreviewDisplay(Surface sv) {
        mPreviewDisplay = sv;
    }

    /** The camera to record from, which the app unlocks before the start; for one recording. */
    @Deprecated
    public synchronized void setCamera(Camera c) {
        if (c == null) {
            throw new NullPointerException("camera object is a NULL pointer");
        }
        nativeCheckCamera(c);
        alive();
        if (mState != STATE_IDLE) {
            throw new IllegalStateException();
        }
        mCamera = c;
    }

    /** As AOSP's: each of the profile's values with its own call, a time lapse's without the sound's. */
    public void setProfile(CamcorderProfile profile) {
        setOutputFormat(profile.fileFormat);
        setVideoFrameRate(profile.videoFrameRate);
        setVideoSize(profile.videoFrameWidth, profile.videoFrameHeight);
        setVideoEncodingBitRate(profile.videoBitRate);
        setVideoEncoder(profile.videoCodec);
        if (profile.quality < CamcorderProfile.QUALITY_TIME_LAPSE_LOW
                || profile.quality > CamcorderProfile.QUALITY_TIME_LAPSE_QVGA) {
            setAudioEncodingBitRate(profile.audioBitRate);
            setAudioChannels(profile.audioChannels);
            setAudioSamplingRate(profile.audioSampleRate);
            setAudioEncoder(profile.audioCodec);
        }
    }

    public synchronized void setInputSurface(Surface surface) {
        if (!(surface instanceof MediaCodec.PersistentSurface)) {
            throw new IllegalArgumentException("not a PersistentSurface");
        }
        alive();
        if ((mState & (STATE_PREPARED | STATE_RECORDING)) != 0) {
            throw new IllegalStateException();
        }
        mPersistentSurface = surface;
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

    /** From prepare to stop, a surface source's input surface, but for a persistent one, which the app has. */
    public synchronized Surface getSurface() {
        alive();
        final Surface surface = mNative != 0 ? nativeGetSurface(mNative) : null;
        if (surface == null) {
            throw new IllegalStateException("failed to get surface");
        }
        return surface;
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
        if (mPreviewDisplay != null) {
            if (!mPreviewDisplay.isValid()) {
                throw new IOException("invalid preview surface");
            }
            if ((mState & STATE_DATASOURCE_CONFIGURED) == 0 || !mVideoSourceSet) {
                throw new IllegalStateException();  // the client's setPreviewSurface
            }
        }
        if ((mState & STATE_DATASOURCE_CONFIGURED) == 0 || mAudioSourceSet != mAudioEncoderSet
                || mVideoSourceSet != mVideoEncoderSet) {
            throw new IllegalStateException();
        }
        // StagefrightRecorder takes DEFAULT as THREE_GPP, and H.264 for a default video encoder.
        final boolean container = mOutputFormat == OutputFormat.MPEG_4 || mOutputFormat == OutputFormat.THREE_GPP
                || mOutputFormat == OutputFormat.DEFAULT;
        final boolean audio = !mAudioSourceSet || mAudioEncoder == AudioEncoder.AAC;
        final boolean video = !mVideoSourceSet || mVideoEncoder == VideoEncoder.H264
                || mVideoEncoder == VideoEncoder.DEFAULT;
        if (!container || !audio || !video || (!mAudioSourceSet && !mVideoSourceSet)) {
            Log.w(TAG, "Minato records H.264 and AAC in MPEG-4 or 3GPP only: output format " + mOutputFormat
                    + ", video encoder " + mVideoEncoder + ", audio encoder " + mAudioEncoder
                    + (mAudioSourceSet || mVideoSourceSet ? "" : ", no source"));
            mState = STATE_ERROR;
            throw new IOException("prepare failed.");
        }
        // With a surface source StagefrightRecorder makes the encoders here, for getSurface, else at the start.
        if (mVideoSourceSet && mVideoSource == VideoSource.SURFACE && !makeRecording()) {
            mState = STATE_ERROR;
            throw new IOException("prepare failed.");
        }
        mState = STATE_PREPARED;
    }

    /** The native recording of the parameters; false for what an encoder refuses. */
    private boolean makeRecording() {
        final int[] video = !mVideoSourceSet ? null : new int[] {mVideoWidth, mVideoHeight, mVideoFrameRate,
                mVideoBitRate, mVideoProfile, mVideoLevel, mOrientation};
        // A time lapse has no sound.
        final int[] audio = !mAudioSourceSet || (mVideoSourceSet && mCaptureRate > 0 && mCaptureRate < mVideoFrameRate)
                ? null : new int[] {mSampleRate, mChannels, mBitRate};
        mNative = nativePrepare(mOutput, mOutputFormat != OutputFormat.MPEG_4, mMaxDurationMs, mMaxFileSize, audio,
                video, mCaptureRate, mPersistentSurface, mLocation);
        return mNative != 0;
    }

    public synchronized void start() throws IllegalStateException {
        alive();
        if ((mState & STATE_PREPARED) == 0) {
            throw new IllegalStateException();
        }
        final boolean camera = mVideoSourceSet && mVideoSource != VideoSource.SURFACE;
        if (camera) {
            if (mCaptureRate <= 0) {
                // StagefrightRecorder's checkVideoEncoderCapabilities, for a camera's normal recording alone.
                mVideoFrameRate = Math.max(MIN_CAMERA_FRAME_RATE, Math.min(mVideoFrameRate, MAX_CAMERA_FRAME_RATE));
                mVideoWidth = Math.max(MIN_CAMERA_WIDTH, Math.min(mVideoWidth, MAX_CAMERA_WIDTH));
                mVideoHeight = Math.max(MIN_CAMERA_HEIGHT, Math.min(mVideoHeight, MAX_CAMERA_HEIGHT));
            }
            mNativeCamera = nativeTakeCamera(mCamera, mVideoWidth, mVideoHeight, mVideoFrameRate, mPreviewDisplay);
            mCamera = null;
        }
        int status = (camera && mNativeCamera == 0) || (mNative == 0 && !makeRecording()) ? -1 : 0;
        // The camera first: it can take more than a second to start, which would be sound without a picture in the
        // file. The encoder leaves out the pictures from before nativeStart.
        if (status == 0 && camera && !nativeStartCamera(mNativeCamera, mNative)) {
            nativeRelease(mNative);
            status = -1;
        }
        if (status == 0) {
            status = nativeStart(mNative);
        }
        if (status != 0) {
            // No grant, a rate or channels the encoder refuses, or no encoder: Android's start failure.
            mNative = 0;
            endCamera();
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
        endCamera();
        if (status < 0) {
            Log.e(TAG, "stop failed: " + status);
            mState = STATE_ERROR;
            throw new RuntimeException("stop failed.");
        }
        cleanUp();
        mPersistentSurface = null;
        mState = STATE_IDLE;
    }

    /** What the microphone hears and the surface gets until resume is not in the file; a second one changes nothing. */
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
        endCamera();
        if (mEventHandler != null) {
            mEventHandler.removeCallbacksAndMessages(null);  // as AOSP's: no news of the recording that is gone
        }
        cleanUp();
        mLastAmplitude = 0;
        // StagefrightRecorder's reset: the parameters back to their defaults.
        mSampleRate = 8000;
        mChannels = 1;
        mBitRate = 0;
        mVideoWidth = 176;
        mVideoHeight = 144;
        mVideoFrameRate = DEFAULT_FRAME_RATE;
        mVideoBitRate = 192000;
        mVideoProfile = -1;
        mVideoLevel = -1;
        mOrientation = 0;
        mCaptureRate = 0;
        mLocation = null;
        mPersistentSurface = null;
        mMaxDurationMs = 0;
        mMaxFileSize = 0;
        mState = STATE_IDLE;
    }

    public synchronized void release() {
        if (mNative != 0) {
            nativeRelease(mNative);
            mNative = 0;
        }
        endCamera();
        mCamera = null;
        cleanUp();
        mReleased = true;
    }

    /** A recorder that its app forgot closes the microphone and its file, as AOSP's native_finalize. */
    @Override
    protected void finalize() {
        release();
    }

    public static final int getAudioSourceMax() {
        return AudioSource.VOICE_PERFORMANCE;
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

    /** The recording's end for its camera, whose preview goes on, once the encoder takes no more pictures. */
    private void endCamera() {
        if (mNativeCamera != 0) {
            nativeEndCamera(mNativeCamera);
            mNativeCamera = 0;
        }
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
        mVideoSourceSet = false;
        mVideoEncoderSet = false;
        mVideoSource = VideoSource.DEFAULT;
        mVideoEncoder = VideoEncoder.DEFAULT;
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

    /**
     * Makes the encoders and the file at {@code fd}: a handle, or 0 for what they refuse. {@code audio} is null or the
     * rate, the channels and the bit rate; {@code video} null or the width, the height, the frame rate, the bit rate,
     * the profile, the level (each -1 for the encoder's) and the rotation.
     */
    private native long nativePrepare(FileDescriptor fd, boolean threeGpp, int maxDurationMs, long maxFileSize,
            int[] audio, int[] video, double captureRate, Surface persistent, float[] location);

    /** The video encoder's input surface; null for none or a persistent one. */
    private native Surface nativeGetSurface(long handle);

    /** Throws a released camera's RuntimeException. */
    private static native void nativeCheckCamera(Camera camera);

    /**
     * Sets {@code camera} up, or for null camera 0, opened for the recording: a number for the calls below, or 0 when
     * it is not unlocked, does not open or lacks the size or the rate. {@code preview} may be null.
     */
    private static native long nativeTakeCamera(Camera camera, int width, int height, int frameRate, Surface preview);

    /** The camera's pictures into the recording from now on; false when the camera refuses it. */
    private static native boolean nativeStartCamera(long camera, long handle);

    /** The camera without the recording. */
    private static native void nativeEndCamera(long camera);

    /** Opens the microphone and records: 0, or a negative errno, with which the handle is gone. */
    private native int nativeStart(long handle);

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
