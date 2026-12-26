package android.media;

import android.content.Context;
import android.content.res.Resources;
import android.content.res.XmlResourceParser;
import android.os.Environment;
import android.os.Handler;
import android.os.HandlerThread;
import android.provider.Settings;
import android.util.Log;

import com.android.internal.util.XmlUtils;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * Ours: the UI's sound effects in the app's process, which AudioManager.playSoundEffect plays
 * where Android's audio service plays them with its SoundEffectsHelper. Its rules at android-15.0.0_r1 [read]:
 *  - a SoundPool of 4 streams with sonification attributes, loaded with every file of framework-res's
 *    xml/audio_assets.xml (version 1.0, each asset's id the name of an FX_ constant of AudioManager), Effect_Tick.ogg
 *    for an effect the file does not name;
 *  - each file from /product/media/audio/ui, else /system/media/audio/ui; a file SoundPool rejects logs "SoundPool
 *    could not load file: <path>" and its effects stay silent;
 *  - a file that fails to decode, or a load that takes over 15 seconds, unloads them all ("onLoadSoundEffects(),
 *    Error while loading samples"), and a later play loads them again;
 *  - the volume: a negative one is config_soundEffectVolumeDb's (-6 dB), else the one given;
 *  - loadSoundEffects waits for the load, up to 3 times 5 seconds (AudioService's LoadSoundEffectReply).
 * Where they differ (named): Android's service loads them when the system starts and plays an effect whose file is
 * not loaded yet through a MediaPlayer; here the first touch on a window with a clickable view (preload, from
 * ViewRootImpl) or the first play loads them, and a play before the load ends waits for it (the last 4 only).
 * Three seconds after the last play the pool goes, as AudioFlinger puts an idle output into standby after three
 * seconds: an open SoundPool keeps its output stream, and so iOS's audio engine, running. All of it runs on a thread
 * of its own, as the service's handler runs it away from the caller, never on the app's main thread.
 */
final class SoundEffects {
    private static final String TAG = "AS.SfxHelper";
    private static final int NUM_SOUNDPOOL_CHANNELS = 4;
    private static final String SOUND_EFFECTS_PATH = "/media/audio/ui/";
    private static final String ASSET_FILE_VERSION = "1.0";
    private static final String DEFAULT_FILE = "Effect_Tick.ogg";
    private static final long LOAD_TIMEOUT_MS = 15000;
    private static final long REPLY_TIMEOUT_MS = 3 * 5000;
    private static final long IDLE_MS = 3000;

    private static SoundEffects sInstance;

    private final Context mContext;
    private final Handler mHandler;
    /** The file of each effect, by AudioManager's FX_ number. */
    private final String[] mEffectFiles = new String[AudioManager.NUM_SOUND_EFFECTS];
    /** The files, each once, with the pool's sample of each (0: rejected) and whether it has loaded. */
    private final List<String> mFiles = new ArrayList<>();
    private int[] mSamples;
    private boolean[] mLoaded;
    private SoundPool mSoundPool;
    /** While a load runs: the callers of loadSoundEffects that wait for its end. */
    private List<CountDownLatch> mLoading;
    /** Plays asked for while the load runs: the file's index and the volume, played at its end. */
    private final List<float[]> mWaiting = new ArrayList<>();
    /** The files SoundPool rejected, logged once each: a later load after the idle unload says nothing new. */
    private final List<String> mRejected = new ArrayList<>();
    private final Runnable mLoadTimeout = () -> loaded(false);
    private final Runnable mIdle = this::onUnload;

    static synchronized SoundEffects get(Context context) {
        if (sInstance == null) {
            sInstance = new SoundEffects(context.getApplicationContext() != null
                    ? context.getApplicationContext() : context);
        }
        return sInstance;
    }

    private SoundEffects(Context context) {
        mContext = context;
        HandlerThread thread = new HandlerThread("SoundEffects");
        thread.start();
        mHandler = new Handler(thread.getLooper());
    }

    /** AudioManager.loadSoundEffects: loads them and waits for the end of the load. */
    void load() {
        CountDownLatch done = new CountDownLatch(1);
        mHandler.post(() -> onLoad(done));
        try {
            done.await(REPLY_TIMEOUT_MS, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Log.w(TAG, "Interrupted while waiting sound pool loaded.");
        }
    }

    void unload() {
        mHandler.post(this::onUnload);
    }

    void play(int effect, float volume) {
        mHandler.post(() -> onPlay(effect, volume));
    }

    /**
     * A touch's DOWN on a window with a clickable view: the load starts now, while sound_effects_enabled is on, and
     * a silent play of the click opens the pool's output, so that the UP's click sounds at once.
     */
    void preload() {
        mHandler.post(() -> {
            if (Settings.System.getInt(mContext.getContentResolver(), Settings.System.SOUND_EFFECTS_ENABLED, 0) != 0) {
                onPlay(AudioManager.FX_KEY_CLICK, 0.0f);
            }
        });
    }

    private void onLoad(CountDownLatch done) {
        if (mLoading != null) {
            if (done != null) {
                mLoading.add(done);
            }
            return;
        }
        if (mSoundPool != null) {
            if (done != null) {
                done.countDown();
            }
            return;
        }
        loadAssets();
        mSoundPool = new SoundPool.Builder()
                .setMaxStreams(NUM_SOUNDPOOL_CHANNELS)
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_ASSISTANCE_SONIFICATION)
                        .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                        .build())
                .build();
        final SoundPool pool = mSoundPool;
        mLoading = new ArrayList<>();
        if (done != null) {
            mLoading.add(done);
        }
        mSoundPool.setOnLoadCompleteListener((soundPool, sampleId, status) -> mHandler.post(() -> {
            if (soundPool == pool && mSoundPool == pool && mLoading != null) {
                onLoadComplete(sampleId, status);
            }
        }));
        mSamples = new int[mFiles.size()];
        mLoaded = new boolean[mFiles.size()];
        int toLoad = 0;
        for (int i = 0; i < mFiles.size(); i++) {
            String path = path(mFiles.get(i));
            mSamples[i] = mSoundPool.load(path, 0);
            if (mSamples[i] > 0) {
                toLoad++;
            } else if (!mRejected.contains(path)) {
                mRejected.add(path);
                Log.w(TAG, "SoundPool could not load file: " + path);
            }
        }
        if (toLoad > 0) {
            mHandler.postDelayed(mLoadTimeout, LOAD_TIMEOUT_MS);
        } else {
            loaded(true);
        }
    }

    /** AOSP's SoundPoolLoader.onLoadComplete: the load ends with the last file, or at the first that fails. */
    private void onLoadComplete(int sampleId, int status) {
        int file = -1;
        for (int i = 0; i < mFiles.size(); i++) {
            if (mSamples[i] == sampleId) {
                file = i;
            }
        }
        if (status != 0) {
            Log.w(TAG, "onLoadSoundEffects(), Error " + status + " while loading sample "
                    + (file >= 0 ? path(mFiles.get(file)) : "with unknown sample ID " + sampleId));
            loaded(false);
            return;
        }
        if (file >= 0) {
            mLoaded[file] = true;
        }
        for (int i = 0; i < mFiles.size(); i++) {
            if (mSamples[i] > 0 && !mLoaded[i]) {
                return;
            }
        }
        loaded(true);
    }

    /** The load's end: its waiters go on, and the plays that waited sound, or after a failure all of it goes. */
    private void loaded(boolean success) {
        if (mLoading == null) {
            return;
        }
        mHandler.removeCallbacks(mLoadTimeout);
        if (mSoundPool != null) {
            mSoundPool.setOnLoadCompleteListener(null);
        }
        for (CountDownLatch done : mLoading) {
            done.countDown();
        }
        mLoading = null;
        if (!success) {
            Log.w(TAG, "onLoadSoundEffects(), Error while loading samples");
            onUnload();
            return;
        }
        if (mRejected.size() < mFiles.size() || loadedCount() > 0) {
            Log.i(TAG, "Sound effects loaded: " + loadedCount() + " of " + mFiles.size() + " files");
        }
        for (float[] waiting : mWaiting) {
            int file = (int) waiting[0];
            if (mLoaded[file]) {
                mSoundPool.play(mSamples[file], waiting[1], waiting[1], 0, 0, 1.0f);
            }
        }
        mWaiting.clear();
        idleFromNow();
    }

    private void onUnload() {
        mHandler.removeCallbacks(mIdle);
        mWaiting.clear();
        if (mSoundPool == null) {
            return;
        }
        if (mLoading != null) {
            // As AOSP's: an unload during the load waits for its end, whose waiters still go on.
            mHandler.removeCallbacks(mLoadTimeout);
            mSoundPool.setOnLoadCompleteListener(null);
            for (CountDownLatch done : mLoading) {
                done.countDown();
            }
            mLoading = null;
        }
        mSoundPool.release();
        mSoundPool = null;
    }

    private void onPlay(int effect, float volume) {
        onLoad(null);
        if (mSoundPool == null) {
            return;  // the load failed at once
        }
        // AudioService hands the helper the volume in thousandths.
        float gain = volume < 0 ? (float) Math.pow(10, (float) Resources.getSystem().getInteger(
                com.android.internal.R.integer.config_soundEffectVolumeDb) / 20) : (int) (volume * 1000) / 1000.0f;
        int file = mFiles.indexOf(mEffectFiles[effect]);
        if (file >= 0 && mSamples[file] > 0) {
            if (mLoading == null) {
                if (mLoaded[file]) {
                    mSoundPool.play(mSamples[file], gain, gain, 0, 0, 1.0f);
                }
            } else {
                if (mWaiting.size() == NUM_SOUNDPOOL_CHANNELS) {
                    mWaiting.remove(0);
                }
                mWaiting.add(new float[] {file, gain});
            }
        }
        idleFromNow();
    }

    /** The idle unload from now; not for a pool without a loaded file, which opens no output and stays. */
    private void idleFromNow() {
        mHandler.removeCallbacks(mIdle);
        if (mLoading == null && loadedCount() > 0) {
            mHandler.postDelayed(mIdle, IDLE_MS);
        }
    }

    private int loadedCount() {
        int count = 0;
        for (boolean loaded : mLoaded) {
            count += loaded ? 1 : 0;
        }
        return count;
    }

    /** SoundEffectsHelper's: the product's folder first, else the system's. */
    private static String path(String file) {
        String path = Environment.getProductDirectory() + SOUND_EFFECTS_PATH + file;
        if (!new File(path).isFile()) {
            path = Environment.getRootDirectory() + SOUND_EFFECTS_PATH + file;
        }
        return path;
    }

    /** framework-res's audio_assets.xml, as SoundEffectsHelper reads it; Effect_Tick.ogg where it names nothing. */
    private void loadAssets() {
        if (!mFiles.isEmpty()) {
            return;
        }
        Arrays.fill(mEffectFiles, DEFAULT_FILE);
        mFiles.add(DEFAULT_FILE);
        try (XmlResourceParser parser = Resources.getSystem().getXml(com.android.internal.R.xml.audio_assets)) {
            XmlUtils.beginDocument(parser, "audio_assets");
            if (!ASSET_FILE_VERSION.equals(parser.getAttributeValue(null, "version"))) {
                return;
            }
            while (true) {
                XmlUtils.nextElement(parser);
                String element = parser.getName();
                if (element == null) {
                    break;
                }
                if (element.equals("group")) {
                    String name = parser.getAttributeValue(null, "name");
                    if (!"touch_sounds".equals(name)) {
                        Log.w(TAG, "Unsupported group name: " + name);
                    }
                } else if (element.equals("asset")) {
                    String id = parser.getAttributeValue(null, "id");
                    String file = parser.getAttributeValue(null, "file");
                    int fx;
                    try {
                        fx = AudioManager.class.getField(id).getInt(null);
                    } catch (ReflectiveOperationException e) {
                        Log.w(TAG, "Invalid sound ID: " + id);
                        continue;
                    }
                    if (fx < 0 || fx >= mEffectFiles.length) {
                        Log.w(TAG, "Invalid sound ID: " + id);
                        continue;
                    }
                    if (!mFiles.contains(file)) {
                        mFiles.add(file);
                    }
                    mEffectFiles[fx] = file;
                } else {
                    break;
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "audio assets file not found", e);
        }
    }
}
