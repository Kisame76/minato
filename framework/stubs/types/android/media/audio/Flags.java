package android.media.audio;

/**
 * Compile-only stub (ADR-0039 b3.5a), never in framework.jar: PackageManager's and LoudnessCodecController's
 * @FlaggedApi name these flags of the media module, whose aconfig declarations tools/aconfig-flags.py does not read;
 * constants, so no class names this one at run time.
 */
public final class Flags {
    public static final String FLAG_FEATURE_SPATIAL_AUDIO_HEADTRACKING_LOW_LATENCY =
            "android.media.audio.feature_spatial_audio_headtracking_low_latency";
    public static final String FLAG_LOUDNESS_CONFIGURATOR_API = "android.media.audio.loudness_configurator_api";
}
