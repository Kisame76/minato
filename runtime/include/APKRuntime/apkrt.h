// C interface of the runtime (loader and Linux syscall layer) for the app.
// Plain C, so Swift can import it as the module APKRuntime (module.modulemap).
#ifndef APKRUNTIME_APKRT_H
#define APKRUNTIME_APKRT_H

#include <stddef.h>
#include <stdint.h>

// The session's events, configuration and requests, whose layouts the guest shares.
#include "guest_interface.h"

#ifdef __cplusplus
extern "C" {
#endif

/// Version of the runtime, e.g. "0.1.0".
const char *apkrt_version(void);

// MARK: - Guest thread pointer (ADR-0010, ADR-0019)

/// The Darwin TSD slot that holds the guest thread pointer. XNU overwrites TPIDR_EL0 on every
/// context switch, so converted guest code reads its thread pointer from this slot instead.
/// libpthread leaves the slots 6 and 11 free for code with a hard-coded offset, which is what the
/// islands use: `mrs xN, TPIDRRO_EL0; ldr xN, [xN, #APKRT_GUEST_TLS_OFFSET]`.
#define APKRT_GUEST_TLS_SLOT 6
#define APKRT_GUEST_TLS_OFFSET (8 * APKRT_GUEST_TLS_SLOT)

/// Sets the guest thread pointer of the calling thread. Every thread that runs guest code needs
/// one, otherwise the guest's stack protector reads from a null pointer.
void apkrt_set_guest_tls(void *thread_pointer);

/// The guest thread pointer of the calling thread, or NULL when the thread has none.
void *apkrt_get_guest_tls(void);

// MARK: - Guest x18 (ADR-0020)

/// The Darwin TSD slot that holds the guest's x18. XNU sets x18 to zero at every context switch,
/// so converted guest code runs each use of x18 in an island that keeps the value in this slot:
/// `mrs xN, TPIDRRO_EL0; bic xN, xN, #7; ldr xN, [xN, #APKRT_GUEST_X18_OFFSET]`.
#define APKRT_GUEST_X18_SLOT 11
#define APKRT_GUEST_X18_OFFSET (8 * APKRT_GUEST_X18_SLOT)

/// Sets the guest x18 of the calling thread.
void apkrt_set_guest_x18(uint64_t value);

/// The guest x18 of the calling thread; 0 in a thread that has not run guest code.
uint64_t apkrt_get_guest_x18(void);

// MARK: - Guest file system (ARCHITECTURE.md 4.5)

/// Puts the host directory or file `host_path` under the guest path `guest_path` (absolute), for
/// every program this process runs; the deepest mount covering a path wins. /dev/null, /dev/zero,
/// /dev/random and /dev/urandom are always there. Returns 0, or -1 with the reason in `error`.
int apkrt_mount(const char *guest_path, const char *host_path, char *error, size_t error_size);

/// The guest's working directory at start, an absolute guest path; "/" unless set.
int apkrt_set_working_directory(const char *guest_path, char *error, size_t error_size);

/// Mounts the host directory `host_dir` under the guest path `guest_path` (absolute) while the guest runs, for
/// a folder the user grants at run time (ADR-0057). Unlike apkrt_mount this is live and revocable: it returns a
/// mount id > 0 that apkrt_unmount removes, follows no symlink at host_dir's last component, and is refused
/// unless guest_path lies strictly below an existing mount (the app's storage) and over no mount nor the root.
/// Returns a negative errno on failure: -EINVAL (guest_path not absolute, the root, or too long), -EEXIST
/// (equals or lies above a mount), -EACCES (not under a mount), -ELOOP/-ENOTDIR/-ENOENT (host_dir).
int apkrt_mount_live(const char *guest_path, const char *host_dir);

/// Removes the live mount `id` from apkrt_mount_live so the guest no longer reaches it; the host does this when
/// the user revokes the grant (a mount also ends when the process ends). Returns 0, or -EINVAL for an unknown id.
int apkrt_unmount(int id);

/// Called when the guest has finished writing a watched file (apkrt_watch_writes): `guest_path` is the path the file
/// was watched by.
typedef void (*apkrt_write_close_fn)(void *context, const char *guest_path);

/// Asks to be told when the guest has finished writing the regular file at the absolute guest path `guest_path`
/// (ADR-0057: the host writes an edited document back to the user's file). The watch is on the file itself, found
/// once now (its device, inode and birth time), so a rename does not move it and a new file under the name is not
/// watched. Each open of it for writing (write-only, read-write or with truncation) is a writer; `fn` runs once when
/// the last writer is gone, that is when the last guest number of the last description that wrote closes. It runs
/// on the guest thread that closed it, with no lock of the watch held (it may call apkrt_unwatch_writes), but the
/// runtime may hold a lock of its own file or socket layer (a descriptor that was sent over a socket and never
/// received goes at a sweep of that layer): it must be quick and must only record the event, never call into the
/// guest's file or socket API; an exception out of it is dropped. Not seen: a write through a mapping, a truncate by
/// path, a file saved by writing another and renaming it over the name, a writer that was open before the watch
/// began, and the end of the process; the host compares the file at its own flush points and at its end. At most
/// 1024 watches. Returns a watch id > 0, or a negative errno: -EINVAL (not absolute, no fn, too long, not a regular
/// file), -ENOENT (no mount covers it, or it is not there), -ELOOP (a link), -EEXIST (watched already), -EMFILE
/// (1024 watches).
int apkrt_watch_writes(const char *guest_path, apkrt_write_close_fn fn, void *context);

/// The number of writers of the watch `id` that are open now: the descriptions that were opened for writing and still
/// have a guest number (a duplicate is no second writer). 0 means no guest writer holds the file; -1, an id that is
/// not a watch or has ended. Safe beside apkrt_unwatch_writes on another thread, and callable from the callback (the
/// count is 0 there unless another writer opened since). The host copies a watched clone only when it is 0 (ADR-0057).
int apkrt_watch_writers(int id);

/// Ends the watch `id`; 0, or -EINVAL for an id that is not one. A callback of the watch that runs on another thread
/// is waited for, so that the host may free `context` when this returns; called from inside the callback it does not
/// wait.
int apkrt_unwatch_writes(int id);

// MARK: - Programs (ADR-0019, ADR-0021)

/// The signed library containers in the host directory `host_path` (<file name>.dylib, as
/// apk-convert writes them) are the library files the linker finds in the guest directory
/// `guest_directory` (absolute), for every program this process runs; e.g. /system/lib64 for the
/// system's libraries. Returns 0, or -1 with the reason in `error`.
int apkrt_add_library_directory(const char *guest_directory, const char *host_path, char *error, size_t error_size);

/// Starts the program in a signed container dylib the way Linux runs an executable, on a thread of its
/// own, which becomes the program's first guest thread (ADR-0028, decision 5). The calling thread maps
/// the program's container and builds the Linux start stack (argv, envp, auxv); the program's thread
/// loads the libraries a dynamic program needs, links them as Android's linker64 does, runs their ifunc
/// resolvers and constructors, and then the program. So no guest code runs on the calling thread, which
/// gets its thread back: 0 once the program runs, or -1 when it cannot start; `error` then says why. The
/// program ends through exit_group or with its last thread, with its own exit status: with a session
/// (apkrt_session_begin) its end handler is called, otherwise the process ends. One program per
/// process: every call after the first returns -1. `argv` and `envp` end with NULL. argv[0] is the program as it was started, e.g. ./name;
/// against the working directory it is the program's guest path, and the containers next to the
/// program's are the library files in that directory. The linker looks for libraries in LD_LIBRARY_PATH
/// of `envp`, then in /system/lib64; one that cannot link the program ends it as linker64 does, with
/// exit status 1.
int apkrt_start_program(const char *container_path, const char *const argv[], const char *const envp[],
                        char *error, size_t error_size);

/// apkrt_start_program, and then waits for good: returns only when the program could not start.
int apkrt_run_program(const char *container_path, const char *const argv[], const char *const envp[],
                      char *error, size_t error_size);

/// When a guest program ends the process, the runtime first writes its exit status to the file
/// descriptor `descriptor`, as decimal text and a newline: the exit code, or 128 plus the Linux
/// signal number when a signal ends it, as a shell shows it. -1 turns this off. For the app, which
/// cannot wait for its own process: whoever started it reads the status afterwards.
void apkrt_report_exit_status(int descriptor);

/// When a guest program ends the process, also by a signal, the runtime writes what the run measured to the file
/// descriptor `descriptor`, after the exit status (apkrt_report_exit_status): a "<name> <value>\n" line each, in
/// this order,
///   run-ms              milliseconds from apkrt_start_program (or apkrt_run_program) to the end, one decimal
///   process-ms          milliseconds from the process's start to the end, one decimal
///   footprint-peak      the peak of the physical footprint, which iOS's memory limit counts, in bytes
///   resident-peak       the peak resident size in bytes
///   virtual             the virtual size at the end in bytes
///   available-at-start  iOS only: the bytes os_proc_available_memory gave at the program's start
/// and nothing when no program started. -1 turns this off. For the benchmarks: whoever started the process reads
/// the measures afterwards, as the status.
void apkrt_report_exit_measures(int descriptor);

/// Game mode has the runtime write the process's memory watermark again and again to the file descriptor
/// `descriptor`, overwriting one fixed-size block in place (pwrite at offset 0), once a second and at once on each
/// memory-pressure warning, so the LAST block is on disk even when iOS ends the process for using too much memory,
/// which leaves no exit status (the empty "ended without a status"). Four "<name> <value>\n" lines, each value
/// right-justified in a fixed width (space-padded) so the block's size never changes, in this order:
///   footprint   the physical footprint now, which iOS's memory limit counts, in bytes (TASK_VM_INFO phys_footprint)
///   available   iOS only: os_proc_available_memory, the bytes left before the limit; 0 on the Mac
///   peak        the peak physical footprint so far, in bytes (ledger_phys_footprint_peak)
///   warning     1 once a memory-pressure warning has come (it stays 1 to the end), else 0
/// The app empties and opens the file at game mode's start and reads it at the next start, beside last-session.status.
/// -1 turns it off. Only numbers, never guest text (no path or package name). A first block is written at once, so
/// even a program that ends within a second leaves one.
void apkrt_report_memory_to(int descriptor);

/// For the app's own session-log lines (a background trip's return): "foot=<MiB>" with the physical footprint now,
/// and " gl <stats>" after it with libGLESv2's ANGLEMetalMemoryLine where that is loaded; NUL-terminated in
/// out[0..size). Only counts, never guest text. Returns the length without the NUL, 0 when it does not fit.
size_t apkrt_memory_summary(char *out, size_t size);

/// Called once when a guest program ends the process, also by a signal, after the end's log line, the exit status
/// and the measures went out, before the process ends or the session's end handler runs: a host whose stderr goes
/// through a pipe drains it here, so that the last lines, a crash's among them, reach where they go (ADR-0070). It
/// may run in a signal handler: it uses only async-signal-safe calls and returns within a bounded time. NULL turns
/// it off.
typedef void (*apkrt_log_drain)(void);
void apkrt_drain_log_at_end(apkrt_log_drain drain);

// MARK: - Session (ADR-0028)

/// Called at the program's end (ADR-0028, decision 5), once, on the thread that ends it (exit_group, or
/// its last thread, or linker64's failure), after the exit status went to the report descriptor and
/// every other guest thread was told to stop: each stops on its next way back into guest code, one
/// inside a host call once that call returns, so they may still finish host code meanwhile. `status` is
/// the exit status as reported. A stopped thread may hold locks, the
/// loader's or those of ANGLE and MoltenVK: so the handler uses neither the loader nor the graphics
/// libraries, and ends the process with _exit, never with exit, whose destructors would meet the
/// stopped threads. It runs on the stack that thread had, which the guest chose and which may be small
/// (an alternate signal stack): a handler that needs more hands its work to another thread. If it
/// returns, its thread sleeps for good. A signal that ends the program (a crash) ends the process
/// without it, after the report of 128 + the signal.
typedef void (*apkrt_end_handler)(void *context, int status);

/// Called for each request of the guest (ADR-0028, decision 4) on the guest thread that makes it, at once:
/// it must not block (the app hands the request to its main queue). `type` is an enum apkrt_request_type:
/// APKRT_REQUEST_FINISH; APKRT_REQUEST_KEEP_SCREEN_ON with `argument` 1 or 0, only when the flag changes
/// (the runtime keeps the window flags, so APKRT_REQUEST_WINDOW_FLAGS never comes here); or
/// APKRT_REQUEST_START_FAILED with `text`, which lives until the handler returns; or APKRT_REQUEST_FRAME_RATE
/// (ADR-0036, decision 2) with `argument` the bits of a float, the rate in frames per second that
/// ANativeWindow_setFrameRate prefers, 0 for none, when the rate of a window that is not removed changes. The
/// FRAME_RATE handler runs under the window registry's lock, so it must call none of the registry's functions
/// (apkrt_window_*, apkrt_set_background, apkrt_wait_scheduled, apkrt_wait_foreground,
/// apkrt_add_scheduled_provider): then apkrt_window_remove returns only after a report of that window that is
/// under way has returned, and none starts after it. The report names no window, since the host has one at a
/// time (ADR-0028, decision 6), and the host drops that window's preference itself after the removal: a new
/// window has none, as a new Surface on Android. APKRT_REQUEST_WINDOW_OPAQUE comes with `argument` 1 or 0 when
/// the window's opacity changes: the runtime keeps the window's format, so APKRT_REQUEST_WINDOW_FORMAT never
/// comes here, and the session starts opaque without a report. `text` is NULL for all but START_FAILED, PICK,
/// EXPORT_MEDIA, OPEN, PERMISSION and IME (guest_interface.h), and lives only until the handler returns: OPEN's is a
/// buffer the runtime frees then, so a handler that keeps a text copies it. The
/// KEEP_SCREEN_ON reports come in the order of the changes, so on and off alternate, and so do the
/// WINDOW_OPAQUE reports. The
/// handler runs with the runtime signal blocked, on that thread's stack, which the guest chose and which
/// may be small (an alternate signal stack): a handler that needs more hands its work to another thread.
typedef void (*apkrt_request_handler)(void *context, int type, uint64_t argument, const char *text);

/// Called for each surface request of the guest (ADR-0043 c4, guest_interface.h's struct apkrt_surface_request), on
/// the guest thread that makes it, at once, with the runtime signal blocked, as the request handler is: it must not
/// block. `request` lives until the handler returns. The runtime has checked it: per token a make, places and a
/// remove, in that order, at most 16 tokens live; for a make and a place the buffer's size is set (the frame's when
/// the guest gave 0 and 0) and so is `opaque`, and a place carries the make's format; a remove carries only the op and
/// the token. The handler runs under the runtime's surface lock, so requests reach the host in the order the runtime
/// took them, from whichever threads. The host answers, in its own order:
///   - a make with a window of its own (apkrt_window_add) on a layer at the frame, below the window's layer for a
///     negative z and above it for a positive one, by z and then in the order made, then APKRT_EVENT_SURFACE_CREATED;
///     its gate opens as the window's does, so not in the background;
///   - a place with the new frame and z, and for another size apkrt_window_set_size, then
///     APKRT_EVENT_SURFACE_RESIZED; no event for a move;
///   - a remove with apkrt_window_remove, without an event;
///   - at the background and the end it removes every surface's window with the window, before
///     APKRT_EVENT_PAUSE, and posts APKRT_EVENT_SURFACE_DESTROYED for each after PAUSE and the focus, before
///     NATIVE_WINDOW_DESTROYED and STOP, where Android 15 calls surfaceDestroyed from the stopped window. The guest's
///     place and remove of such a surface still come, and the host ignores them.
typedef void (*apkrt_surface_handler)(void *context, const struct apkrt_surface_request *request);

/// Called for each window request of the guest (ADR-0041, guest_interface.h's struct apkrt_window_request), as
/// the surface handler is for surfaces, under the runtime's window lock: per token a make, places and a remove, at
/// most 16 tokens live; for a make and a place the buffer's size is set and so is `opaque`, and a place carries the
/// make's type, parent, group and format; a remove carries only the op and the token, and a sub-window's comes
/// before its parent's. The host answers, in its own order:
///   - a make with a window of its own (apkrt_window_add) on a layer in ADR-0041's order of windows, then
///     APKRT_EVENT_WINDOW_CREATED; its gate opens as the window's does, so not in the background;
///   - a place with the new frame, alpha and dim, and for another size apkrt_window_set_size, then
///     APKRT_EVENT_WINDOW_RESIZED; no event otherwise;
///   - a remove with apkrt_window_remove, without an event;
///   - at the background and the end it removes every requested window with the window, before APKRT_EVENT_PAUSE,
///     and posts APKRT_EVENT_WINDOW_DESTROYED for each after PAUSE and the focus, before NATIVE_WINDOW_DESTROYED and
///     STOP, a sub-window's before its parent's. The guest's place and remove of such a window still come, and the
///     host ignores them.
typedef void (*apkrt_window_handler)(void *context, const struct apkrt_window_request *request);

/// Called for each WebView request of the guest (ADR-0056 step a, guest_interface.h's struct apkrt_webview_call), on
/// the guest thread that makes it, at once, with the runtime signal blocked, as the other request handlers are: it
/// must not block. `call` lives only until the handler returns, and so do its `payload` and its `fd`. The runtime has
/// checked the guest's apkrt_webview_request and keeps the live tokens: MAKE for a token that has none (at most 16
/// live), then PLACE, CALL and ANSWER for it, then REMOVE, in that order. The runtime opens the record channel on MAKE
/// (before the handler) and closes it on REMOVE (after the handler); the host drives its WKWebView and posts records
/// for the token with apkrt_webview_post. For MAKE the host reports APKRT_WEBVIEW_REC_CREATED, for PLACE
/// APKRT_WEBVIEW_REC_PLACED, both without blocking. An ANSWER's `fd` (APKRT_WEBVIEW_ANSWER_FD) is the host's to close.
typedef void (*apkrt_webview_handler)(void *context, const struct apkrt_webview_call *call);

/// Called for each pad vibration request of the guest (guest_interface.h's APKRT_REQUEST_PAD_VIBRATE and _CANCEL),
/// on the guest thread that makes it, at once, with the runtime signal blocked, as the request handler is: it hands
/// the work to a thread of its own. `vibration` is the runtime's checked copy, valid until the handler returns, with
/// the steps past `count` zeroed. A cancel comes with count 0, repeat -1 and only device_id and token set.
typedef void (*apkrt_pad_vibration_handler)(void *context, const struct apkrt_pad_vibration *vibration);

/// How the host describes the app before the program starts (ADR-0028, decision 3).
struct apkrt_session {
    void *context;                             // passed to the handlers
    apkrt_end_handler end;                     // required
    apkrt_request_handler request;             // NULL: the requests go nowhere
    struct apkrt_configuration configuration;  // what activity-host gets when it connects
    apkrt_surface_handler surface;             // NULL: surface requests answer -EOPNOTSUPP (ADR-0043 c4)
    apkrt_window_handler window;               // NULL: window requests answer -EOPNOTSUPP (ADR-0041)
    apkrt_webview_handler webview;             // NULL: WebView requests answer -EOPNOTSUPP (ADR-0056 step a)
    apkrt_pad_vibration_handler pad_vibration;  // NULL: pad vibration requests answer -EOPNOTSUPP
};

/// Begins the process's session: from now on the program's end calls its end handler instead of ending
/// the process, and the host can post events. Returns 0, or -1 when `session` or its end handler is NULL
/// or a session has begun already.
int apkrt_session_begin(const struct apkrt_session *session);

/// Posts an event to activity-host (ADR-0028, decision 2): a record in the event pipe, which activity-host
/// reads once it runs; `type` is an enum apkrt_event_type, and `a0` to `a2` are its arguments. Returns the
/// event's serial number, from 1, or 0 when it cannot: no session, the program has ended, or the pipe is
/// full because the guest stopped reading. A full pipe is final: every later post fails too, so the guest
/// never sees an event without the ones before it. Posts never block.
uint32_t apkrt_session_post(uint32_t type, uint64_t a0, uint64_t a1, uint64_t a2);

/// Answers a permission request and records the host's decision in the runtime (ADR-0063 location, ADR-0064
/// microphone). The host calls this instead of posting the result event itself: it stores the grant for `group`
/// (an APKRT_PERMISSION_* group) so the location syscalls can gate on it, then posts APKRT_EVENT_PERMISSION_RESULT
/// with `request_id` (the APKRT_REQUEST_PERMISSION it answers, or 0 for an unsolicited update after a foreground
/// re-read of the iOS authorisation) and `outcome` (0 denied, 1 granted/fine, 2 granted coarse for location).
void apkrt_permission_answer(uint32_t request_id, int32_t group, int32_t outcome);

/// Waits until activity-host has answered the event `serial`, that is, its callback returned, at most
/// `seconds` (none below 0 or for NaN; at most 10^9, so INFINITY waits for good). Answers come in the
/// pipe's order, so the answer to a later event counts as well. Returns 1 once answered, 0 when the time is
/// up, -1 when the channel broke or the program has ended, and at once for serial 0 (a failed post) or a
/// serial not posted yet. Off the main thread (ADR-0032: 2 s for onNativeWindowDestroyed and onDestroy), but
/// for the app's background wait of 1.5 s at most, inside didEnterBackground.
int apkrt_session_wait(uint32_t serial, double seconds);

/// When activity-host answered the event `serial`: the uptime in ns (CLOCK_UPTIME_RAW) of the answer that covered it,
/// itself or a later one, into `*uptime_ns`. Returns 0, or -1 for an event not answered yet, serial 0 or one not
/// posted, or one answered before the last 64 answers, filling nothing. For the app's own lines on a background trip.
int apkrt_session_answer_time(uint32_t serial, uint64_t *uptime_ns);

// MARK: - The window, host side (ADR-0028, decision 6)
//
// A registry of the host's windows, whose IDs the guest's ANativeWindow carries. Every function may be
// called from any thread; graphics/host's also from guest threads inside a host call.
//
// The order the app keeps (ADR-0029, decision 15; ADR-0032):
//   - at background: apkrt_window_remove; the events from APKRT_EVENT_PAUSE on, their answers waited for on
//     the main thread within 1.5 s in all; only then apkrt_set_background(1) and apkrt_wait_scheduled (at
//     most 1 s), so that a frame the app commits in its teardown is scheduled before the background;
//   - at Quit and after APKRT_REQUEST_FINISH: apkrt_window_remove, then the events from APKRT_EVENT_PAUSE on
//     (native_app_glue's onPause waits for an app thread that may wait at the closed gate);
//   - at foreground: apkrt_set_background(0), a new window with apkrt_window_add, the events, and the gate
//     opened once the scene is active.

/// For the app: a new window on `layer` (a CAMetalLayer, which the registry retains until the window is
/// removed; NULL in the tests on the Mac), `width` × `height` pixels (the layer's bounds × contentsScale).
/// Returns its ID, from 1, never reused; 0 without memory. Its size changes only through
/// apkrt_window_set_size. Its gate starts closed.
uint64_t apkrt_window_add(void *layer, int32_t width, int32_t height);

/// For the app: opens (`open` nonzero) or closes the window's gate. Returns 0, or -1 for a window that is
/// removed or unknown.
int apkrt_window_set_gate(uint64_t id, int open);

/// For the app, at a turn (ADR-0038, decision 1.4): the window keeps its ID and takes a new size in pixels. From
/// the return on, apkrt_window_size and the guest's ANativeWindow_getWidth and getHeight answer it; the size of
/// ANativeWindow_setBuffersGeometry stays apart, as before (ADR-0028 b). It posts no event: the host posts
/// APKRT_EVENT_CONFIGURATION_CHANGED before the call, and NATIVE_WINDOW_RESIZED, CONTENT_RECT_CHANGED and
/// NATIVE_WINDOW_REDRAW_NEEDED after it. Returns 0, or -1 for a window that is removed or unknown or a size not
/// above 0.
int apkrt_window_set_size(uint64_t id, int32_t width, int32_t height);

/// For the app: the window is gone for good. Its waiters wake and answer "gone", and its layer is released.
/// Returns 0, or -1 for a window that is removed or unknown. A window that comes back is a new ID.
int apkrt_window_remove(uint64_t id);

/// For the app: as apkrt_window_remove, but until apkrt_window_told the window's present gate answers "drop" (3): a
/// swap on it succeeds and draws nothing, as Android's BufferQueue takes frames until the app's surfaceDestroyed (or
/// onNativeWindowDestroyed) has returned. The bridge removes the session's window so at the background and tells
/// the runtime when the destroy callback has answered.
int apkrt_window_remove_untold(uint64_t id);

/// For the app: the app's destroy callback for the window has returned; its gates answer "gone" from now on. Nothing
/// for a window that is not waiting for it.
void apkrt_window_told(uint64_t id);

/// For the app: the window's presents so far, for the FPS label; 0 once it is removed.
uint64_t apkrt_window_presents(uint64_t id);

/// For the app: the process goes into the background (`on` nonzero) or comes back. A sequentially consistent
/// store, which must come before apkrt_wait_scheduled (ADR-0030's count-then-flag, decision 13). Coming back
/// wakes every wait of the background kind and every apkrt_wait_foreground.
void apkrt_set_background(int on);

/// For the app: asks every provider of "scheduled" (apkrt_add_scheduled_provider), one after another on the
/// calling thread, with one deadline `seconds` from now (none below 0 or for NaN; at most 10^9). Returns 1
/// when all of them answered yes in time (also without providers), else 0: a yes after the deadline is late.
int apkrt_wait_scheduled(double seconds);

/// For graphics/host: the window's layer, retained (+1) for the caller, who releases it; NULL once the
/// window is removed, which the app may do while a render thread creates its surface.
void *apkrt_window_layer(uint64_t id);

/// For graphics/host: the window's size in pixels as apkrt_window_add or, at a turn, apkrt_window_set_size gave
/// it (never the drawable size). Returns 0, or -1 for a window that is removed or unknown.
int apkrt_window_size(uint64_t id, int32_t *width, int32_t *height);

/// For the host (ADR-0067 step 2): the window renders at `scale` of its full size, 0.25 to 1 (1, the default, is no
/// change). The guest's window_size (ANativeWindow_getWidth and getHeight) and apkrt_window_render_size then answer
/// round(full * scale), at least 1 an axis, while apkrt_window_size keeps the full size; a turn (apkrt_window_set_size)
/// keeps the scale. Set it once after apkrt_window_add for a window with a native surface. Returns 0, or -1 for a
/// window that is removed or unknown or a scale outside 0.25 to 1 (NaN included), which leaves the scale unchanged.
int apkrt_window_set_render_scale(uint64_t id, double scale);

/// For graphics/host: the window's render size, round(full * scale) at least 1 an axis -- the low size of the layer
/// pair that the host upscales to the full size. Returns 0, or -1 for a window that is removed or unknown.
int apkrt_window_render_size(uint64_t id, int32_t *width, int32_t *height);

/// For the host (ADR-0067 point 3): the guest's view of the session configuration (session_configuration and the
/// connect) is scaled by `scale`, 0.25 to 1 (1, the default, is no change): width and height become round(full *
/// scale), at least 1 an axis, and the density scale follows (scale *= `scale`); orientation, night, refresh rate
/// and locale are untouched. Applied on read, so it holds before or after apkrt_session_begin and across a turn.
/// Pair it with apkrt_window_set_render_scale and apkrt_input_set_scale, the same factor. Returns 0, or -1 for a
/// scale outside 0.25 to 1 (NaN included), which leaves the scale unchanged.
int apkrt_session_set_render_scale(double scale);

/// For graphics/host: after a present that succeeded, counted for apkrt_window_presents.
void apkrt_window_presented(uint64_t id);

/// What a present was, for the window's first-frame line (apkrt_window_diagnostic).
enum apkrt_present_kind {
    APKRT_PRESENT_EGL = 0,            // eglSwapBuffers through ANGLE
    APKRT_PRESENT_VULKAN = 1,         // vkQueuePresentKHR through MoltenVK
    APKRT_PRESENT_BUFFER_SHOWN = 2,   // a software post's buffer shown on the window's layer
    APKRT_PRESENT_BUFFER_HIDDEN = 3,  // a post without a visible pixel on a layer that is not opaque, hidden
    APKRT_PRESENT_VIDEO = 4,          // a video decoder's frame drawn into the window
};

/// For graphics/host: apkrt_window_presented, and counted by its kind (apkrt_present_kind; another value counts as a
/// present alone).
void apkrt_window_presented_as(uint64_t id, uint32_t kind);

/// The window's first-frame line, without its ID, into `line` (cut to `size` and ended): its size, its gate, the
/// guest's software locks and posts (each with those that failed), and the presents by kind. Returns 0, or -1 for a
/// window that is removed or unknown. With MINATO_LOADER_LOG set, the runtime writes it to stderr 3 s and 10 s after
/// the window came ("I/apkrt   : window <id> at <n> s: ..."), so a black window's session log tells whether the
/// guest drew at all, and on which path. No app names: counts and sizes only.
int apkrt_window_diagnostic(uint64_t id, char *line, size_t size);

/// For the host: `id` (apkrt_window_add) is an app surface -- a SurfaceView's surface or a NativeActivity's native
/// window handed to the app -- so the stall watchdog expects a first frame on it and dumps the threads if none comes
/// within the timeout, even when the decor has drawn. Call it once per surface, after apkrt_window_add, and for the
/// session's window of a NativeActivity, which is its surface; not for dialogs or other requested windows.
/// apkrt_window_remove stops the watch.
void apkrt_stall_surface_created(uint64_t id);

/// For the host: `id` is a Java app's session window. The stall watchdog expects its first frame within the timeout,
/// but a window that stops presenting is no stall: its decor draws only when something changed, and a WebView's page
/// draws in the host's view. apkrt_window_remove stops the watch.
void apkrt_stall_window_created(uint64_t id);

/// For graphics: registers the source the stall watchdog pulls to tell whether a surface with no first frame yet is
/// making progress toward one. `source(id)` returns a cumulative, monotonically rising count of real work done toward
/// surface `id`'s first frame -- live texture/buffer bytes resident (a high-water, so a re-upload loop stays flat;
/// later also bytes read from assets or the OBB) -- and 0 for an id it cannot measure (a Vulkan surface, a window with
/// no live EGL context, the decor). The watchdog slides the no-first-frame deadline only when the pulled value grows;
/// a hard cap still reports a surface that has gone too long even while it grows. The source must be non-blocking and
/// lock-free and must not call back into the runtime -- the watchdog calls it under its own lock. NULL clears it;
/// register it once.
void apkrt_stall_set_work_source(uint64_t (*source)(uint64_t id));

/// The runtime's contribution to that work (for the graphics work source to add to its live texture/buffer
/// high-water): a process-wide, monotonically rising sum of the distinct bytes read from regular files -- each file's
/// highest read offset -- so a load that reads assets and the OBB grows it, while a loop that re-reads the same range
/// does not. Read it from the registered source; it is a relaxed atomic load.
uint64_t apkrt_stall_asset_work(void);

/// For graphics: registers the source the stall watchdog pulls to tell whether an app that returned from the
/// background keeps working while no frame comes (the reset race: a reload re-reads assets and re-uploads the same
/// scene into a new surface). Unlike apkrt_stall_set_work_source, `source(id)` must be a cumulative, monotonically
/// rising count of bytes moved -- never a resident high-water -- so a re-upload of the same scene still grows it; 0 for
/// an id it cannot measure. The watchdog takes a surface's value when the surface joins a return's watch and dumps
/// once when it grew with no frame 15 s after the return. Non-blocking, lock-free, must not call back into the runtime
/// (the watchdog calls it under its own lock). NULL clears it (the return watch then never dumps). Register it once;
/// it replaces the runtime's default, apkrt_stall_asset_read_cumulative.
void apkrt_stall_set_return_work_source(uint64_t (*source)(uint64_t id));

/// The runtime's return-work contribution (for the graphics return source to add to its uploaded bytes): a
/// process-wide, monotonically rising sum of all bytes read from regular files -- re-reads counted, unlike
/// apkrt_stall_asset_work -- so a reload that re-reads the same assets grows it. A relaxed atomic load.
uint64_t apkrt_stall_asset_read_cumulative(void);

/// For graphics/host: 1 while the process is in the background, else 0; a sequentially consistent load.
int apkrt_is_background(void);

/// For graphics/host: waits until the process is in the foreground, without signals: a wait of host code,
/// for ANGLE's commit gate (ADR-0029, decision 15). Returns at once in the foreground.
void apkrt_wait_foreground(void);

/// For graphics/host's background deferral (ADR-0029 addendum): when ANGLE's FIFO of deferred command buffers is
/// full, the committing GL thread may park here instead of the deferral dropping the oldest (which loses the
/// guest's work). It parks the caller at the background gate until foreground and returns 1 ONLY once the process
/// is backgrounded (apkrt_set_background(1), which is after onStop) AND every surfaceDestroyed has returned; in any
/// other state it returns 0 at once and never parks, so neither onStop nor a surfaceDestroyed that waits on this
/// thread can stall. The caller drops on 0 and commits on 1, with its own submit lock released across the call.
/// The cost is a parked committing thread that holds a guest lock a background thread still needs (the Ren'Py
/// audio-lock shape); see the ADR-0029 addendum.
int apkrt_background_commit_park(void);

/// For the app's own session-log lines: the waits apkrt_wait_foreground made since the background last began, how
/// many there were (`*parked`) and the longest in ns (`*longest_ns`, a wait still running counts up to now). Either
/// pointer may be NULL.
void apkrt_background_gate(uint32_t *parked, uint64_t *longest_ns);

/// A provider of "scheduled": returns 1 once every GPU command its libraries committed so far is scheduled,
/// 0 when `deadline` passes first. `deadline` is in nanoseconds of CLOCK_UPTIME_RAW
/// (clock_gettime_nsec_np), shared by all providers. It runs on the thread of apkrt_wait_scheduled, the
/// main thread, so it must not need the main thread.
typedef int (*apkrt_scheduled_provider)(void *context, uint64_t deadline);

/// For graphics/host: adds a provider of "scheduled", at any time. Returns 0, or -1 when `provider` is NULL
/// or 4 are set already.
int apkrt_add_scheduled_provider(apkrt_scheduled_provider provider, void *context);

/// The windows' buffers for drawing by the CPU (ADR-0043, decision 3), graphics/host's. The runtime calls them on the
/// guest's thread: lock from window_lock, once the registry found the window, with the guest's struct
/// (guest_interface.h); post from window_post, also for a window removed meanwhile. Each answers 0 or a negative Linux
/// errno. removed comes from apkrt_window_remove on the app's thread, once the registry let the window go, so that
/// its buffers can go too.
/// - A lock may still come for an ID right after its removed, since the registry's check and the call are apart: the
///   buffers answer -ENODEV and keep nothing of it. A call already past the registry when apkrt_set_window_buffers
///   changes or clears them still reaches the old functions and context.
/// - removed and post may run at once for the same ID: a guest thread in unlockAndPost passes the present gate as
///   "gone" while the app's thread is inside removed. The buffers synchronize the two themselves.
/// - lock and post must not wait long: they run inside a private syscall that guest signals cannot interrupt, and the
///   present gate before the post is the only wait. A post without a locked buffer answers -EINVAL.
/// - trim, which may be NULL, comes from apkrt_session_post of APKRT_EVENT_TRIM_MEMORY at TRIM_MEMORY_UI_HIDDEN (20)
///   or above, on the poster's thread, before the event: the buffers let go of what no lock holds, as Android's window
///   gives its surface's buffers back once the app's UI is hidden. A window's next lock answers a new buffer, all of
///   it dirty.
/// What APKRT_NR_WINDOW_READBACK asks the host to copy out of a window's last posted software buffer (ADR-0043
/// amendment: a read path for decision 3's buffers, for android.widget.Magnifier). left and top are inclusive, right
/// and bottom exclusive, in the window's pixels; the host scales that source rectangle to width x height (the loupe
/// zooms) and writes it as RGBA_8888. pixels is the runtime's own memory of height * stride bytes (stride at least
/// width * 4), which the host fills and the runtime then copies to the guest: the host never touches guest memory.
struct apkrt_window_readback {
    int32_t left, top, right, bottom;
    uint32_t width, height;
    uint32_t stride;
    void *pixels;
};

struct apkrt_window_buffers {
    int (*lock)(void *context, uint64_t id, struct apkrt_window_buffer *buffer);
    int (*post)(void *context, uint64_t id);
    void (*removed)(void *context, uint64_t id);
    void *context;
    void (*trim)(void *context);
    /// Copies `request`'s rectangle of window `id`'s last posted software buffer into `request->pixels`, or NULL when
    /// the host has no read path. Returns 0; -ENODATA when the window has no posted CPU buffer (never posted, after a
    /// trim, or a GL/Vulkan window); -EINVAL for an empty rectangle or one outside the buffer; -EIO on a host failure.
    /// The runtime already refused an id that is not one of the guest's windows. Runs under the same lock as lock and
    /// post, so a new geometry or a trim cannot slip in during the read (ADR-0043 amendment).
    int (*readback)(void *context, uint64_t id, const struct apkrt_window_readback *request);
};

/// For graphics/host: sets the windows' buffers, which the runtime copies, or takes them away with NULL. Returns 0,
/// or -1 when a function is NULL.
int apkrt_set_window_buffers(const struct apkrt_window_buffers *buffers);

// MARK: - Hardware buffers (ADR-0058 a))

/// The largest hardware buffer, 1 GiB, a 16384-pixel square of four bytes a pixel: the runtime refuses a description
/// whose sizes and bytes per pixel make more, and the host's buffers one whose rows, as they align them, make more.
#define APKRT_HARDWARE_BUFFER_MAX_BYTES (UINT64_C(1) << 30)

/// What the host's buffers make: AHardwareBuffer_Desc's fields (guest_interface.h's struct apkrt_hardware_buffer).
struct apkrt_hardware_buffer_description {
    uint32_t width, height, layers, format;
    uint64_t usage;
};

/// For graphics/host: the memory of the guest's AHardwareBuffers (ADR-0058 a)). The runtime has checked a description
/// (sizes not 0, a format of the NDK's or the VNDK's, at most APKRT_HARDWARE_BUFFER_MAX_BYTES) and keeps the IDs,
/// references and locks; the buffers see a handle of theirs, never 0. Each function runs on the calling guest thread
/// under no lock of the runtime's, and waits for nothing but the GPU's work on the buffer:
/// - supported: 1 for a description they can make, else 0;
/// - allocate: 0 with the handle and the stride in pixels; -EINVAL for a description they do not take, -ENOMEM;
/// - lock: 0 with the address of the first pixel, valid until the matching unlock, and the bytes per pixel and per
///   row, for usage's CPU read and write bits; a lock may come while the buffer is locked, each with its unlock.
///   libnativewindow keeps the rect, and what a lock of several layers gives is between it and the buffers;
/// - unlock: 0;
/// - free: at the last release, after the unlocks of every lock still open.
/// An answer other than 0 outside -4095..-1 reaches the guest as -EIO. A buffer stays with the functions that made
/// it: setting others or NULL changes only what comes next, so the context must live as long as the process.
struct apkrt_hardware_buffers {
    int (*supported)(void *context, const struct apkrt_hardware_buffer_description *description);
    int (*allocate)(void *context, const struct apkrt_hardware_buffer_description *description, uint64_t *handle,
                    uint32_t *stride);
    int (*lock)(void *context, uint64_t handle, uint64_t usage, void **address, uint32_t *bytes_per_pixel,
                uint32_t *bytes_per_row);
    int (*unlock)(void *context, uint64_t handle);
    void (*free)(void *context, uint64_t handle);
    void *context;
};

/// For graphics/host: sets the hardware buffers' functions, which the runtime copies, or takes them away with NULL.
/// Returns 0, or -1 when a function is NULL.
int apkrt_set_hardware_buffers(const struct apkrt_hardware_buffers *buffers);

/// For graphics/host (ADR-0058 b)): the guest's hardware buffer `id`, AHardwareBuffer_getId's, as the host's buffers
/// made it: 0 with its handle and, where not NULL, the context of the table that made it, its description and its
/// stride; -EINVAL for an ID that is not there, or a NULL `handle`. Takes a reference of the host's own, which keeps
/// the buffer beyond the guest's last release until apkrt_hardware_buffer_release_handle of the same ID; no release
/// of the guest's drops it. Any thread; it runs none of the table's functions.
int apkrt_hardware_buffer_acquire_handle(uint64_t id, uint64_t *handle, void **context,
                                         struct apkrt_hardware_buffer_description *description, uint32_t *stride);

/// Drops one reference that apkrt_hardware_buffer_acquire_handle took for `id`; the last of all frees the buffer
/// through its own table, after the unlocks of the locks still open. An ID without one is ignored.
void apkrt_hardware_buffer_release_handle(uint64_t id);

// MARK: - Video decoders (ADR-0060 e2b3)

/// The runtime's limits on what reaches the host's decoders (guest_interface.h's video_decoder): a frame's width and
/// height, a CREATE's codec data, a QUEUE's access unit, and the decoders of a process at once.
#define APKRT_VIDEO_DECODER_MAX_DIMENSION 8192u
#define APKRT_VIDEO_DECODER_MAX_CODEC_DATA (UINT64_C(1) << 16)
#define APKRT_VIDEO_DECODER_MAX_UNIT (UINT64_C(1) << 24)
#define APKRT_VIDEO_DECODER_MAX_DECODERS 32u

/// A surface decoder's frames that wait for their RENDER or DISCARD at once (ADR-0060 e2c): as many as AMediaCodec's
/// output buffers.
#define APKRT_VIDEO_DECODER_MAX_WAITING 8u

/// What a decoder is made for: an enum apkrt_video_decoder_type, the stream's size (each 1 to
/// APKRT_VIDEO_DECODER_MAX_DIMENSION), its codec data (csd-0 and csd-1 in Annex B), in host memory for the call, and
/// its flags (APKRT_VIDEO_DECODER_SURFACE or 0).
struct apkrt_video_decoder_description {
    uint32_t type, width, height;
    const void *codec_data;
    size_t codec_data_size;
    uint32_t flags;
};

/// A decoded frame as the host holds it: NV12 at `data`, `slice_height` rows of `stride` bytes of Y, then
/// (slice_height + 1) / 2 rows of interleaved Cb and Cr, `size` bytes, valid until the frame's pop or the decoder's
/// flush or destroy; the coded size, the crop (inclusive), the time and flags (APKRT_VIDEO_DECODER_END_OF_STREAM with
/// size 0 after the last frame). A surface decoder's frame has no bytes (data NULL, size, stride and slice height 0)
/// but a token of the host's, never 0 and not one that waits; the end of the stream's has token 0.
struct apkrt_video_frame {
    const void *data;
    uint64_t size;
    uint32_t width, height, stride, slice_height;
    uint16_t crop_left, crop_top, crop_right, crop_bottom;
    int64_t time_us;
    uint32_t flags;
    uint64_t token;
};

/// The guest's hardware buffer a surface decoder's frame is drawn into (apkrt_hardware_buffer_acquire_handle's
/// answers): the context of the table that made it, whose own the decoders must check it is, its handle there, its
/// description (one layer) and stride; the runtime holds a reference for the call.
struct apkrt_video_target {
    void *buffers;
    uint64_t handle;
    struct apkrt_hardware_buffer_description description;
    uint32_t stride;
};

/// For graphics/host: the guest's video decoders (ADR-0060 e2b3). The runtime has checked what reaches them (the
/// type, the sizes within the limits above, the guest's bytes copied into host memory) and keeps the IDs; the decoders
/// see a handle of theirs, never 0. The runtime calls a decoder's functions one at a time, under a lock of that decoder
/// alone, on the calling guest thread; they may block on the host's decoder, never on the guest:
/// - create: 0 with the handle; -EINVAL for a stream they do not take, -ENOMEM;
/// - queue: an access unit, of H.264 and HEVC in Annex B (size 0 with APKRT_VIDEO_DECODER_END_OF_STREAM: no more), its
///   time and flags: 0, or -EAGAIN while the decoder takes no more input until frames are popped;
/// - peek: 0 with the oldest decoded frame in presentation order, which stays; -EAGAIN while there is none; -EIO after
///   the last frame of a stream they cannot go on with, until a flush;
/// - pop: the frame peek gave goes; a surface decoder's waits under its token instead;
/// - flush: every input and frame goes, the waiting ones too, also when it fails; the next input begins at a key frame;
/// - destroy: last, once no call on the decoder runs;
/// - render (a surface decoder's): the waiting frame of the token drawn into the target, scaled to its size, after
///   which it goes: 0; -EINVAL for a token that does not wait or a target they do not draw into;
/// - discard: the waiting frame of the token goes undrawn;
/// - render_window (a surface decoder's, ADR-0060 e2c3): the waiting frame of the token drawn into the host window
///   `window` (apkrt_window_layer's), scaled by `flags` (APKRT_VIDEO_DECODER_CROP or 0, guest_interface.h) and
///   presented at `time_ns` of Darwin's CLOCK_UPTIME_RAW, the guest's CLOCK_MONOTONIC (0, or more than a second
///   ahead: at once, as Android's), after which it goes: 0; -EINVAL as render's or for a window without a Metal
///   layer, -ENODEV for a window that is not there or was removed.
/// An answer other than 0 outside -4095..-1 reaches the guest as -EIO. A decoder stays with the functions that made
/// it, so the context must live as long as the process.
struct apkrt_video_decoders {
    int (*create)(void *context, const struct apkrt_video_decoder_description *description, uint64_t *handle);
    int (*queue)(void *context, uint64_t handle, const void *data, size_t size, int64_t time_us, uint32_t flags);
    int (*peek)(void *context, uint64_t handle, struct apkrt_video_frame *frame);
    void (*pop)(void *context, uint64_t handle);
    int (*flush)(void *context, uint64_t handle);
    void (*destroy)(void *context, uint64_t handle);
    int (*render)(void *context, uint64_t handle, uint64_t token, const struct apkrt_video_target *target);
    void (*discard)(void *context, uint64_t handle, uint64_t token);
    int (*render_window)(void *context, uint64_t handle, uint64_t token, uint64_t window, int64_t time_ns,
                         uint32_t flags);
    void *context;
};

/// For graphics/host: sets the video decoders' functions, which the runtime copies, or takes them away with NULL.
/// Returns 0, or -1 when a function is NULL.
int apkrt_set_video_decoders(const struct apkrt_video_decoders *decoders);

// MARK: - Video encoders (ADR-0060, the encoders' amendment)

/// The runtime's limits on what reaches the host's encoders (guest_interface.h's video_encoder): a picture's width and
/// height, a frame's bytes, and the encoders of a process at once.
#define APKRT_VIDEO_ENCODER_MAX_DIMENSION 4096u
#define APKRT_VIDEO_ENCODER_MAX_FRAME (UINT64_C(1) << 25)
#define APKRT_VIDEO_ENCODER_MAX_ENCODERS 16u

/// What an encoder is made for: CREATE's fields of struct apkrt_video_encoder, each checked by the runtime.
struct apkrt_video_encoder_description {
    uint32_t type, flags, width, height;
    uint32_t bitrate, frame_rate;
    int32_t key_interval_ms;
    uint32_t profile, mode, real_time;
    uint8_t color_standard, color_range, color_transfer;
};

/// A frame for the host, in host memory for the call: NV12 as struct apkrt_video_encoder has it, its rows checked;
/// `size` 0 for the end of the stream alone.
struct apkrt_video_input {
    const void *data;
    uint64_t size;
    uint32_t stride, slice_height;
    int64_t time_us;
    uint32_t flags;  // APKRT_VIDEO_ENCODER_END_OF_STREAM, _KEY_FRAME
};

/// A unit as the host holds it, valid until its pop or the encoder's flush or destroy.
struct apkrt_video_unit {
    const void *data;
    uint64_t size;
    int64_t time_us;
    uint32_t flags;  // APKRT_VIDEO_ENCODER_END_OF_STREAM, _KEY_FRAME, _CONFIG
};

/// For graphics/host: the guest's video encoders. The runtime has checked what reaches them and keeps the IDs; the
/// encoders see a handle of theirs, never 0. The runtime calls an encoder's functions one at a time, under a lock of
/// that encoder alone, on the calling guest thread; they may block on the host's encoder, never on the guest:
/// - create: 0 with the handle; -EINVAL for a stream they do not make, -ENOMEM;
/// - room: 0 when the encoder takes a frame, -EAGAIN until units are popped; asked before the frame's bytes are copied;
/// - encode: a frame, or the end of the stream alone: 0, -EAGAIN as room's, -EINVAL after the end of the stream;
/// - encode_buffer: a frame from the guest's hardware buffer (apkrt_video_target, as the decoders' render has it),
///   scaled to the encoder's size, with KEY_FRAME or no flag: as encode's, and -EINVAL for a buffer they do not read;
///   the encoder has read it when the call returns;
/// - peek: 0 with the oldest unit in the order of the frames, which stays; -EAGAIN while there is none;
/// - pop: the unit peek gave goes;
/// - set_bitrate: for the frames from here on: 0;
/// - flush: every frame and unit goes, and the next frame is a key frame;
/// - destroy: last, once no call on the encoder runs.
/// An answer other than 0 outside -4095..-1 reaches the guest as -EIO. An encoder stays with the functions that made
/// it, so the context must live as long as the process.
struct apkrt_video_encoders {
    int (*create)(void *context, const struct apkrt_video_encoder_description *description, uint64_t *handle);
    int (*room)(void *context, uint64_t handle);
    int (*encode)(void *context, uint64_t handle, const struct apkrt_video_input *input);
    int (*encode_buffer)(void *context, uint64_t handle, const struct apkrt_video_target *source, int64_t time_us,
                         uint32_t flags);
    int (*peek)(void *context, uint64_t handle, struct apkrt_video_unit *unit);
    void (*pop)(void *context, uint64_t handle);
    int (*set_bitrate)(void *context, uint64_t handle, uint32_t bitrate);
    int (*flush)(void *context, uint64_t handle);
    void (*destroy)(void *context, uint64_t handle);
    void *context;
};

/// For graphics/host: sets the video encoders' functions, which the runtime copies, or takes them away with NULL.
/// Returns 0, or -1 when a function is NULL.
int apkrt_set_video_encoders(const struct apkrt_video_encoders *encoders);

// MARK: - Cameras (ADR-0073)

/// The runtime's limits on the host's cameras (guest_interface.h's camera): the cameras listed, those open at once,
/// a camera's streams, its facts' bytes, the frames whose tokens the guest holds at once per camera (as many as a
/// camera2 stream's buffers), the single captures waiting per camera, and a JPEG's bytes.
#define APKRT_CAMERA_MAX_CAMERAS 4u
#define APKRT_CAMERA_MAX_OPEN 2u
#define APKRT_CAMERA_MAX_STREAMS 4u
#define APKRT_CAMERA_MAX_FACTS (16u << 10)
#define APKRT_CAMERA_MAX_WAITING 8u
#define APKRT_CAMERA_MAX_JPEG (UINT64_C(32) << 20)

/// A captured frame as the host holds it, valid until its pop or the camera's flush or close: the guest's frame but
/// its JPEG fields (each PRIVATE or YUV stream's token never 0 and not one that waits, its timestamp on Darwin's
/// CLOCK_UPTIME_RAW, which the runtime shifts onto the guest's CLOCK_BOOTTIME), and a JPEG stream's bytes.
struct apkrt_camera_capture {
    struct apkrt_camera_frame frame;
    const void *jpeg;
    uint64_t jpeg_size;
};

/// For the host: the guest's cameras (ADR-0073). The runtime has checked what reaches them (indices below count's,
/// streams and controls against the facts the host gave, the guest's bytes copied into host memory) and keeps the
/// IDs; the cameras see a handle of theirs, never 0. The runtime calls an open camera's functions one at a time,
/// under a lock of that camera alone, on the calling guest thread; they may block on the host, never on the guest:
/// - count: the cameras, at most APKRT_CAMERA_MAX_CAMERAS;
/// - facts: camera's facts (guest_interface.h's list) into `data`, `*size` their bytes; -ENOSPC with `*size` for a
///   capacity too small;
/// - open: 0 with the handle; -EBUSY while the host's camera is taken, -EACCES when iOS denies it, -ENOMEM;
/// - configure: the streams, in place of those before, ending the requests; -EINVAL for a combination it cannot run;
/// - request: a request's controls, its number, the streams it captures into and APKRT_CAMERA_REPEATING or 0;
///   -EAGAIN past APKRT_CAMERA_MAX_WAITING single captures;
/// - stop_repeating: the repeating request ends after the frame in progress;
/// - peek: 0 with the oldest captured frame, which stays; -EAGAIN while there is none;
/// - pop: the frame peek gave goes; its tokens wait for render, render_window or discard;
/// - render, discard, render_window: as the video decoders' (above), for a camera's tokens; render_window's flags also
///   hold APKRT_CAMERA_TRANSFORM's bits, the frame's turn;
/// - flush: every waiting request and captured frame goes, the waiting tokens too;
/// - close: last, once no call on the camera runs;
/// - torch: a camera's torch on (`on` 1) or off (0) while this process does not hold that camera open (the runtime
///   answers -ENODEV first for a camera whose facts have no flash, then -EBUSY while it is open, and calls it under
///   the lock an open of that camera takes): 0 once set, -ENODEV without a torch, -EBUSY while another app holds
///   the camera, -EIO when the host could not set it. It may be NULL: the op answers -ENODEV. A host's open turns a
///   torch it set off, as Android does when an app opens the camera.
/// Once the host lost a camera (iOS interrupted its capture, in the background or for another app, or another open
/// took it, ADR-0073 decision 9), configure, request and peek answer -ENODEV until its close.
/// An answer other than 0 outside -4095..-1 reaches the guest as -EIO. A camera stays with the functions that opened
/// it, so the context must live as long as the process.
struct apkrt_cameras {
    uint32_t (*count)(void *context);
    int (*facts)(void *context, uint32_t camera, void *data, size_t capacity, size_t *size);
    int (*open)(void *context, uint32_t camera, uint64_t *handle);
    int (*configure)(void *context, uint64_t handle, const struct apkrt_camera_stream *streams, uint32_t count);
    int (*request)(void *context, uint64_t handle, const struct apkrt_camera_controls *controls, uint64_t number,
                   uint32_t targets, uint32_t flags);
    void (*stop_repeating)(void *context, uint64_t handle);
    int (*peek)(void *context, uint64_t handle, struct apkrt_camera_capture *capture);
    void (*pop)(void *context, uint64_t handle);
    int (*render)(void *context, uint64_t handle, uint64_t token, const struct apkrt_video_target *target);
    void (*discard)(void *context, uint64_t handle, uint64_t token);
    int (*render_window)(void *context, uint64_t handle, uint64_t token, uint64_t window, int64_t time_ns,
                         uint32_t flags);
    int (*flush)(void *context, uint64_t handle);
    void (*close)(void *context, uint64_t handle);
    void *context;
    // Last, after context: initializers that end at context keep meaning "no torch".
    int (*torch)(void *context, uint32_t camera, int on);
};

/// For the host: sets the cameras' functions, which the runtime copies, or takes them away with NULL. Returns 0, or
/// -1 when a function other than torch is NULL.
int apkrt_set_cameras(const struct apkrt_cameras *cameras);

// MARK: - Media players (ADR-0060 e2e1)

/// The runtime's limits on what reaches the host's players (guest_interface.h's media_player): the players of a
/// process at once, a URL's bytes, a DATA's bytes, the frames that wait for their RENDER or DISCARD at once, the
/// tracks of a source, and the lifecycle records that wait for room in a player's pipe.
#define APKRT_MEDIA_PLAYER_MAX_PLAYERS 32u
#define APKRT_MEDIA_PLAYER_MAX_URL 8192u
#define APKRT_MEDIA_PLAYER_MAX_DATA (UINT64_C(1) << 20)
#define APKRT_MEDIA_PLAYER_MAX_WAITING 4u
#define APKRT_MEDIA_PLAYER_MAX_TRACKS 64u
#define APKRT_MEDIA_PLAYER_MAX_BACKLOG 64u

/// A player's source as the runtime has checked it: an enum apkrt_media_player_source; FD's descriptor (the
/// runtime's duplicate, open until the player's destroy has returned), its offset and length within the file; URL's
/// http or https URL (`url_size` bytes, no NUL, in host memory for the call); CALLBACK's length (-1: unknown).
struct apkrt_media_player_source_info {
    uint32_t kind;
    int fd;
    int64_t offset, length;
    const char *url;
    size_t url_size;
};

/// What STATUS gives: the position and duration (-1: none) in microseconds, the video's size (0 without video) and
/// flags (APKRT_MEDIA_PLAYER_PLAYING).
struct apkrt_media_player_state {
    int64_t position_us, duration_us;
    uint32_t width, height, flags;
};

/// For graphics/host: the guest's media players (ADR-0060 e2e1). The runtime has checked what reaches them and keeps
/// the IDs; the players see a handle of theirs, never 0. The runtime calls a player's functions one at a time, under
/// a lock of that player alone, on the calling guest thread; they may block on the host's player, never on the guest
/// (a CALLBACK source's bytes come from the guest only through READ records and `data`):
/// - create: 0 with the handle, the player's records going to apkrt_media_player_post with `player`; -ENOMEM;
/// - source: once, before prepare; the source as above: 0, or -EINVAL for one they do not take;
/// - prepare: the source loads, after which they post PREPARED (with VIDEO_SIZE before it for a video) or ERROR;
/// - start, pause: 0;
/// - seek: to `time_us` by `mode` (MediaPlayer's SEEK_*, 0 to 3), after which they post SEEK_DONE; every frame that
///   waits stays the guest's to render or discard;
/// - status: 0 with the state;
/// - set: a key of enum apkrt_media_player_key with its value, in its range: 0;
/// - tracks: up to `capacity` records into `tracks` and the source's count of them: 0;
/// - data: the bytes of the READ of `token` (size 0: the end), or `flags` APKRT_MEDIA_PLAYER_READ_FAILED;
/// - render, render_window, discard: a FRAME's token as the video decoders' (apkrt_video_decoders);
/// - destroy: last, once no call on the player runs; every waiting token and the READ end with it.
/// An answer other than 0 outside -4095..-1 reaches the guest as -EIO. A player stays with the functions that made
/// it, so the context must live as long as the process.
struct apkrt_media_players {
    int (*create)(void *context, uint64_t player, uint64_t *handle);
    int (*source)(void *context, uint64_t handle, const struct apkrt_media_player_source_info *source);
    int (*prepare)(void *context, uint64_t handle);
    int (*start)(void *context, uint64_t handle);
    int (*pause)(void *context, uint64_t handle);
    int (*seek)(void *context, uint64_t handle, int64_t time_us, uint32_t mode);
    int (*status)(void *context, uint64_t handle, struct apkrt_media_player_state *state);
    int (*set)(void *context, uint64_t handle, uint32_t key, uint64_t value);
    int (*tracks)(void *context, uint64_t handle, struct apkrt_media_player_track *tracks, uint32_t capacity,
                  uint32_t *count);
    void (*data)(void *context, uint64_t handle, uint64_t token, const void *bytes, size_t size, uint32_t flags);
    int (*render)(void *context, uint64_t handle, uint64_t token, const struct apkrt_video_target *target);
    int (*render_window)(void *context, uint64_t handle, uint64_t token, uint64_t window, int64_t time_ns,
                         uint32_t flags);
    void (*discard)(void *context, uint64_t handle, uint64_t token);
    void (*destroy)(void *context, uint64_t handle);
    void *context;
};

/// For graphics/host: sets the media players' functions, which the runtime copies, or takes them away with NULL.
/// Returns 0, or -1 when a function is NULL.
int apkrt_set_media_players(const struct apkrt_media_players *players);

/// For graphics/host: one record of `player`'s (create's) to the guest, from any thread, never waiting. The records
/// keep their order. A FRAME (token not 0 and not one that waits) is written only when no lifecycle record waits and
/// the pipe has room, and fewer than APKRT_MEDIA_PLAYER_MAX_WAITING wait: else -EAGAIN, and the host drops the frame.
/// A READ needs no other READ waiting (-EBUSY). Any other record waits in order for room in the pipe, at most
/// APKRT_MEDIA_PLAYER_MAX_BACKLOG of them (-ENOSPC past them: a guest that does not read). Returns 0; -EBADF for a
/// player not there or destroyed; -EINVAL for a record that does not hold (its type, reserved not 0, a READ above
/// APKRT_MEDIA_PLAYER_MAX_DATA or at an offset below 0).
int apkrt_media_player_post(uint64_t player, const struct apkrt_media_player_event *event);

// MARK: - PDF documents (android.graphics.pdf)

/// A page's size as the host reads it (guest_interface.h's struct apkrt_pdf): in points, rotation applied, and the
/// rotation, 0, 90, 180 or 270.
struct apkrt_pdf_page {
    double width, height;
    uint32_t rotation;
};

/// What the host draws a page into: the runtime's own memory, `height` rows of `stride` bytes, `width` pixels each,
/// RGBA_8888 premultiplied, holding the guest's pixels, which the page is drawn over; `matrix` maps the page's points
/// as shown (origin top left, y down) to these pixels, as guest_interface.h's, and is finite and invertible; `flags`
/// APKRT_PDF_RENDER_PRINT.
struct apkrt_pdf_target {
    void *pixels;
    uint32_t width, height, stride, flags;
    double matrix[6];
};

/// For graphics/host: the guest's PDF documents (PdfRenderer). The runtime has checked what reaches them and keeps the
/// IDs; the host sees a handle of its own, never 0. The runtime calls a document's functions one at a time, under a
/// lock of that document alone, on the calling guest thread:
/// - open: `fd` the runtime's duplicate of the guest's file, open until close has returned, which the host reads at
///   offsets from 0 to `size` without moving its offset (a reader that may outlive close duplicates it); `password`
///   NULL or `password_size` bytes without a NUL. 0 with the handle, the page count and the flags
///   (APKRT_PDF_SCALE_FOR_PRINTING); -EACCES for a password missing or wrong; -EBADMSG for bytes that are not a PDF
///   it can read; -EIO when the file could not be read to `size`; -EMFILE; -ENOMEM;
/// - page: a page below the count: 0 with its size;
/// - render: a page below the count into `target`: 0;
/// - close: last, once no call on the document runs.
/// An answer other than 0 outside -4095..-1 reaches the guest as -EIO. The context must live as long as the process.
struct apkrt_pdf_documents {
    int (*open)(void *context, int fd, int64_t size, const char *password, size_t password_size, uint64_t *handle,
                uint32_t *pages, uint32_t *flags);
    int (*page)(void *context, uint64_t handle, uint32_t page, struct apkrt_pdf_page *size);
    int (*render)(void *context, uint64_t handle, uint32_t page, const struct apkrt_pdf_target *target);
    void (*close)(void *context, uint64_t handle);
    void *context;
};

/// For graphics/host: sets the PDF documents' functions, which the runtime copies, or takes them away with NULL.
/// Returns 0, or -1 when a function is NULL.
int apkrt_set_pdf_documents(const struct apkrt_pdf_documents *documents);

// MARK: - The frame clock and touches (ADR-0036, decisions 1 to 3)
//
// For the app: the ticks of its display link and the motion events of its view go to the guest's vsync and
// input channels (guest_interface.h). Every function may be called from any thread; none blocks, and none
// runs guest code.

/// A tick of the display link: its timestamp and targetTimestamp in nanoseconds on CLOCK_UPTIME_RAW, the
/// guest's CLOCK_MONOTONIC. The tick goes to every vsync channel that asked for one since its last, which
/// keeps only the newest. A tick whose period (target_time - time) differs by more than 1 % from the current
/// one makes it the current one and wakes every channel, for the refresh-rate callbacks.
void apkrt_vsync_post(int64_t time, int64_t target_time);

/// For graphics/host: the display's refresh grid, for presentation times on it (ADR-0041 decision 11): the last
/// tick's time and the period as that tick left it, both of the same tick. A NULL pointer is skipped. Returns 0,
/// or -1 before the first tick, filling nothing.
int apkrt_vsync_grid(int64_t *time_ns, int64_t *period_ns);

/// For the app: the vsync while its display link does not fire, the scene in the background. Android's display
/// service answers a requested vsync for a stopped app too, at a synthetic 60 Hz with the display off, and only a
/// delivered vsync removes the sync barrier a traversal posts; so here, while it is on, each request of a vsync
/// channel gets one tick, on the grid of the last tick at `period_ns` (at least a 60th of a second; the app passes
/// the session's frame-rate limit when it is lower), from a thread of the runtime. Without a request nothing ticks.
/// A tick of the display link from after the call turns it off by itself; a `period_ns` of 0 or less turns it off too.
void apkrt_vsync_background(int64_t period_ns);

/// A new input channel, whose ID the host sends with APKRT_EVENT_INPUT_QUEUE_CREATED. Returns the ID, from 1,
/// never reused; 0 without memory. The events posted before the guest's queue connects wait in it.
uint64_t apkrt_input_add(void);

/// For the host (ADR-0067 step 2): the channel `id` divides the posted pointer coordinates (x, y and touch_major, in
/// pixels) by 1/`scale` -- it multiplies them by `scale`, 0.25 to 1 (1, the default, is no change) -- so the host
/// posts in the visible window's pixels and the guest's queue sees the render window's pixels; other axes (pressure,
/// scroll, relative, joystick) are untouched. Pair it with the window's apkrt_window_set_render_scale, the same
/// scale. Returns 1 on success, 0 for an unknown channel or a scale outside 0.25 to 1 (NaN included).
int apkrt_input_set_scale(uint64_t id, double scale);

/// Posts a motion event (struct apkrt_motion_event) to the input channel `id`, after those before it.
/// `pointer_ids` holds `pointer_count` IDs, 1 to APKRT_MOTION_POINTERS of them, rising, each 0 to 31;
/// `sample_times` holds `sample_count` times, the history's oldest first and the event's own last; `coords`
/// holds sample_count × pointer_count places, by sample, then pointer index. As Android's reader makes them,
/// `action` is a MOVE, the only one with history; DOWN or UP of one pointer; CANCEL; or POINTER_DOWN or
/// POINTER_UP of two pointers or more, with the index of its pointer. A MOVE keeps its newest
/// APKRT_MOTION_SAMPLES samples.
/// A full channel (256 events) keeps the guest's gestures whole, as Android's dispatcher does. It merges the
/// oldest pair of neighbouring MOVEs with the same pointers and down time for a MOVE, which counts as the last
/// event (the earlier's samples become the later's history, keeping the newest APKRT_MOTION_SAMPLES), and
/// drops the MOVE when no pair can merge. It takes UP, POINTER_UP and CANCEL, up to 17 events beyond 256. It
/// refuses a DOWN, and ends the gesture at a POINTER_DOWN with a CANCEL of the pointers the guest has; the rest
/// of such a gesture is refused, its UP or CANCEL included, also once the channel has room again.
/// Returns 1 when the channel took the event, else 0: an unknown ID, a channel whose queue has closed, an
/// event that is not sound, one the channel refuses, or no memory.
int apkrt_input_post(uint64_t id, int32_t action, int64_t down_time, uint32_t pointer_count,
                     const int32_t *pointer_ids, uint32_t sample_count, const int64_t *sample_times,
                     const struct apkrt_pointer_coords *coords);

/// The other kinds of input record (ADR-0068, step 0): a key, a text edit and a device change, queued with the
/// motion events in the order they were posted. A key's action is DOWN 0 or UP 1 and its key code 0 or more; a
/// text's op is below APKRT_TEXT_OPS and its length at most APKRT_TEXT_BYTES; a device's op is below
/// APKRT_DEVICE_OPS, its ID 1 or more and its name ends within its 64 bytes. They fill the `kind` themselves.
/// A full channel (256 records) refuses them, since the guest's keys and edits cannot be merged; the 17 records
/// beyond 256 stay for the ends of an open gesture, and a gesture's merging and refusing are not disturbed.
/// Each returns 1 when the channel took the record, else 0:
/// an unknown ID, a channel whose queue has closed, a record that is not sound, a full channel, no memory.
int apkrt_input_post_key(uint64_t id, const struct apkrt_key_event *event);
int apkrt_input_post_text(uint64_t id, const struct apkrt_text_event *event);
int apkrt_input_post_device(uint64_t id, const struct apkrt_device_event *event);

/// A controller's or a mouse's motion (ADR-0068 decision 5), queued with the others in the order they were posted; it
/// fills the `kind` itself and zeroes the reserved words. Refused (0) when `event` is null, its action is none of
/// MOVE, HOVER_MOVE, SCROLL, HOVER_ENTER, HOVER_EXIT, BUTTON_PRESS and BUTTON_RELEASE, its device ID is under 1, its
/// source is 0, its tool type is not 0 to 5, its axis count is over APKRT_AXES_MAX, an axis is outside 0 to
/// APKRT_AXIS_LIMIT - 1, named twice or not finite, or the channel is full. A full channel (256 records) instead
/// replaces its newest axes record of the same device, source and action when that action is MOVE or HOVER_MOVE (a
/// stick that moves faster than the guest reads keeps its newest report, as touch MOVEs merge), and refuses the
/// other actions, which the guest must see each.
int apkrt_input_post_axes(uint64_t id, const struct apkrt_axes_event *event);

/// A mouse's or trackpad's report (ADR-0068 decision 5, the mouse step), which the runtime turns into the records
/// Android 15 makes of a mouse (measured with a `uinput` mouse, fixtures/expected/mouse-test.logcat), queued whole
/// with the others in the order they were posted. `event` is an apkrt_axes_event of a mouse source
/// (AINPUT_SOURCE_MOUSE, bit 0x2002 of `source`, not 0) and tool type (MOUSE 3 for a mouse or trackpad) whose action is
///  - HOVER_MOVE (7): the pointer moved to AXIS_X and AXIS_Y (the window's pixels), by AXIS_RELATIVE_X and _Y; the
///    first move, or the first after a HOVER_EXIT, is a HOVER_ENTER, a move with a button held is the touch's MOVE;
///  - BUTTON_PRESS (11) or BUTTON_RELEASE (12): `button_state` is the buttons held after the event (BUTTON_PRIMARY 1,
///    SECONDARY 2, TERTIARY 4, BACK 8, FORWARD 16). The first of the primary three makes HOVER_EXIT, DOWN and
///    BUTTON_PRESS; one more makes a MOVE and its BUTTON_PRESS; a release makes BUTTON_RELEASE and, once none is left,
///    UP and a HOVER_ENTER, else a MOVE. BACK and FORWARD make a key (KEYCODE_BACK 4, KEYCODE_FORWARD 125) and a hover
///    move. The button's bit is the record's action button;
///  - SCROLL (8): AXIS_VSCROLL and AXIS_HSCROLL in lines, positive up and right as MotionEvent counts them (a wheel
///    turned forward, one tilted to the right), after a hover move of its own; fractions are allowed (a trackpad's
///    two-finger scroll);
///  - HOVER_EXIT (10): the pointer left the window.
/// The position is the last one given when a record has none. Returns 1 when the channel took all the records the
/// report makes, else 0 and nothing changed: a record that is not sound as for apkrt_input_post_axes, an action other
/// than those, a source that is not a mouse's, a button the runtime has no word for, or too little room in the
/// channel (a move then replaces the newest waiting one of its kind, as a stick's does).
int apkrt_input_post_mouse(uint64_t id, const struct apkrt_axes_event *event);

/// Posts a record to a WebView channel (ADR-0056 step a), for the host's WKWebView side (Swift). `type` is an
/// apkrt_webview_record_type and `request_id` the CALL it answers or the record the guest must ANSWER, or 0 for a plain
/// event; `bytes`/`length` are the payload, which the runtime frames and, past APKRT_WEBVIEW_RECORD_MAX, splits into
/// APKRT_WEBVIEW_MORE records; a writer thread drains the queue so this never blocks. The guest reads the records with
/// the header-only WebViewReader (APKRuntime/apkrt_webview_reader.h). Returns 0, or a negative errno: -ENOENT for a
/// token with no channel, -EFAULT for NULL bytes with a non-zero length, -ENOMEM without memory.
int32_t apkrt_webview_post(uint64_t token, uint32_t type, uint64_t request_id, const void *bytes, uint32_t length);

/// Closes a WebView channel from the host side (the DESTROYED path): the guest's reader meets EOF once it has read
/// what was queued. REMOVE is the guest-initiated close; this is the host-initiated one. Returns 0, or -ENOENT for a
/// token with no channel.
int32_t apkrt_webview_close(uint64_t token);

// MARK: - Audio output (ADR-0036, decisions 4 to 6)
//
// The guest's libaaudio opens output streams through the runtime (guest_interface.h), which keeps each stream's ring
// of interleaved float32 frames and its state, and asks the host for a node that plays it. A stream's handle is the
// runtime's: at least 64 (its slot's generation above the slot's index), so a host may keep smaller IDs for its own
// streams, and never valid again once the stream is closed. Start, pause and stop never reach the host:
// its node plays from the open to the close, and a stream that does not play reads nothing.

/// The hardware a stream opens on, as the host's audio session reports it.
struct apkrt_audio_hardware {
    double sample_rate;         // Hz
    double io_buffer_duration;  // seconds; the stream's burst is this long, in frames at the stream's rate to the
                                // nearest (halves up), at least 1
};

/// The host's side of the guest's audio output (apkrt_set_audio_host).
struct apkrt_audio_host {
    void *context;  // passed to both functions
    /// Opens `stream`: `channels` interleaved float32 channels at `sample_rate` Hz, 0 for the hardware's rate;
    /// `performance_mode` is AAudio's, NONE 10, POWER_SAVING 11 or LOW_LATENCY 12. Fills `hardware` and returns 0,
    /// or returns -1 when it cannot. From then on until close returns, the host's render block reads the stream with
    /// apkrt_audio_read.
    int (*open)(void *context, uint64_t stream, double sample_rate, int32_t channels, int32_t performance_mode,
                struct apkrt_audio_hardware *hardware);
    /// The stream is closed: once for each open that returned 0, disconnected streams included.
    void (*close)(void *context, uint64_t stream);
};

/// For the app: the host's audio side, for the streams opened from now on; NULL removes it, and the guest's opens
/// fail then. Both functions run on the guest thread that opens or closes a stream, inside its syscall, where the
/// runtime holds no lock: they may block, and may call apkrt_audio_disconnected and apkrt_audio_set_output. Returns
/// 0, or -1 when `host` lacks open or close.
int apkrt_set_audio_host(const struct apkrt_audio_host *host);

/// For the render block, on the real-time thread: copies up to `frames` frames of the stream's ring, interleaved
/// float32, into `buffer` and returns how many; `host_time` is the first one's AudioTimeStamp.mHostTime, for the
/// guest's timestamps. A stream that does not play (not started, paused, stopped and played out, disconnected, closed
/// or unknown) gives 0. A started one whose guest wrote too little gives what there is, and counts an xrun once the
/// stream has played since its start. It never blocks, takes no lock, allocates nothing and runs no guest code; a
/// call for a closed stream is harmless. One thread at a time reads a stream: its node's render block.
int64_t apkrt_audio_read(uint64_t stream, float *buffer, int64_t frames, uint64_t host_time);

/// For the app: a route change changed the hardware's rate or burst, so the stream is DISCONNECTED, and the guest's
/// error callback follows. The host drops its node itself; the close still comes.
void apkrt_audio_disconnected(uint64_t stream);

/// For the app, after each start of its engine and after each route change that disconnects no stream: the output's
/// AudioUnit, whose audio workgroup (kAudioOutputUnitProperty_OSWorkgroup) the guest's stream threads join, and the
/// output's latency in nanoseconds, from a render to the speaker, which the guest's timestamps add. NULL, with the
/// latency as it is, when the engine stops or an interruption begins. The workgroup may be stale by then (iOS stops
/// the engine in the background without a word): a thread whose join fails goes on without it. The runtime reads the
/// property with the AudioToolbox the unit comes from, so the app need not link AudioToolbox for it.
void apkrt_audio_set_output(void *audio_unit, int64_t output_latency);

// MARK: - Audio input (ADR-0064)
//
// The guest's input streams (audio_open with direction 1) open on the host's input, which captures into the runtime's
// ring with apkrt_audio_input_write; the guest drains it with audio_read. Opening needs the microphone grant, and a
// stream is disconnected when the grant is revoked (apkrt_permission_answer with APKRT_PERMISSION_DENIED).

/// The host's side of the guest's audio input (apkrt_set_audio_input_host).
struct apkrt_audio_input_host {
    void *context;  // passed to both functions
    /// Opens the input `stream`: `channels` interleaved float32 channels at `sample_rate` Hz, 0 for the hardware's
    /// rate; `performance_mode` is AAudio's (NONE 10, POWER_SAVING 11 or LOW_LATENCY 12) for the IO buffer. Fills
    /// `hardware` as the output's open does and returns 0, or returns -1 when it cannot (no microphone, a session
    /// that refuses recording). From then on until close returns the host captures with apkrt_audio_input_write.
    int (*open)(void *context, uint64_t stream, double sample_rate, int32_t channels, int32_t performance_mode,
                struct apkrt_audio_hardware *hardware);
    /// The stream is closed or disconnected for good: once for each open that returned 0.
    void (*close)(void *context, uint64_t stream);
};

/// For the app: the host's input side, for the streams opened from now on; NULL removes it, and the guest's opens
/// answer -ENODEV then. Both functions run on the guest thread that opens or closes a stream, inside its syscall,
/// where the runtime holds no lock. Returns 0, or -1 when `host` lacks open or close.
int apkrt_set_audio_input_host(const struct apkrt_audio_input_host *host);

/// For the capture thread: appends up to `frames` interleaved float32 frames to the stream's ring and returns how
/// many it took. A stream that is not STARTING or STARTED takes none (the guest has not started it, or has stopped
/// or paused it); the first call after a start makes it STARTED. A ring that is full drops its oldest frames and
/// counts an xrun. It never blocks, takes no lock, allocates nothing and runs no guest code; a call for a closed
/// stream is harmless. `host_time` is the first frame's AudioTimeStamp.mHostTime. One thread at a time writes a stream.
int64_t apkrt_audio_input_write(uint64_t stream, const float *buffer, int64_t frames, uint64_t host_time);

/// The stream's xruns so far, as AAudioStream_getXRunCount gives them, for the host's log, also inside the host's
/// close; 0 for a closed or unknown stream.
int32_t apkrt_audio_xruns(uint64_t stream);

/// A host audio source: sound the host plays itself (the media players' AVPlayer) that passes through the runtime's
/// audio effects (audio_effect) and into the Visualizer's tap, as an output stream of the same session does.
/// open: a source for `session` (the app's audio session of the player, 0 for none), or 0 when all APKRT_AUDIO_SOURCES
/// are in use. process: plays `frames` interleaved float32 frames of `channels` (1 to APKRT_AUDIO_CHANNELS) channels at
/// `rate` Hz in place through the effects of the source's session and then those of the whole mix, and gives the result
/// to the tap; for a handle that is not open, or channels the effects do not handle, it leaves them as they are. It
/// takes no lock and makes no allocation, so it can run on the host's audio thread, and it may run while the source
/// closes. close: the source is gone; it waits for a process under way.
uint64_t apkrt_audio_source_open(int32_t session);
void apkrt_audio_source_process(uint64_t source, float *frames, int64_t count, int32_t channels, double rate);
void apkrt_audio_source_close(uint64_t source);
/// The source's volumes of the left and the right channel, 0 to 1 each (anything else is clamped), which `process`
/// applies before the effects, as Android's mixer applies a track's volume before the session's effects; they move over
/// one `process` call. Of two or more channels the first gets `left` and the second `right`, any other and a mono
/// source the mean. 1 at the open.
void apkrt_audio_source_set_volume(uint64_t source, float left, float right);
/// The speed the host plays the source at (1 at the open; anything outside 0.05 to 8 is clamped). Below 1 the host's
/// blocks come further apart (a player's tap gets one per 93 ms at speed 1 and one per 373 ms at 0.25), so the
/// Visualizer's tap counts the source as playing for 200 ms divided by the speed after its last block, not 200 ms.
void apkrt_audio_source_set_speed(uint64_t source, float speed);

// MARK: - Host code on guest threads (ADR-0030)

/// 1 when the calling thread is a guest thread, else 0.
int apkrt_is_guest_thread(void);

/// Calls the guest function at `function` with up to eight integer or pointer arguments and returns
/// its x0. On a guest thread the function runs as guest code, and the caller's side (host code, or
/// the runtime's own code) holds again once it returns (ADR-0025, decision 5; ADR-0030, A2). On a
/// host thread it is a plain call. graphics/host calls the app's callbacks this way, on guest
/// threads only (ADR-0030, decision 5).
uint64_t apkrt_call_guest(uint64_t function, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5, uint64_t a6, uint64_t a7);

/// Fills a front lib's host table (ADR-0030, decision 3): slot n, from 1 to `length` - 1, gets the
/// host function of the n-th name in tools/frontgen's list for the lib. Returns 0, or nonzero when it
/// cannot: a `hash` or `length` other than its list's, a host library that does not load. Slot 0 is
/// the runtime's entry, which the runtime writes after a provider succeeded. The provider runs on the
/// guest thread whose front lib binds its table, as host code: no runtime signal interrupts it.
typedef int (*apkrt_host_provider)(void *context, void **table, size_t length, uint64_t hash);

/// Sets the provider of the front lib `name` (tools/frontgen's names: "vulkan", "gles", "egl"), before
/// the program starts; a NULL `provider` removes it. Returns 0, or -1 when `name` is empty or longer
/// than 63 bytes, or 8 providers are set already.
int apkrt_set_host_provider(const char *name, apkrt_host_provider provider, void *context);

/// Sets the OpenGL ES version that ro.opengles.version gives (ADR-0044 d)), as major << 16 | minor: 0x30001 while
/// ANGLE draws on its Vulkan backend, 0x30000, the default, on Metal. graphics/host's minato_graphics_set_angle_backend
/// calls it, before the program starts, as the providers are set. Returns 0, or -1 for another version.
int apkrt_set_opengles_version(uint32_t version);

/// Sets the device profile of the program (ADR-0065): the names android.os.Build reads (manufacturer, brand, model,
/// device, product, hardware, the SoC's) and nothing else, in place of the host's own, before the program starts, as
/// the property area is built then. `name` is "pixel" or "galaxy"; NULL or "" is the default, the host's own (Apple,
/// the host's hw.machine). Returns 0, or -1 for another name, which leaves the profile as it was. The GPU strings
/// follow in a later step; nothing here touches attestation, build tags or the debuggable flag.
int apkrt_set_device_profile(const char *name);

/// Sets the program's FPS unlock (ADR-0066): 60 or 120 frames per second, 0 for none (the default), before the program
/// starts. With one, the loader preloads /system/lib64/libminato-frame-rate.so and resolves il2cpp_add_internal_call
/// and mono_add_internal_call, by import and by dlsym alike, to its wrappers, which raise a targetFrameRate the app
/// sets below the unlock, or -1, to it; without one nothing is loaded and nothing changes. Returns 0, or -1 for another
/// rate, which leaves the unlock as it was.
int apkrt_set_frame_rate_unlock(int rate);

/// Whether the app holds android.permission.INTERNET (ADR-0054 step c2a), from its manifest. Without it, AF_INET and
/// AF_INET6 sockets answer EPERM, as netd's BPF program makes Android's kernel answer, and the guest's DNS proxy answers
/// only from the hosts file, failing every other name and address as Android's proxy fails a uid whose networking is
/// blocked, without the host's resolver. Granted until set. Only before the program starts: 0, or -1
/// once a start was tried, from which on the process keeps what it has.
int apkrt_set_internet(int granted);

/// Whether the app may install other apps (REQUEST_INSTALL_PACKAGES; PackageManager.canRequestPackageInstalls, as an
/// app that installs an APK asks). Denied by default, unlike INTERNET: the host grants it in its settings flow. The
/// runtime publishes the value as the system property minato.install_sources ("0"/"1"), which the framework reads at
/// start for the initial canRequestPackageInstalls(); a run-time grant comes through the host's answer to
/// APKRT_REQUEST_ASK_INSTALL_SOURCES (APKRT_EVENT_INSTALL_SOURCES_RESULT), which the framework applies to its own state
/// because the guest's property area is a start snapshot. Only before the program starts: 0, or -1 once a start was
/// tried.
int apkrt_set_install_sources(int granted);

// MARK: - Sensors (ADR-0061)

/// The host's CoreMotion side. The hub calls start and stop on the thread that enabled or disabled the sensor: a guest
/// thread (which may be on a small signal stack), or a runtime sweep closing the queue's descriptor while it holds an
/// internal lock. So start and stop must be quick and only record what to do — begin the CoreMotion work and make the
/// apkrt_sensor_push calls on the host's own thread, and never block in start or stop.
struct apkrt_sensor_host {
    void *context;
    /// Begin, or re-rate, updates for `type` (an Android ASENSOR_TYPE_ number the host reported available) at
    /// `period_ns` (the guest's request, already clamped by the hub to [min_delay, max_delay]). 0, or a negative
    /// errno; a failure makes the hub report no event for the type until a later enable.
    int (*start)(void *context, int32_t type, int64_t period_ns);
    /// Stop updates for `type`. No apkrt_sensor_push for it after stop returns.
    void (*stop)(void *context, int32_t type);
};

/// Registers the host and the sensors CoreMotion can feed (a subset of the types the hub offers, by Android
/// ASENSOR_TYPE_ number). The hub's sensor list becomes `available` intersected with the offered set; a type not
/// listed answers as absent (no default sensor, enable -EINVAL). The hub copies the struct and the array, so neither
/// need outlive the call. Call once, before the guest runs; a NULL `host` or an `available_count` of 0 leaves the hub
/// with no sensor, as without a host.
void apkrt_sensor_set_host(const struct apkrt_sensor_host *host, const int32_t *available, size_t available_count);

/// The host pushes one sample for `type` (an available type whose updates it started). `values` holds `count` floats in
/// Android's order and units (count is the type's value count); `host_time_seconds` is CoreMotion's timestamp (seconds
/// since boot, no sleep), which the hub shifts onto the guest's CLOCK_BOOTTIME / elapsedRealtimeNanos base; `accuracy`
/// is a SENSOR_STATUS_ value (0 to 3). The hub drops the sample unless `count` equals the type's value count and the
/// type is available and started, and drops it when no queue has the type enabled; the floats pass through unchanged,
/// NaN and infinities included, as an Android HAL's would. Thread-safe; the guest's reads of its queue are wait-free
/// against it (they read the pipe directly), while apkrt_sensor_push itself briefly takes the hub's lock.
void apkrt_sensor_push(int32_t type, const float *values, size_t count, double host_time_seconds, int32_t accuracy);

// MARK: - Location (ADR-0063)

/// The host's CoreLocation side. The hub calls these on the thread that drove the guest op (a guest thread, possibly
/// on a small signal stack), so they must be quick and only record what to do — begin/end the CLLocationManager work
/// on the host's own queue (App point 7), never block. `accuracy` is APKRT_LOCATION_ACCURACY_FINE
/// (kCLLocationAccuracyBest) or _COARSE (kCLLocationAccuracyReduced); when the grant is coarse the hub always asks for
/// _COARSE whatever the guest requested.
struct apkrt_location_host {
    void *context;
    /// Begin or reconfigure continuous updates at `accuracy`, with a distance filter of `distance_m` metres (0: every
    /// fix). Called again when the wanted state changes.
    int (*start)(void *context, int32_t accuracy, int32_t distance_m);
    /// End continuous updates. No apkrt_location_push after stop returns (a late one the hub drops).
    void (*stop)(void *context);
    /// getCurrentLocation: deliver one fix for `token` through apkrt_location_push_single. 0, or a negative errno;
    /// a failure the hub reports to the guest as a no-fix one-shot.
    int (*request_single)(void *context, uint64_t token);
    /// The guest cancelled the getCurrentLocation for `token`; stop trying to answer it.
    void (*cancel_single)(void *context, uint64_t token);
};

/// Registers the host. The hub copies the struct, so it need not outlive the call. Call once, before the guest runs; a
/// NULL `host` leaves the hub with no host (every continuous/one-shot request is a no-op until one is set).
void apkrt_location_set_host(const struct apkrt_location_host *host);

/// The host pushes one continuous fix (CLLocationManager.didUpdateLocations). The hub stores it as the latest
/// continuous fix (so getLastKnownLocation can read it even before an explicit START), announces it with
/// APKRT_EVENT_LOCATION and a fresh sequence, and — under a coarse grant — fudges the copy it later hands the guest. A
/// fix with a negative horizontal_accuracy_m is dropped. Runs on the host's own thread; takes only the hub's lock.
void apkrt_location_push(const struct apkrt_location_fix *fix);

/// The host answers a getCurrentLocation for `token`: `fix` the one fix, or NULL for no location (a timeout or
/// failure). The hub resolves the one-shot, announces it with APKRT_EVENT_LOCATION (bit 0, and bit 2 for no-fix), and
/// keeps a fix until its APKRT_LOCATION_GET or APKRT_LOCATION_CANCEL; a no-fix needs no GET. An unknown or
/// already-resolved token is ignored. Runs on the host's own thread; takes only the hub's lock.
void apkrt_location_push_single(uint64_t token, const struct apkrt_location_fix *fix);

/// The host reports the battery: `level_percent` the charge 0..100, or -1 when
/// unknown; `state` an APKRT_BATTERY_STATE_* value (UIDevice.batteryState raw). Stores the value on any thread, also
/// before a session exists (APKRT_BATTERY_GET then reads it). While a session runs it posts APKRT_EVENT_BATTERY only
/// when the value changed since the last post, as Android's ACTION_BATTERY_CHANGED broadcasts only on a change; a
/// value set before the session is not posted but is readable with GET. Needs no permission.
void apkrt_battery_set(int32_t level_percent, int32_t state);

/// The host reports its network (ADR-0054 step d)): `state` the APKRT_NETWORK_* flags (guest_interface.h) of
/// NWPathMonitor's current path. Stores the state on any thread, also before a session exists (APKRT_NETWORK_GET then
/// reads it). While a session runs it posts APKRT_EVENT_NETWORK only when the state changed since the last post.
void apkrt_network_set(uint32_t state);

/// Writes one network-probe line to the session log (stderr): counts and families only -- how many up interfaces and
/// routable ones, the active interface's address counts by family and v6 scope, prefix-ok, a private IPv4 yes/no, the
/// MTU, the resolver's server counts, and whether sysctl NET_RT_DUMP and a default route are seen. Never an address,
/// an interface name or an SSID. A diagnostic for the network probe's design; session.cpp calls it at session start
/// under MINATO_NET_PROBE. Returns 0.
int apkrt_network_probe(void);

#ifdef __cplusplus
}
#endif

#endif
