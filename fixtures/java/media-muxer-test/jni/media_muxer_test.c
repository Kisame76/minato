// media-muxer-test's part on the NDK's AMediaMuxer: what each call answers for right and wrong arguments, a file of
// two tracks (ndk.mp4) and one whose muxer is deleted without a stop (ndk-deleted.mp4). The app logs the answers and
// reads both files.
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <media/NdkMediaMuxer.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char text[8192];
static size_t length;

static void say(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    length += (size_t)vsnprintf(text + length, sizeof text - length, format, arguments);
    va_end(arguments);
    if (length > sizeof text - 1) length = sizeof text - 1;
}

// Since API 31, two more than the app is built for.
static ssize_t (*track_count)(AMediaMuxer *);
static AMediaFormat *(*track_format)(AMediaMuxer *, size_t);

static AMediaFormat *video(const void *sps, size_t sps_size, const void *pps, size_t pps_size) {
    AMediaFormat *format = AMediaFormat_new();
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, 320);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, 180);
    AMediaFormat_setBuffer(format, "csd-0", sps, sps_size);
    AMediaFormat_setBuffer(format, "csd-1", pps, pps_size);
    return format;
}

static AMediaFormat *audio(void) {
    static const uint8_t config[] = {0x11, 0x90};
    AMediaFormat *format = AMediaFormat_new();
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, 48000);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, 2);
    AMediaFormat_setBuffer(format, "csd-0", config, sizeof config);
    return format;
}

static media_status_t put(AMediaMuxer *muxer, size_t track, const uint8_t *data, int32_t offset, int32_t size,
                          int64_t time, uint32_t flags) {
    const AMediaCodecBufferInfo info = {offset, size, time, flags};
    return AMediaMuxer_writeSampleData(muxer, track, data, &info);
}

JNIEXPORT jstring JNICALL Java_io_github_kisame76_minato_test_mediamuxer_MuxerApplication_ndk(
        JNIEnv *env, jclass type, jstring folder, jbyteArray sps, jbyteArray pps) {
    (void)type;
    static const uint8_t frame[] = {9, 9, 0, 0, 0, 1, 0x65, 1, 2, 3, 4, 5, 6, 7, 8};
    static const uint8_t sound[] = {1, 2, 3, 4, 5, 6};
    char path[512];
    length = 0;
    const char *name = (*env)->GetStringUTFChars(env, folder, NULL);
    jbyte *first = (*env)->GetByteArrayElements(env, sps, NULL), *second = (*env)->GetByteArrayElements(env, pps, NULL);
    AMediaFormat *picture = video(first, (size_t)(*env)->GetArrayLength(env, sps), second,
                                  (size_t)(*env)->GetArrayLength(env, pps));
    AMediaFormat *voice = audio();
    void *library = dlopen("libmediandk.so", RTLD_NOW);
    track_count = (ssize_t (*)(AMediaMuxer *))dlsym(library, "AMediaMuxer_getTrackCount");
    track_format = (AMediaFormat *(*)(AMediaMuxer *, size_t))dlsym(library, "AMediaMuxer_getTrackFormat");
    if (track_count == NULL || track_format == NULL) return (*env)->NewStringUTF(env, "no AMediaMuxer_getTrackCount");

    snprintf(path, sizeof path, "%s/ndk.mp4", name);
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    const int reading = open(path, O_RDONLY | O_CLOEXEC);
    say("new without a descriptor: %s\n", AMediaMuxer_new(-1, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4) ? "a muxer" : "null");
    say("new for reading: %s\n", AMediaMuxer_new(reading, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4) ? "a muxer" : "null");
    say("new of format 9: %s\n", AMediaMuxer_new(fd, (OutputFormat)9) ? "a muxer" : "null");
    close(reading);
    AMediaMuxer *muxer = AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
    say("new: %s\n", muxer != NULL ? "a muxer" : "null");
    close(fd);  // the muxer has its own
    if (muxer == NULL) return (*env)->NewStringUTF(env, text);
    say("location: %d, latitude 91: %d\n", AMediaMuxer_setLocation(muxer, -33.8568f, 151.2153f),
        AMediaMuxer_setLocation(muxer, 91, 0));
    say("orientation 270: %d, 45: %d\n", AMediaMuxer_setOrientationHint(muxer, 270),
        AMediaMuxer_setOrientationHint(muxer, 45));
    AMediaFormat *bare = AMediaFormat_new();
    say("a track without a type: %zd\n", AMediaMuxer_addTrack(muxer, bare));
    AMediaFormat_setString(bare, AMEDIAFORMAT_KEY_MIME, "audio/x-minato");
    AMediaFormat_setInt32(bare, AMEDIAFORMAT_KEY_SAMPLE_RATE, 48000);
    AMediaFormat_setInt32(bare, AMEDIAFORMAT_KEY_CHANNEL_COUNT, 2);
    say("a track of another type: %zd\n", AMediaMuxer_addTrack(muxer, bare));
    AMediaFormat_delete(bare);
    say("a write before start: %d, stop: %d\n", put(muxer, 0, frame, 2, 13, 0, 1), AMediaMuxer_stop(muxer));
    const ssize_t one = AMediaMuxer_addTrack(muxer, picture), two = AMediaMuxer_addTrack(muxer, voice);
    say("tracks %zd and %zd of %zd\n", one, two, track_count(muxer));
    AMediaFormat *given = track_format(muxer, 1);
    const char *mime = NULL;
    say("track 1's format: %s\n", given != NULL && AMediaFormat_getString(given, "mime", &mime) ? mime : "none");
    if (given != NULL) AMediaFormat_delete(given);
    say("track 2's format: %s\n", track_format(muxer, 2) != NULL ? "one" : "null");
    say("start: %d, again: %d\n", AMediaMuxer_start(muxer), AMediaMuxer_start(muxer));
    say("a track after start: %zd, orientation: %d\n", AMediaMuxer_addTrack(muxer, voice),
        AMediaMuxer_setOrientationHint(muxer, 0));
    say("track 7: %d\n", put(muxer, 7, frame, 2, 13, 0, 1));
    say("frames: %d %d, sounds: %d %d\n", put(muxer, 0, frame, 2, 13, 0, 1), put(muxer, 0, frame, 2, 9, 33333, 0),
        put(muxer, 1, sound, 0, 6, 0, 0), put(muxer, 1, sound, 1, 5, 21333, 0));
    say("stop: %d, again: %d\n", AMediaMuxer_stop(muxer), AMediaMuxer_stop(muxer));
    say("track count after stop: %zd\n", track_count(muxer));
    say("delete: %d\n", AMediaMuxer_delete(muxer));

    snprintf(path, sizeof path, "%s/ndk-deleted.mp4", name);
    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    muxer = AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_THREE_GPP);
    close(fd);
    if (muxer != NULL) {
        AMediaMuxer_addTrack(muxer, voice);
        say("start: %d, sound: %d", AMediaMuxer_start(muxer), put(muxer, 0, sound, 0, 6, 0, 0));
        say(", delete without a stop: %d\n", AMediaMuxer_delete(muxer));
    }
    AMediaFormat_delete(picture);
    AMediaFormat_delete(voice);
    (*env)->ReleaseByteArrayElements(env, sps, first, JNI_ABORT);
    (*env)->ReleaseByteArrayElements(env, pps, second, JNI_ABORT);
    (*env)->ReleaseStringUTFChars(env, folder, name);
    return (*env)->NewStringUTF(env, text);
}
