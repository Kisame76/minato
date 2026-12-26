// glue-background-test (ADR-0069 step 4a): a NativeActivity on native_app_glue whose render loop runs on
// AChoreographer frame callbacks, as a game's does, and draws by the CPU into its window while it has one: the engine
// takes its own reference at APP_CMD_INIT_WINDOW and lets it go at APP_CMD_TERM_WINDOW. It logs with the tag
// "glue-background-test" what Android 15 logs the same way on every run:
// - the commands up to its finish;
// - "ready" once the first window took 30 frames after the focus came (HOME comes a second later);
// - at the return, the frames it posted while stopped: none, since the window goes before APP_CMD_STOP;
// - "drawing again" once the second window took 30 frames after the focus; then it finishes.
// What differs between runs goes to "glue-background-test-device": the frames posted between APP_CMD_PAUSE and
// APP_CMD_TERM_WINDOW, the frame callbacks while the window was gone (the loop keeps ticking) and failed locks.
#include <android/choreographer.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <stdint.h>
#include <string.h>

#include "android_native_app_glue.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "glue-background-test", __VA_ARGS__)
#define DEVICE(...) __android_log_print(ANDROID_LOG_INFO, "glue-background-test-device", __VA_ARGS__)

enum { kFrames = 30 };

static const char *const command_names[] = {
    "APP_CMD_INPUT_CHANGED", "APP_CMD_INIT_WINDOW", "APP_CMD_TERM_WINDOW", "APP_CMD_WINDOW_RESIZED",
    "APP_CMD_WINDOW_REDRAW_NEEDED", "APP_CMD_CONTENT_RECT_CHANGED", "APP_CMD_GAINED_FOCUS", "APP_CMD_LOST_FOCUS",
    "APP_CMD_CONFIG_CHANGED", "APP_CMD_LOW_MEMORY", "APP_CMD_START", "APP_CMD_RESUME", "APP_CMD_SAVE_STATE",
    "APP_CMD_PAUSE", "APP_CMD_STOP", "APP_CMD_DESTROY",
};

struct state {
    struct android_app *app;
    AChoreographer *choreographer;
    ANativeWindow *window;  // the engine's own reference, from APP_CMD_INIT_WINDOW to APP_CMD_TERM_WINDOW
    int windows;
    int posts;              // into the current window since the focus came
    int focused;
    int posts_while_stopped;  // between APP_CMD_STOP and APP_CMD_START
    int posts_after_pause;  // between APP_CMD_PAUSE and APP_CMD_TERM_WINDOW
    int paused;
    int stopped;
    int callbacks_without_window;
    int failed_locks;
    int finishing;
};

static void on_frame(int64_t time, void *data);

// One frame into the engine's window: its first rows filled, then posted. False when the lock failed.
static int draw(struct state *state) {
    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(state->window, &buffer, NULL) != 0) {
        ++state->failed_locks;
        return 0;
    }
    const int rows = buffer.height < 16 ? buffer.height : 16;
    const int bytes = buffer.format == WINDOW_FORMAT_RGB_565 ? 2 : 4;
    for (int row = 0; row < rows; ++row) {
        memset((uint8_t *)buffer.bits + (size_t)row * (size_t)buffer.stride * (size_t)bytes, state->posts & 0xff,
               (size_t)buffer.width * (size_t)bytes);
    }
    ANativeWindow_unlockAndPost(state->window);
    if (state->focused) ++state->posts;
    if (state->paused) ++state->posts_after_pause;
    if (state->stopped) ++state->posts_while_stopped;
    return 1;
}

static void on_frame(int64_t time, void *data) {
    (void)time;
    struct state *state = data;
    if (state->finishing) return;
    if (state->window == NULL) {
        ++state->callbacks_without_window;
    } else if (draw(state) && state->focused && state->posts == kFrames) {
        if (state->windows == 1) {
            LOG("ready");
        } else {
            LOG("drawing again");
            state->finishing = 1;
            LOG("ANativeActivity_finish");
            ANativeActivity_finish(state->app->activity);
            return;
        }
    }
    AChoreographer_postFrameCallback64(state->choreographer, on_frame, state);
}

static void on_command(struct android_app *app, int32_t command) {
    struct state *state = app->userData;
    if (!state->finishing && command >= 0 &&
        command < (int32_t)(sizeof command_names / sizeof command_names[0])) {
        LOG("%s", command_names[command]);
    }
    switch (command) {
        case APP_CMD_INIT_WINDOW:
            state->window = app->window;
            ANativeWindow_acquire(state->window);
            ++state->windows;
            break;
        case APP_CMD_TERM_WINDOW:
            DEVICE("frames posted between APP_CMD_PAUSE and APP_CMD_TERM_WINDOW: %d", state->posts_after_pause);
            if (state->window != NULL) ANativeWindow_release(state->window);
            state->window = NULL;
            state->callbacks_without_window = 0;
            break;
        case APP_CMD_GAINED_FOCUS:
            state->focused = 1;
            state->posts = 0;
            break;
        case APP_CMD_LOST_FOCUS:
            state->focused = 0;
            break;
        case APP_CMD_PAUSE:
            state->paused = 1;
            state->posts_after_pause = 0;
            break;
        case APP_CMD_RESUME:
            state->paused = 0;
            break;
        case APP_CMD_STOP:
            state->stopped = 1;
            break;
        case APP_CMD_START:
            if (state->stopped && !state->finishing) {
                LOG("back: frames posted while stopped: %d", state->posts_while_stopped);
                DEVICE("frame callbacks while the window was gone: %d, failed locks: %d",
                       state->callbacks_without_window, state->failed_locks);
            }
            state->stopped = 0;
            break;
        default:
            break;
    }
}

void android_main(struct android_app *app) {
    struct state state = {0};
    state.app = app;
    app->userData = &state;
    app->onAppCmd = on_command;
    LOG("android_main");
    state.choreographer = AChoreographer_getInstance();
    AChoreographer_postFrameCallback64(state.choreographer, on_frame, &state);
    while (!app->destroyRequested) {
        struct android_poll_source *source = NULL;
        const int result = ALooper_pollOnce(-1, NULL, NULL, (void **)&source);
        if ((result == LOOPER_ID_MAIN || result == LOOPER_ID_INPUT) && source != NULL) source->process(app, source);
    }
    LOG("android_main returns");
}
