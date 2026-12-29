# Compatibility

What runs in Minato today, what is missing, and what will never work. Status as of 2026-12-23. Numbers in
parentheses refer to the records indexed in [DESIGN.md](DESIGN.md).

The goal is that every app whose purpose fits the limits at the end of this page works after its import, without
anyone testing engines one by one, and that an app that cannot work says so at import with every reason at once.
Minato is not there yet. In short: native apps and games, and Java apps built on the parts of Android listed
below, run; many real apps still hit a missing piece of the framework.

## Where the project stands

| Milestone | State |
|---|---|
| M1 library and import of plain APKs | Done |
| M2 native loader: NDK programs on the iPhone print what Android prints, without JIT or debugger | Done |
| M3 graphics, input, audio, frame pacing, and the parity benchmark | Done |
| M4 ART and the framework minimum, test apps and a Godot game on the iPhone | Done |
| M5 all APK formats | Done |
| M6 performance: compiled Java code, per-app profiles | In progress |
| M7 download sources inside the app (optional) | Not started |

## What runs today

**Native apps and games** (a NativeActivity launcher, C or C++ through `native_app_glue`): OpenGL ES 2.0 to 3.1, Vulkan
1.3 (MoltenVK 1.4.2 reports a 1.3 device), touch, hardware keys, AAudio and OpenSL ES output, Choreographer at 60 or 120
Hz, asset access and orientation changes. An app whose launcher subclasses NativeActivity starts on the Java path, so
the framework calls its native code makes through JNI work. An app whose launcher is `android.app.NativeActivity` itself
starts on the Java path too when it brings Java code of its own. One without Java code still starts without Java, where
calls into Android's Java framework fail, until ADR-0069 moves it to the Java path as well.

**Java and Kotlin apps,** on AOSP's ART, in its fast interpreter and, once an app was optimized after its first
close, as compiled code:

- the activity lifecycle, intents within the app, activity results, launch modes and start flags;
- views drawn in software: text, buttons, check boxes, edit fields, images, scroll views, list views, switches,
  seek and progress bars, the common layouts, `Canvas` and image decoding;
- dialogs, toasts, popups and translucent activities as windows of their own;
- web pages in a `WebView` inside the app, with their cookies and the app's own JavaScript objects;
- `SurfaceView`, `GLSurfaceView`, `TextureView`, `SurfaceTexture` and hardware buffers;
- resources, assets, `SharedPreferences`, SQLite, the app's file paths, OBB files;
- Java cryptography and TLS (Conscrypt with BoringSSL), sockets and DNS;
- the soft keyboard and hardware keys in text fields: the keyboard's height reaches the app as the keyboard inset, and
  the Return key does what Android's keyboard does for the field (a new line, or the field's action such as Done or
  Search);
- game controllers (Xbox, PlayStation, MFi and Switch Pro) with their buttons, sticks, triggers and d-pad as Android 15
  gives a standard pad, and a mouse or trackpad where iOS gives a pointer, with hover, clicks and scrolling;
- sensors (CoreMotion), location (CoreLocation), the microphone and the camera (Android's Camera and Camera2
  APIs), each after Minato's own question and iOS's prompt for the app;
- notifications in iOS's Notification Center, with banners for important ones while the app is in front and taps that
  open the app's screen;
- alarms and scheduled jobs while the app's process lives;
- document and photo pickers, sharing, and links that open in a Safari view;
- `AudioTrack`, `SoundPool` (WAV, Ogg Vorbis, MP3, AAC and FLAC), `MediaPlayer`, `MediaExtractor` (MP4, Ogg Opus, Ogg
  Vorbis, MP3, FLAC and WAV), `MediaMetadataRetriever` (these files' tags, cover and length) and `MediaCodec` (H.264 and
  HEVC video; AAC, MP3, FLAC and Opus audio, Opus with up to 8 channels), audio effects and the Visualizer;
- started and bound services and broadcasts inside the app;
- Play Asset Delivery and Play Feature Delivery packs that were imported with the app, also for apps that ship the
  older single Play Core library.

**Speed.** Native code runs directly on the CPU, with small costs for the rewritten instructions. In the parity
benchmark (see [BENCHMARKS.md](BENCHMARKS.md)), a Godot test game reaches parity with its native iOS build in all
six configurations, and Minato's own scene in five of six; the sixth, Vulkan under heavy load at 120 Hz, reached
91 % of the native FPS, and its causes are measured. ES 3.1 through ANGLE's Vulkan backend is slower under heavy
load (56 % of the native FPS in that test). Java code runs on ART's fast interpreter and, once an app was optimized
after its first close, as compiled code, so apps that do much work in Java may still be slower than on a phone.

## APK formats

| Format | State |
|---|---|
| A single `.apk`, including fat APKs (the arm64-v8a libraries are used) | Supported |
| APKs with uncompressed native libraries (`extractNativeLibs="false"`) | Supported |
| Split sets as loose files or a folder (`base.apk` plus `split_*.apk`) | Supported |
| `.apks` from bundletool, SAI or App Manager, and a plain `.zip` of APKs | Supported |
| `.xapk` with its OBB files | Supported |
| Single `.obb` files, assigned to an installed app afterwards | Supported |
| `.apkm` without encryption | Supported |
| Encrypted `.apkm` | Refused with its reason |
| Play Asset Delivery and Feature Delivery packs that came with the import | Supported |
| Packs that only the Play Store would download later | Not supported: nothing talks to the Play Store |
| `.aab` (the developer format) | On the Mac only: `tools/aab-to-apk.sh` turns it into a universal APK |
| APKs with only 32-bit ARM or x86 code | Refused: "Incompatible" |

Splits are chosen as bundletool chooses them for the iPhone: arm64-v8a, the screen's density and the preferred
languages. An APK that needs splits it was not imported with shows "Needs Split APKs". An update is an import of a
newer version with the same signer (ADR-0034).

## Engines

Only what the project has evidence for is stated as working; "untested" means that no sample has run yet.

- **Godot 4:** runs. Our Godot 4.7.2 test game runs with Vulkan (the Mobile renderer) and GLES (the Compatibility
  renderer) and reaches parity with its native iOS build.
- **Unity with IL2CPP:** the IL2CPP libraries of the Unity test APK convert, also those whose atomic loops use `x18`
  (ADR-0020); the native path, ES 3.1 and Vulkan are in place. Importing the whole APK is partly closed: a smaller
  engine library of it has no symbols and holds words that use `x18` in forms the importer could not run. The importer
  now keeps the words of an Armv9.6 extension that no current CPU executes, keeps a word that no proven code reaches and
  that uses `x18` in a form no compiler for Android writes (a vector store that steps the stack pointer by it, a load or
  store below the stack pointer, an EL2 or EL3 system instruction), and renames `x18` inside the unwind entry of a
  stripped library's function. A word of that form that proven code reaches, and every other form of
  `x18` it cannot run, still refuses the library. Our tests show these cases on small libraries. A Unity game that
  imports can still crash right after it starts; the one cause known so far is a copy protection that needs a second
  process, which iOS does not allow. A large Unity game can still run out of memory on the iPhone sooner than on
  Android: depth buffers and multisampled framebuffers take more graphics memory under
  Metal. A multisampled window's samples take none of their own, and textures that were idle are kept as compressed
  copies when memory gets short.
- **Unity with the Mono backend:** not expected to work. Mono needs a JIT, and Unity's Mono games bring no
  ahead-of-time compiled code; the import recognizes them and Get Info lists them as needing a JIT.
- **SDL2 and Ren'Py:** The call sequences of SDL 2.30's AAudio and OpenSL ES output drivers, played with silence by our
  test apps, are checked bit for bit against Android 15. Our Ren'Py 8.5.3 test game starts in the Simulator with its
  picture and sound, and Minato's Ren'Py memory test game plays on the iPhone. A Ren'Py game that was in the background
  shows its picture again within a few seconds of the return. Ren'Py versions built on Python 2.7 get past ctypes'
  callbacks, which need executable memory, through trampolines in Minato's own signed code (ADR-0072); no game of that
  kind is confirmed yet.
- **Unreal Engine:** untested. Unreal 5 needs ES 3.2, which is not offered, or Vulkan through MoltenVK.
- **libGDX:** the parts a libGDX game needs are checked: Ogg Vorbis music through `MediaPlayer`, a GL surface that
  pauses and resumes over a trip to the background, and `SoundPool` with WAV, Ogg Vorbis, MP3, AAC and FLAC. Java code
  runs compiled after the first close. No whole libGDX game is part of the checks yet, and the iPhone is not confirmed.
- **Cocos2d-x, axmol, Defold, GameMaker:** untested.
- **Flutter:** the event loop primitives of its engine, timers and poll, are checked. No Flutter app is part of the
  checks yet, and the iPhone is not confirmed. Release builds compile Dart ahead of time and need no JIT. Dart's
  callbacks from native code (`Pointer.fromFunction`, `NativeCallable`) copy a piece of the app's own code for their
  trampolines; Minato maps that copy as the signed code it came from, checked on the iPhone with a stand-in. A copy
  that differs from the app's code, or of code Minato changed at the import, is still refused, since iOS allows no
  new executable memory.
- **React Native with Hermes:** untested. **With JavaScriptCore:** the loader starts JavaScriptCore on its interpreter
  (ADR-0071), checked with a stand-in library. No React Native app is part of the checks yet, and the iPhone is not
  confirmed.
- **LuaJIT (LÖVE and others):** an app whose LuaJIT exports its API runs on LuaJIT's interpreter, as Minato switches
  the compiler off (ADR-0071), checked with a stand-in library. No LÖVE game is part of the checks yet, and the
  iPhone is not confirmed. A LuaJIT linked into the app without its exports keeps its compiler, which iOS refuses.
- **Kivy (python-for-android):** imports; Get Info names it. Starting one is not checked yet.
- **.NET, Xamarin, MAUI, MonoGame:** Get Info names the runtime. Minato switches Mono to its interpreter when an app
  built with ahead-of-time code starts it (ADR-0071); this is built and tested with a stand-in for Mono, and no real
  .NET app is confirmed yet. CoreCLR apps are not covered.
- **Cordova, Capacitor, HTML5 games:** they are a WebView, which shows its pages inside the app. An open-source
  Capacitor app that asked for Android's SDK extension versions no longer stops at that question. An app that serves
  its pages itself under `https://localhost` or `https://appassets.androidplatform.net` (Capacitor's default, and
  Cordova's since version 10) gets those requests as on Android now; this works on the Mac, in the Simulator and on
  the iPhone, where all eight WebView test pages and our own test app that serves its pages this way behaved as they
  do on Android 15.

## The gaps, counted

The list below has 22 gaps that stop real apps. Recounted on 2026-11-12:
**17 closed, 7 of them except for a limit that is named, and 5 partly closed.**

**Closed:**

- 4 KB libraries: libraries aligned for 4 KB pages load.
- Second windows: dialogs, toasts, popups and translucent activities.
- Widgets and menus: every widget that was missing is in, with the action bar, the text selection menus and the
  magnifier.
- Activity results, start flags and launch modes.
- SQLite.
- Speed of Java code: the fast interpreter is the default and an app is compiled once after its first close.
- Missing NDK libraries: every name that the API 35 NDK exports in the libraries Minato builds exists, some as
  stubs that answer nothing; the check compares the names with the NDK's own.
- Intents to iOS: links, mail, messages, calls, maps and shares.
- Play Asset Delivery at run time.
- Time zone data for ICU.

**Closed except for a limit that is named below:**

- Files, pickers and shared media: an app that asks for a file of pictures or videos gets the Files app's picker,
  where Android shows its photo picker.
- Google Play services absent: an app that looks for Google Play services or the Play Store gets the answers an
  Android phone without them gives, and a test compares them with Android 15. Minato never names a store as the
  installer. What an app's own libraries do with those answers is the app's behavior.
- Graphics coverage: ES 3.1, `SurfaceTexture` and hardware buffers. ES 3.2 is not available, and Vulkan
  features that MoltenVK lacks stay missing.
- System services that answer null: all of Android 15's 88 public system services answer, the ones without their
  hardware or permissions as a phone without them does; a check asks for each of the 88 names and compares the answers
  with Android 15's. The limits: the text services manager says no spell checker is enabled, and a spell checker session
  is never opened, where Android hands one out. The service discovery manager reports a discovery as started and finds
  nothing, and advertises nothing, as Minato has no multicast; Wi-Fi Direct answers every action with an error; the IMS
  managers answer as a phone without IMS does.
- Services, broadcasts, jobs, alarms and notifications: all of them work while the app runs. Nothing runs while
  iOS has the app suspended or after it ends; a job the app keeps across restarts comes back at its next start.
  WorkManager (androidx.work 2.12.0) logs what Android 15 logs and finds its waiting work again after a restart.
- Networking: sockets, DNS, the INTERNET permission, the real network (Wi-Fi state, connectivity changes) and
  connections to devices on the local network, once you allow them in iOS's prompt, are in and run on the iPhone; with
  Local Network switched off for Minato they fail with Android's errors for a host it cannot reach, and none hangs.
  Multicast and service discovery are not in. The active network's link properties (addresses, DNS servers, routes, MTU)
  are filled from the iPhone's network; what iOS lets Minato read of them is not checked on the iPhone yet.
- WebView: pages show inside the app, with cookies, scrolling, typing and the app's own JavaScript objects.
  Pages that an app serves itself under `https://localhost` or `https://appassets.androidplatform.net` load as on
  Android, on the iPhone too. A page from the app's assets sees `minato-asset:` as its protocol where Android says
  `file:`. A page also shows under a window's theme background (a splash that the app takes away once the page is
  ready), and `onPageCommitVisible`, `getContentHeight` and a `PictureListener` answer as they do on Android; the eight
  WebView test pages behave the same on the iPhone.
  The app is asked before a link or a redirect opens (`shouldOverrideUrlLoading`), so a sign-in that ends with the
  app's own scheme reaches it. A page that opens a new window reaches `onCreateWindow` and `onCloseWindow`, and a
  download reaches the app's `DownloadListener`. Not there yet: HTTP sign-in and a page's request for the camera, the
  microphone or the location do not reach the app.

**Partly closed:**

- Text input, keys and controllers: the keyboard, its text bar, the Return key, hardware keys and the
  keyboard's inset work. Game controllers reach apps as Android 15's standard pad; rumble is not passed on. A
  PlayStation pad's touchpad moves a pointer and clicks, without two-finger gestures; this was not tested on a real
  controller. A mouse or trackpad reaches apps where iOS gives a pointer; on the iPhone iOS offers a mouse only through
  AssistiveTouch, which turns it into taps, so apps see touches there.
- Java media and video: `AudioTrack`, `SoundPool` (WAV, Ogg Vorbis, MP3, AAC and FLAC), `MediaPlayer` (also Ogg
  Vorbis and Opus), `MediaExtractor` (MP4, Ogg Opus, Ogg Vorbis, MP3, FLAC and WAV; no ADTS, AMR, MIDI or transport
  stream) and `MediaCodec` for H.264, HEVC, AAC, MP3, FLAC, Vorbis and Opus (up to 8 channels) are in. `MediaPlayer` and
  `MediaExtractor` do not open WebM and Matroska files; players with a reader of their own, such as ExoPlayer, do.
  The Equalizer, Bass Boost, Virtualizer and Loudness Enhancer change the
  sound of the `AudioTrack` and AAudio streams of their audio session (session 0: the whole mix, which `SoundPool` takes
  part in) as an approximation of Android's effect bundle, not bit for bit; `MediaPlayer` plays through them too, when
  the tap can take its audio (32-bit float, up to 8 channels, an audio track in the file); other formats play unchanged.
  The Preset Reverb and Environmental Reverb add a tail (decay time, high-frequency decay, level) to the streams of
  their session, also as an approximation; the reflections are not played, as in Android's bundle. The Visualizer shows
  the app's whole mix, `MediaPlayer` included, after the effects and the player's volume, also while a player plays at a
  speed other than 1. An `AudioTrack` plays at the speed, pitch and playback rate the app sets; its timestamps, markers
  and loops are not in. `MediaCodec` encodes AAC (AAC-LC, mono or stereo) and H.264 (from ByteBuffers, input images and
  an input surface); its other encoders are not in. VP9 and AV1 are decoded by iOS and are listed only where iOS
  has a decoder for them (AV1 on the A17 Pro and later chips; VP9 needs iOS 26.2 at least); VP8 has no decoder. On the
  iPhone `MediaPlayer` does not play an MP4 file with VP9 video (its `prepare` fails), and `MediaExtractor` leaves VP9
  and AV1 tracks out; an app that reads the file itself, as ExoPlayer does, can decode both through `MediaCodec`. The
  video decoders follow a stream that changes its size at a key frame (adaptive playback); a VP9 stream that changes it
  elsewhere ends in a codec error, on which players fall back, and so may one of an odd width or height.
  `MediaRecorder` records the microphone (AAC) and, as H.264, the camera (`setCamera`, or Camera2 into the recorder's
  surface) or what an app draws into that surface to MPEG-4 or 3GPP files, with pause, level, limits, slow motion and
  time lapse; other formats are not in.
  `MediaMuxer` (and the NDK's `AMediaMuxer`) writes H.264, HEVC and AAC tracks into MPEG-4 and 3GPP files; WebM, Ogg
  and HEIF files, other track types and appending to a file are not in. Casting to other devices is not offered: in
  `MediaRouter` and `MediaRouter2` the phone's own output is the only route.
- Runtimes that need a JIT: the import names the engine and refuses an app whose engine library cannot run, and
  Get Info says when an engine needs a JIT, which iOS does not allow (Mono without AOT images, CoreCLR, a LuaJIT the
  switch cannot reach, emulators' recompilers). Minato switches Mono to its interpreter when the app starts it, so a
  .NET app with AOT images that carry the interpreter's wrappers does not need a JIT; this is built and tested with a
  stand-in for Mono, not yet with a real .NET app. Unity games on the Mono backend ship no AOT images, so Get Info lists
  them as needing a JIT.
- Device features and permissions: sensors, location, the microphone and the camera work. For each app Minato
  asks first, then iOS asks once for Minato, and a no stays a no after the second time, as on Android. The camera works
  through Android's Camera API, Camera2 and the NDK's camera functions: previews, analysis frames, photos, autofocus,
  exposure, flash, torch and zoom, each result with its frame's timestamp. Apps that use Google's CameraX library can
  show a preview, take photos and read images (checked with CameraX 1.7.0).
- Framework breadth: some public types of Android 15's API are still missing from `framework.jar`; this release
  added more of them, among them Formatter, SearchView, Proxy, PhoneNumberUtils, VideoView, the local sockets, the
  provider contracts for the calendar, the call log and voicemail, VpnService with Android's own IpPrefix, LinkAddress
  and RouteInfo, SpeechRecognizer, SliceMetrics, ApplicationStartInfo, VisualVoicemailService, the assist structure, the
  autofill service's requests, MediaRouteButton, and the TV input, device controls, MBMS, device policy, autofill
  service, identity credential and credential provider types, and the ones still missing are rare in apps. The text
  classifier answers as a phone without its model does, and Linkify finds web and e-mail addresses and phone numbers.

**Found after the list was made, not in the count:**

- Native code the importer cannot run: every `svc` is a Linux system call whatever its immediate, as on Android; a
  word of FEAT_LSUI (Armv9.6), which raises SIGILL on a CPU without the feature, is kept as it is and counted in the
  import report ("kept, undefined on this CPU"); `x18` in a library without symbols is renamed within the bounds of the
  unwind entry that holds it; a word that no proven code reaches and that uses `x18` in a form no compiler for Android
  writes is kept as data. A word that uses `x18` in any other form no island or rename can take still refuses the
  library, and the refusal says where each refused word lies, what stands around it and which address the library's own
  code forms just below it.

## What does not work yet

In plain terms, as a user meets it:

- Native libraries with constant data inside their code: the import tells such data from instructions when the code
  reads it through a literal load or through a table with a bound it can prove, and leaves it as it is. A library
  whose code reads that data through an index it cannot bound, through a base address kept in memory, or from a
  function that only a stored function pointer reaches, is refused at import when the data decodes as an instruction
  Minato cannot rewrite, unless no proven code reaches it and it is a form no compiler writes, and the refusal counts
  what it could not classify. Data the import cannot prove is converted
  as if it were code, as before: a word of it that looks like a system call or a thread-pointer read is rewritten.
- Voice input: there is no speech recognition; an app that offers it gets the answers of a phone without a recognition
  service.
- Bluetooth: the adapter reports itself as off, so an app finds no Bluetooth LE devices either.
- Unity games built with IL2CPP: a game that imports can still crash right after it starts, for one when its copy
  protection needs a second process.
- The camera in a purely native app: one without Java code runs without a Java runtime and sees no camera.
- Bursts of Camera2 requests that differ from each other, for example in zoom or exposure compensation: a change is
  expected to show one or two frames before the frame of the request that asks for it, as iOS applies a setting when
  it is sent, not with a frame (expected from how it works, not measured).
- Camera2's deferred and shared surfaces, which are refused. Camera extensions, high speed video, HDR and RAW are
  reported as not supported.
- Recording a format other than H.264 and AAC in MPEG-4 or 3GPP with `MediaRecorder`.
- `FaceDetector` finds no face, as on a phone without its face library, which Minato does not have. `ThumbnailUtils`
  makes thumbnails of pictures other than HEIF and AVIF images, and of the cover in an audio or video file that
  `MediaMetadataRetriever` reads, MP3 and FLAC among them; the retriever decodes no frames, so a video without a cover
  gives none.
- `MediaMetadataRetriever` gives the keys, tags and embedded picture of MP4, 3GP, Ogg, MP3 and FLAC files, and the
  length and sample rate of WAV files, whose titles it does not give, as on Android. `getFrameAtTime` gives null and
  `getFrameAtIndex` refuses; of a HEIF or AVIF image, `getThumbnailImageAtIndex` gives null and `getImageAtIndex` and
  `getPrimaryImage` refuse. AAC (ADTS) and WebM files and http sources are refused.
- Choosing photos: the photo picker shows all pictures or videos, also to an app that asks for one format, and gives
  HEIC photos as JPEG and QuickTime videos as MP4. The picks come without the place where they were taken, as on
  Android. An app that asks for a file of pictures or videos alone (`ACTION_GET_CONTENT`, `ACTION_OPEN_DOCUMENT`) gets
  the Files app's picker, where Android shows its photo picker. An app's own `CloudMediaProvider` starts with the app,
  but nothing asks it for photos.
- PDFs: `PdfRenderer` opens, measures and draws pages, but text search, selection, links and form fields in a PDF
  are not there yet; an app gets the answers of a page without text, links or a form.
- The microphone, the camera, location and the photo picker are new and not yet checked on the iPhone.
- Jobs, alarms and notifications work only while the app runs: nothing runs while iOS has the app suspended.
- A notification's tap while Minato is closed opens the app at the notification's screen with its content intent's
  extras, Bundles, arrays and Parcelables included, unless they hold binders or file descriptors or do not fit the
  intent's text, which is at most 2048 characters with the extras in Base64, so about 1.5 KB of extras: then only its
  strings, numbers and booleans are kept.
- On the iPhone iOS offers a mouse or trackpad only through AssistiveTouch, which turns it into taps, so an app
  sees a finger; where iOS gives a pointer, it reaches the app as Android's mouse.
- Hidden APIs: Android 15 hides some members of its own classes from an app (reflection and JNI find no such member).
  The lists are in `framework.jar` and the boot jars, and Minato's ART reads them and reports what an app reaches, but
  it does not deny anything yet, so an app can still reach members that Android 15 would hide from it.
- A hardware canvas (`Surface.lockHardwareCanvas`, which apps that draw by themselves on a `SurfaceView` use) is a
  software one: it draws the same calls into the same surface, and `isHardwareAccelerated()` answers false. It cannot
  draw a `HARDWARE` bitmap, as no software canvas can, and the GPU's own `HardwareRenderer` is not there.
- OBB images: Minato cannot mount an OBB's FAT image, so an app that asks `StorageManager.mountObb` for it hears that
  it could not be mounted. An app that reads its OBB as a file, as most do, works.
- OpenGL ES 3.2 is not available, so apps that require it do not start. Some Vulkan features that MoltenVK lacks are
  missing too.
- Vulkan apps see `VK_KHR_portability_subset` with MoltenVK's answers, so an engine that checks it (Flutter's Impeller
  among them) draws without triangle fans. An app that draws triangle fans itself into memoryless attachments (lazily
  allocated memory) loses what it drew before them in the same render pass, because MoltenVK draws each fan through a
  compute pass; attachments that are stored keep it.
- Audio effects: the reverbs are an approximation of Android's (a tail of four feedback lines; an auxiliary reverb
  acts as an insert on its session), `MediaPlayer` files whose audio the tap cannot take play without the Equalizer,
  Bass Boost, Virtualizer and Loudness Enhancer, and their curves approximate Android's.
- Loudness control: `LoudnessCodecController` hands an app's AAC decoder Android's loudness parameters, but the
  decoder does not apply them (no target level, no dynamic range compression), so the sound keeps the level it has.

## What the library tells you

After an import each app shows one status:

- **Ready:** it can start. "Ready, without libX.so" means a library that the app may need could not be prepared;
  Get Info says why.
- **Needs Split APKs:** import the missing splits with the base, or as a set.
- **Incompatible: <reason>:** it cannot run, and Get Info lists every reason the import found.
- **Invalid APK: <reason>:** the file is damaged or not an APK.
- **Not Installed: <reason>:** a set of split APKs that Android would not install either, with Android's reason.

While Minato works on an app it shows **New**, **Installing…**, **Updating…** or **Optimizing…**.

Get Info shows the full report: the libraries and their findings, the engine, SDK levels, graphics requirements and
signatures. A crash names its cause when the app returns to the library.

## Limits that stay

**Never, by design** (ADR-0001, ADR-0002, ADR-0006 and the non-goals):

- No CPU emulation, so no x86 and no 32-bit ARM code.
- No JIT in the core path. Runtimes that generate machine code at run time (Mono and .NET, LuaJIT with its JIT on,
  dynamic recompilers in emulators) fail unless they have an interpreter of their own. An optional JIT path
  through StikDebug may come later; it will never be required.
- No Google Play services. They are reported as absent, so push messages, Play Billing, Play Games, Google Sign-In,
  the Maps SDK and Play Integrity do not work, and an app built around one of them fails or degrades. The Privacy
  Sandbox (Ad Services) is absent as well, as on phones without Google's modules: its SDK extension version is 0.
  Android's HttpEngine (`android.net.http`) is absent too, so the S extension version is 6, the last one without
  it, and an app with Cronet uses the network stack Cronet brings along.
- No bypassing of Play Integrity, license checks (LVL), anti-cheat or DRM. Apps that enforce them refuse to run,
  and protected video (Widevine) does not play.

**Set by iOS:**

- One Android app at a time, in one process: `android:process` and isolated services run in that process, and
  programs cannot start other programs.
- No second process: iOS lets an app neither start a copy of itself (`fork`) nor attach to another process as a
  debugger does. An app that tries gets Android's answer for a refused fork; an app whose start depends on such a
  child, as some copy protections do, does not run. When such an app quits soon after, Minato says so the next time
  it opens, and in Get Info until the app's next start.
- No views drawn by another process: `SurfaceControlViewHost` and its `SurfacePackage` are missing, so an app's code
  that makes one fails with `NoClassDefFoundError`.
  `SurfaceSyncGroup` puts changes to the app's own windows into one frame; a view of another process cannot join a
  group, and a transaction added to one is not applied.
- Nothing runs once iOS suspends the app: services, jobs and alarms run only while iOS keeps the app running.
- No system roles: no launchers, input methods, accessibility services, VPN, SMS or dialer apps, overlays or home
  screen widgets. A VPN app starts and gets Android's answers for a user who declined the VPN: the consent ends as
  cancelled and there is no tunnel.
- No telephony, NFC, USB host or classic Bluetooth. Multicast and broadcast sockets reach iOS, which wants a
  networking entitlement for them that a free account does not have, so they are not expected to work.
- A WebView page under `http://` on a public host is refused by iOS, also for an app that allows cleartext traffic on
  Android.
- An `https://` page's scripts, stylesheets, fetches and frames from `http://` do not load in any mixed content mode,
  those from 127.0.0.1 included.
- Memory: an app gets a limited share of the phone's memory; Minato asks for the `increased-memory-limit` entitlement,
  which a free account through SideStore does not receive (Settings > Signing > Diagnostics shows whether it is
  there). Flutter apps need it: they reserve 8 GiB of address space at their start, more than an iPhone gives an app
  without it, so they are not expected to start then; React Native apps reserve 3 GiB for each JavaScript runtime and
  may not start. AltStore keeps the entitlement for a free account too.
- In landscape the first swipe up from the bottom edge goes Home: iOS does not hold it back for any app. The app
  gets the touch and then a cancel, as on Android when the system takes a gesture; back in Minato, its menu
  waits over the app.
- Signed code only: every native library must be converted and signed at import, which takes time once per version.

**Android API types that stay missing** (fixtures/corpus/api-limits.txt, checked by `tools/api-coverage.py --limits`,
which counts the rest as "unexplained missing"): `telephony` (calls, SMS, SIM, SIP, RTP, carrier and IMS services),
`system-service` (base classes an app implements for the system to bind: accessibility, input methods, dreams,
wallpapers, notification listeners), `device-admin`, `print-hardware`, `wifi-hardware` (Wi-Fi Aware, ranging,
Passpoint, Wi-Fi Direct discovery), `chromium-stack` (`HttpEngine`, `UrlRequest` and `BidirectionalStream`, which run
over Chromium's network stack, and their options, callbacks and exceptions), `carrier-network` (VCN), `gnss-raw`,
`secure-hardware` (trusted UI, the secure element, identity credentials), `tv-platform`, `test-only` (UiAutomation),
`usb-host` (MTP over USB), `vpn-role` (a VPN app's profile), `window-host` (`SurfaceControlViewHost`, views that
another process draws), `midi-hardware` (MIDI device ports), `bluetooth-off` (profiles, codecs and advertising sets of
an adapter that is on), `nfc-hardware` (tags, card emulation), `health-connect` (its records and requests: Health
Connect is reported as absent, as on a phone without the module) and `apache-http` (the legacy HTTP client). Every
other missing type is a task, not a limit; the counted APIs include Bluetooth's, NFC's, AppSearch's and Health
Connect's modules.
