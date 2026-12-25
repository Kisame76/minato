/* graphics/host: the host side of Minato's graphics for the app and the tests on the Mac (ADR-0029,
   ADR-0030). Plain C. */
#ifndef MINATO_GRAPHICS_H
#define MINATO_GRAPHICS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sets the providers of the front libs' host tables with the runtime (ADR-0030, decision 3), before the
   program starts: "vulkan" opens MoltenVK at `moltenvk`, "gles" and "egl" open ANGLE's libGLESv2 at
   `angle`, which holds EGL's functions as EGL_<name>. A provider fills its table from the library's
   exports; a name the library lacks gets a function that logs once and answers "not supported". A NULL
   path leaves its libs without a provider, so they answer "no driver" (the Simulator for Vulkan). With
   MoltenVK, it also sets MVK_CONFIG_LOG_LEVEL to warnings unless the environment has it, graphics/host's
   own functions stand in front of the MoltenVK functions that libvulkan's submits, surfaces, swapchains,
   acquires, presents, past presentation timings, devices and debug callbacks reach (ADR-0030, decisions 5, 12
   and 13; ADR-0041, decision 11), and minato_graphics_vulkan_scheduled becomes a provider of the runtime's
   "scheduled". With ANGLE, its own functions stand in front of the ANGLE functions that libEGL's window
   surfaces, swaps and presentation times and libGLES's debug callbacks reach, ANGLE's commit gate holds commits in the background (ADR-0029, decisions 14 to 16), and
   ANGLE's wait until its commits are scheduled becomes a provider of "scheduled" too. The windows' buffers for
   drawing by the CPU come with them (minato_graphics_set_window_buffers below), and the guest's hardware buffers
   (minato_graphics_set_hardware_buffers).
   Returns 0, or -1 when a path is longer than 1023 bytes or the runtime refused a provider. */
int minato_graphics_set_providers(const char *moltenvk, const char *angle);

/* ADR-0030 V3's check for the iPhone, host code only: opens MoltenVK at `moltenvk` as the "vulkan"
   provider does, creates an instance at Vulkan 1.3 with VK_KHR_surface and VK_EXT_metal_surface and a
   Metal surface on a CAMetalLayer, prints what they report to stdout and destroys both. Returns 0, or 1
   after printing what failed to stderr. Its own object file: project.yml links it into debug builds
   only, and there, with MINATO_GRAPHICS_PROBE set, it runs before main on the MoltenVK in the app's
   Frameworks and the app exits with its result. */
int minato_graphics_probe(const char *moltenvk);

/* ADR-0044 a)'s probe, host code only: whether the last vertex provokes in a Metal render pass set up as MoltenVK
   sets it up with Apple's private API, OpenGL mode on and setProvokingVertexMode: with MoltenVK's value for the last
   vertex, each called only when Metal responds to it, as MoltenVK does. It draws one triangle whose flat color
   differs per vertex four times (neither call, the mode only, OpenGL mode only, both) and prints to stdout which
   vertex's color it read back. Returns 0 when both give the last vertex and neither gives the first, else 1 after
   printing why. A debug build of the app, launched with MINATO_PROVOKING_PROBE set, runs it once it is active
   (probe.m) and exits with its result. */
int minato_provoking_probe(void);

/* ADR-0044, decision 4: the backend under the session's ANGLE, set before the app starts: 0 Metal, the default, or 1
   ANGLE's Vulkan backend on MoltenVK, the ES 3.1 path (decision 3), for an app whose manifest requires ES 3.1. On
   the Vulkan path libEGL's display is ANGLE's Vulkan display, and ANGLE reaches MoltenVK only through graphics/host's
   functions (angle_vulkan.m): its instances with MoltenVK's private API on (decision 2), its devices with
   VK_EXT_metal_objects and their queues in "scheduled", its submits held in the background as the commit gate holds
   Metal's, and its acquires and presents with VK_SUBOPTIMAL_KHR as VK_SUCCESS. ro.opengles.version follows the
   backend, ES 3.1 on Vulkan and ES 3.0 on Metal (apkrt_set_opengles_version), so it is set before the program
   starts. Returns 0, or -1 when there is no MoltenVK for ANGLE (minato_graphics_set_providers without its path)
   or ANGLE lacks patch 0009's setter. */
int minato_graphics_set_angle_backend(int vulkan);

/* ADR-0044, decision 1, at run time too: whether the ES 3.1 path may run, before ANGLE's instance is made. Draws
   a)'s triangle quietly in a Metal pass as MoltenVK sets it up, once without and once with both of Apple's calls.
   Returns 1 when the first vertex provokes without them and the last with them, with the time it took in `reason`
   ("passed in 2.41 ms", `size` bytes); 0 otherwise with the reason there, and also when `forced` asks it to fail, as
   the App's Debug override does (test 2). Its shader is compiled from source until c2b measures that time
   (a departure from decision 1 for now). */
int minato_graphics_angle_vulkan_check(int forced, char *reason, size_t size);

/* For tests: the swapchains ANGLE's Vulkan backend made through graphics/host since the program started. */
unsigned minato_graphics_angle_vulkan_swapchains(void);

/* ADR-0041 decision 11 c)'s probe of the drawables' pool, host code only: whether Core Animation takes a drawable's
   surface back into the layer's pool only once the drawable is let go, as MoltenVK lets an image's drawable go when it
   acquires that image again. On a layer of its own over the app's window, frames paced by a display link at 60 and then
   120 Hz each clear a drawable and present it: for `seconds` per run, letting each drawable go at once, then holding
   it 3 frames as MoltenVK does. For each run it prints to stdout how long nextDrawable waited (p50, p99, and how many
   waits were longer than half a period) and how far apart the ticks were. Returns 0, or 1 after printing why it could
   not run. A debug build of the app, launched with MINATO_DRAWABLE_PROBE set, runs it for 3 s per run once it is
   active (probe.m) and exits with its result. */
int minato_drawable_probe(double seconds);

/* The probe of Metal in the background (ADR-0029, decision 15), host code only, in three steps:
   - begin, in the foreground: a command buffer that works, then command buffer A made and partly encoded;
   - background, on any thread once didEnterBackground has returned (`since`: the seconds after it, for its line):
     A encoded on, command buffer B made and encoded (an upload into a texture), neither committed, and the
     counter-case, a commit on a queue of its own, with how it ends;
   - end, in the foreground again: A and B committed in that order, their results checked, the counter-case's queue
     tried again.
   Each step prints its line to stdout. begin and end return 0, or 1 when something did not work (end: A's or B's
   results wrong, or the counter-case's queue broken; the counter-case's own end is information only). A debug build
   of the app, launched with MINATO_BACKGROUND_COMMIT_PROBE set, runs the steps at its first activation, its next
   background and its return (probe.m) and exits with end's result. */
int minato_background_commit_probe_begin(void);
void minato_background_commit_probe_background(double since);
int minato_background_commit_probe_end(void);

/* "Scheduled" for Vulkan (ADR-0030, decision 13), from a host thread, which need not be the main thread:
   waits until no call of libvulkan that makes MoltenVK commit is in flight, then commits one empty command
   buffer on each queue of every device libvulkan made and waits until Metal has scheduled them, which it
   does in each queue's order, after every command buffer committed there before. `deadline` is in
   nanoseconds of CLOCK_UPTIME_RAW (clock_gettime_nsec_np). Returns 1 once all are scheduled, 0 when the
   deadline came first. */
int minato_graphics_vulkan_scheduled(uint64_t deadline);

/* The windows' buffers for drawing by the CPU (ADR-0043, decision 3; window.m): gives the runtime graphics/host's
   buffers (apkrt_set_window_buffers) and their provider of "scheduled". minato_graphics_set_providers calls it.
   Returns 0, or -1 when the runtime refused either. */
int minato_graphics_set_window_buffers(void);

struct apkrt_window_buffers;

/* For tests: the functions minato_graphics_set_window_buffers gives the runtime. */
const struct apkrt_window_buffers *minato_graphics_window_buffers(void);

/* Step f's check of the windows by contents (ADR-0043 b5; window.m), for Debug builds and the Mac's tests: from now
   on each post of a window's buffers writes one line to `path` (appended; "-" for stderr; NULL turns it off):
   "minato window <id>: post <n> <width>x<height> <format>[ on black] CRC-32 <crc>", the CRC-32 of the BGRA pixels
   shown (RGBX_8888's alpha as 255, RGB_565 widened as Metal's unorm conversion does), or "minato window <id>: post <n>
   hidden" for one the hide rule hides. MINATO_WINDOW_CRC in the environment does the same before the first post.
   Returns 0, or -1 when the file cannot be opened. */
int minato_graphics_set_window_crc(const char *path);

/* Step f's comparison of the footprint, in Debug builds only: with 1 before the first lock, the windows' posts draw
   into the window layer's drawables with b2's pass instead of showing their buffers as contents. Returns 0, or -1 in
   a Release build, which ignores it. */
int minato_graphics_set_window_by_drawables(int drawables);

/* The iPhone's way in the Simulator, in Debug builds only: with 1 before the first lock, the windows' posts show their
   buffers as the window layer's sublayer's contents, as on the iPhone, instead of drawing them into drawables, so that
   a check in the Simulator runs the device's path. by_drawables wins when both are asked. Returns 0, or -1 in a
   Release build, which ignores it. */
int minato_graphics_set_window_by_contents(int contents);

/* Debug builds only: a trace of the first 10 posts of each window to stderr (window.m: how each post ended and what
   decided it), for a device run of a test app whose window stays black; MINATO_WINDOW_TRACE=1 asks for it too. Off by
   default; a Release build ignores it. Returns 0. */
int minato_graphics_set_window_trace(int on);

/* Step f's dump (Debug builds and the Mac's tests): each window's last shown buffer goes to `folder`, made if need
   be, in place of an earlier dump's windows, as window-<id>.rgba, its rows tight in RGBA, RGBX_8888's alpha as 255
   and RGB_565 widened, and window-<id>.txt: a line "<width>x<height> <format>[ on black] post <n> shown" (or
   "hidden", as the hide rule left its layer), then "frame <x> <y> <width> <height> in <width> <height> alpha <a>",
   the layer's frame in its root's points, the root's size and the opacity it is drawn with, an "above <x> <y>
   <width> <height>" for each layer drawn over it that shows something, cut to the frame, and an "under <id>" for
   each dumped window drawn under it that it overlaps, and last "buffers <n>", how many buffers the window has.
   Returns how many windows it wrote, -1 when a file could not be written. */
int minato_graphics_window_dump(const char *folder);

/* "Scheduled" for the windows' buffers: waits until no post is between its count and its commit, then until Metal
   has scheduled an empty command buffer on their queue, and so every one committed there before. Returns 1 once
   scheduled, at once before the first lock, 0 when `deadline` (as for Vulkan's above) came first. */
int minato_graphics_window_scheduled(uint64_t deadline);

/* For tests and device probes (ADR-0041 decision 11 c)): the window's present that its app asked for at `asked`, in
   nanoseconds of the uptime clock, is not shown, as one the rule drops. Returns 0 once noted, -1 when the window's
   layer is no MinatoMetalLayer or 8 presents are noted already. */
int minato_graphics_drop_present(uint64_t window, int64_t asked);

/* ADR-0078 decision 4: the frame rate limit, in presents a second, that graphics/host holds each window's EGL and
   Vulkan presents to: a present waits on its app's thread until 1/rate after the window's last, less 1 ms for an app
   paced at the limit. 0 is none, the default. App sets it at a session's start (the global limit, or none when the
   app's FPS unlock is at or above it, decision 2). Returns 0, or -1 for a rate below 0 or above 1000. */
int minato_graphics_set_frame_rate_limit(int rate);

/* An iOS memory warning, from any thread, for each one (patch 0022): ANGLE's texture parking acts as in its emergency
   band for a second (it parks textures idle for 33 ms and lets the kept packed copies go on the app's GL thread).
   Returns 0, or -1 while no ANGLE with the patch is loaded. */
int minato_graphics_memory_warning(void);

/* ADR-0058 a): graphics/host's hardware buffers (hardware_buffer.m), the memory of the guest's AHardwareBuffers as
   IOSurfaces in the process, which the guest reads and writes at a lock's address: gives them to the runtime
   (apkrt_set_hardware_buffers). minato_graphics_set_providers calls it. Returns 0, or -1 when the runtime refused
   them. */
int minato_graphics_set_hardware_buffers(void);

struct apkrt_hardware_buffers;

/* For tests: the functions minato_graphics_set_hardware_buffers gives the runtime. */
const struct apkrt_hardware_buffers *minato_graphics_hardware_buffers(void);

/* ADR-0060 e2b3: graphics/host's video decoders (video_decoder.m), VideoToolbox's, which decode the guest's H.264 and
   HEVC into NV12 frames: gives them to the runtime (apkrt_set_video_decoders). minato_graphics_set_providers calls
   it. Returns 0, or -1 when the runtime refused them. */
int minato_graphics_set_video_decoders(void);

struct apkrt_video_decoders;

/* For tests: the functions minato_graphics_set_video_decoders gives the runtime. */
const struct apkrt_video_decoders *minato_graphics_video_decoders(void);

/* ADR-0060's encoders: graphics/host's video encoders (video_encoder.m), VideoToolbox's, which make H.264 of the
   guest's NV12 frames: gives them to the runtime (apkrt_set_video_encoders). minato_graphics_set_providers calls it.
   Returns 0, or -1 when the runtime refused them. */
int minato_graphics_set_video_encoders(void);

struct apkrt_video_encoders;

/* For tests: the functions minato_graphics_set_video_encoders gives the runtime. */
const struct apkrt_video_encoders *minato_graphics_video_encoders(void);

/* ADR-0060 e2e1: graphics/host's media players (media_player.m), AVPlayer's, which play the guest's MediaPlayer
   sources: gives them to the runtime (apkrt_set_media_players). minato_graphics_set_providers calls it. Returns 0,
   or -1 when the runtime refused them. */
int minato_graphics_set_media_players(void);

struct apkrt_media_players;

/* For tests: the functions minato_graphics_set_media_players gives the runtime. */
const struct apkrt_media_players *minato_graphics_media_players(void);

/* graphics/host's PDF documents (pdf_document.m), CoreGraphics' reader, which read and draw the guest's
   android.graphics.pdf documents: gives them to the runtime (apkrt_set_pdf_documents). minato_graphics_set_providers
   calls it. Returns 0, or -1 when the runtime refuses them. */
int minato_graphics_set_pdf_documents(void);

struct apkrt_pdf_documents;

/* For tests: the functions minato_graphics_set_pdf_documents gives the runtime. */
const struct apkrt_pdf_documents *minato_graphics_pdf_documents(void);

/* ADR-0073 decision 10: graphics/host's model cameras (camera_model.m), two cameras with a test pattern for the Mac
   and the Simulator, where there is no camera: gives them to the runtime (apkrt_set_cameras). apk-run's graphics-run
   calls it; the app gives the iPhone's own cameras instead. Returns 0, or -1 when the runtime refused them. */
int minato_graphics_set_camera_model(void);

struct apkrt_cameras;

/* For tests: the functions minato_graphics_set_camera_model gives the runtime. */
const struct apkrt_cameras *minato_graphics_camera_model(void);

/* ADR-0073 decision 10: the cameras the app gives the runtime (apkrt_set_cameras): the iPhone's own through
   AVFoundation (camera_avf.m), or where there is none (the Simulator, the Mac) the model cameras
   (minato_graphics_set_camera_model). Returns 0, or -1 when the runtime refused them. */
int minato_graphics_set_cameras(void);

/* ADR-0054 step d): the host's network (network.m), Network.framework's path monitor, which reports each path to the
   runtime (apkrt_network_set) from now on. minato_graphics_set_providers calls it. Returns 0, or -1 when no monitor
   was made. */
int minato_graphics_set_network(void);

struct apkrt_webview_call;

/* ADR-0056 c1: graphics/host's WebViews (webview.m), WKWebView's: the runtime's WebView handler
   (apkrt_session.webview), which takes each request of the guest at once and carries it out on the main queue, whose
   run loop must run. `context` is unused. */
void minato_webview_handle(void *context, const struct apkrt_webview_call *call);

/* ADR-0056 c2: where the WebViews' views go, the host's windows. Both functions run on the main queue. */
struct minato_webview_windows {
    void *context;
    /* The view (a UIView, an NSView on the Mac) whose subviews window `window`'s WebViews join, or NULL for a window
       the host does not show; `*above` is the window's own view among them, which they go just below, and `*scale`
       the window's pixels per point. */
    void *(*container)(void *context, uint64_t window, void **above, double *scale);
    /* The count of WebViews `window` shows changed: while it is not 0, the window's layer must let them through
       where the guest cleared its pixels (not opaque, no background). */
    void (*shown)(void *context, uint64_t window, uint32_t count);
};

/* Sets the host's windows, or NULL for none: then no view is shown. `windows` must stay valid. */
void minato_webview_set_windows(const struct minato_webview_windows *windows);

/* The host's windows moved or scaled (a fold, a letterbox) without a new PLACE: every view is placed again. */
void minato_webview_windows_changed(void);

/* For b)'s EGL images, e1)'s Vulkan imports and tests: the IOSurfaceRef of one of their handles, retained for the
   caller, who releases it, or NULL for a handle they do not have. */
void *minato_graphics_hardware_buffer_surface(uint64_t handle);

#ifdef __cplusplus
}
#endif

#endif
