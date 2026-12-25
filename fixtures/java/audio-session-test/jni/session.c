// audio-session-test's JNI part: the session an AAudio output stream gets for an asked-for session id
// (AAUDIO_SESSION_ID_ALLOCATE or AAUDIO_SESSION_ID_NONE), or the open's error.
#include <aaudio/AAudio.h>
#include <jni.h>

JNIEXPORT jint JNICALL Java_io_github_kisame76_minato_test_audiosession_SessionApplication_aaudioSession(
        JNIEnv *env, jclass cls, jint asked) {
    (void)env;
    (void)cls;
    AAudioStreamBuilder *builder = NULL;
    aaudio_result_t result = AAudio_createStreamBuilder(&builder);
    if (result != AAUDIO_OK) {
        return result;
    }
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSessionId(builder, asked);
    AAudioStream *stream = NULL;
    result = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (result != AAUDIO_OK) {
        return result;
    }
    const aaudio_session_id_t session = AAudioStream_getSessionId(stream);
    AAudioStream_close(stream);
    return session;
}
