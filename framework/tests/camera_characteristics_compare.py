#!/usr/bin/env python3
"""ADR-0073's characteristics check by rule (tools/camera-characteristics-check.sh): Minato's
camera-characteristics-test (or its -granted twin) against Android 15's lines of the same app
(fixtures/expected/<app>.logcat). The emulator's
camera is FULL with one camera, Minato's are LIMITED with BACKWARD_COMPATIBLE (ADR-0073 decision 1), so lines are
compared by rule, not by text:
- the camera features: camera, camera.any, camera.front, camera.autofocus and camera.flash as the host's model
  cameras give them (true); level.full, the capabilities and concurrent false, as a LIMITED device without
  concurrent cameras; external as Android's;
- the permission line as Android's; at least one camera; no concurrent sets;
- each camera: facing 0 or 1, orientation 0, 90, 180 or 270, hardware level 0 (LIMITED), capabilities with 0;
- each key Minato lists that Android lists too has Android's type; every key LIMITED_KEYS names is listed;
- the keys needing the permission, the request keys and the result keys are among Android's (Android's emulator has
  vendor keys of its own, which no app may need);
- with the grant each camera opens and closes, without it the open throws Android's exception;
- the legacy camera's lines as Android's, its parameters' names Android's, without the scene modes for a camera that
  lists none and the flash modes for one without a flash unit (Android's emulator has both).
Prints each broken rule and exits 1 when there is one.
Usage: camera_characteristics_compare.py <ours: the app's log> <Android's .logcat> <app>"""
import re
import sys

# The characteristics keys a LIMITED camera with BACKWARD_COMPATIBLE must list (CameraCharacteristics' per-key
# hardware levels at android-15.0.0_r1), as their getName() spells them.
LIMITED_KEYS = [
    "android.colorCorrection.availableAberrationModes", "android.control.aeAvailableAntibandingModes",
    "android.control.aeAvailableModes", "android.control.aeAvailableTargetFpsRanges",
    "android.control.aeCompensationRange", "android.control.aeCompensationStep", "android.control.aeLockAvailable",
    "android.control.afAvailableModes", "android.control.availableEffects", "android.control.availableModes",
    "android.control.availableSceneModes", "android.control.availableVideoStabilizationModes",
    "android.control.awbAvailableModes", "android.control.awbLockAvailable", "android.control.maxRegionsAe",
    "android.control.maxRegionsAf", "android.control.maxRegionsAwb", "android.control.zoomRatioRange",
    "android.edge.availableEdgeModes", "android.flash.info.available", "android.hotPixel.availableHotPixelModes",
    "android.info.supportedHardwareLevel", "android.jpeg.availableThumbnailSizes", "android.lens.facing",
    "android.lens.info.availableApertures", "android.lens.info.availableFilterDensities",
    "android.lens.info.availableFocalLengths", "android.lens.info.availableOpticalStabilization",
    "android.lens.info.focusDistanceCalibration", "android.noiseReduction.availableNoiseReductionModes",
    "android.request.availableCapabilities", "android.request.maxNumInputStreams", "android.request.maxNumOutputProc",
    "android.request.maxNumOutputProcStalling", "android.request.maxNumOutputRaw", "android.request.partialResultCount",
    "android.request.pipelineMaxDepth", "android.scaler.availableMaxDigitalZoom", "android.scaler.croppingType",
    "android.scaler.streamConfigurationMap", "android.sensor.availableTestPatternModes",
    "android.sensor.info.activeArraySize", "android.sensor.info.physicalSize", "android.sensor.info.pixelArraySize",
    "android.sensor.info.preCorrectionActiveArraySize", "android.sensor.info.timestampSource",
    "android.sensor.orientation", "android.shading.availableModes",
    "android.statistics.info.availableFaceDetectModes", "android.statistics.info.availableHotPixelMapModes",
    "android.statistics.info.availableLensShadingMapModes", "android.statistics.info.maxFaceCount",
    "android.sync.maxLatency",
]
OURS_TRUE = ["camera", "camera.any", "camera.front", "camera.autofocus", "camera.flash"]
OURS_FALSE = ["camera.level.full", "camera.capability.manual_sensor", "camera.capability.manual_post_processing",
              "camera.capability.raw", "camera.concurrent"]


def lines_of(path, tag):
    """The app's main-tag lines without the tag, the continued ones ("... ") joined to the line before."""
    out = []
    prefix = "I/" + tag + ": "
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.rstrip("\n")
            if not line.startswith(prefix):
                continue
            text = line[len(prefix):]
            if text.startswith("... ") and out:
                out[-1] += text[4:]
            else:
                out.append(text)
    return out


def main():
    ours_path, android_path, app = sys.argv[1:4]
    ours, android = lines_of(ours_path, app), lines_of(android_path, app)
    broken = []

    def find(lines, pattern):
        return [m for m in (re.fullmatch(pattern, line) for line in lines) if m]

    def one(lines, pattern):
        found = find(lines, pattern)
        return found[0] if found else None

    for name in OURS_TRUE + OURS_FALSE + ["camera.external"]:
        mine = one(ours, r"feature android\.hardware\." + re.escape(name) + r": (\w+)")
        theirs = one(android, r"feature android\.hardware\." + re.escape(name) + r": (\w+)")
        want = "true" if name in OURS_TRUE else "false" if name in OURS_FALSE else (theirs and theirs.group(1))
        if mine is None or mine.group(1) != want:
            broken.append(f"feature {name}: {mine and mine.group(1)}, wanted {want}")
    for pattern in [r"permission CAMERA granted: (\w+)"]:
        mine, theirs = one(ours, pattern), one(android, pattern)
        if mine is None or theirs is None or mine.group(1) != theirs.group(1):
            broken.append(f"{pattern}: {mine and mine.group(0)} against {theirs and theirs.group(0)}")
    count = one(ours, r"camera2: (\d+) cameras \[(.*)\]")
    if count is None or int(count.group(1)) < 1:
        broken.append("no camera2 camera")
    ids = [] if count is None else [each.strip() for each in count.group(2).split(",") if each.strip()]
    if one(ours, r"camera2: concurrent \[\]") is None:
        broken.append("concurrent camera sets listed")
    android_types = {m.group(1): m.group(2) for m in find(android, r"camera2 \S+ key (\S+): (.+)")}
    android_lists = {}
    for kind in ["keys needing the permission", "request keys", "result keys"]:
        m = one(android, r"camera2 \S+: " + kind + r" \d+ \[(.*)\]")
        android_lists[kind] = set(x.strip() for x in m.group(1).split(",")) if m and m.group(1) else set()
    granted = one(ours, r"permission CAMERA granted: true") is not None
    for camera in ids:
        prefix = r"camera2 " + re.escape(camera)
        m = one(ours, prefix + r": facing (\d+), orientation (\d+), hardware level (\d+)")
        if m is None or m.group(1) not in ("0", "1") or m.group(2) not in ("0", "90", "180", "270") \
                or m.group(3) != "0":
            broken.append(f"camera {camera}: facing, orientation or level {m and m.group(0)}")
        m = one(ours, prefix + r": capabilities \[(.*)\]")
        if m is None or "0" not in [x.strip() for x in m.group(1).split(",")]:
            broken.append(f"camera {camera}: capabilities without BACKWARD_COMPATIBLE")
        keys = {k.group(1): k.group(2) for k in find(ours, prefix + r" key (\S+): (.+)")}
        for key, kind in keys.items():
            if key in android_types and android_types[key] != kind:
                broken.append(f"camera {camera}: {key} is {kind}, Android's {android_types[key]}")
        for key in LIMITED_KEYS:
            if key not in keys:
                broken.append(f"camera {camera}: {key} not listed")
        for kind, theirs in android_lists.items():
            m = one(ours, prefix + r": " + kind + r" \d+ \[(.*)\]")
            mine = set(x.strip() for x in m.group(1).split(",")) if m and m.group(1) else set()
            extra = sorted(mine - theirs)
            if m is None or extra:
                broken.append(f"camera {camera}: {kind} not Android's: {extra if m else 'no line'}")
        if granted:
            if one(ours, prefix + r": open opened " + re.escape(camera) + r", closed true") is None:
                broken.append(f"camera {camera}: does not open and close")
        else:
            theirs_open = one(android, r"camera2 \S+: open (\S+)")
            if one(ours, prefix + r": open " + re.escape(theirs_open.group(1) if theirs_open else "?")) is None:
                broken.append(f"camera {camera}: the open without the grant is not Android's")
    # The legacy camera: count, then per camera its facing and orientation line and the parameters' names.
    for pattern in [r"legacy (\d+): open (.*)"]:
        theirs = one(android, pattern)
        if theirs is not None and not granted and one(ours, r"legacy \d+: open " + re.escape(theirs.group(2))) is None:
            broken.append(f"legacy open: not Android's {theirs.group(2)}")
    theirs = one(android, r"legacy \d+: parameters \d+ \[(.*)\]")
    if theirs is not None:
        facts = lines_of(ours_path, app + "-device")
        for m in find(ours, r"legacy (\d+): parameters \d+ \[(.*)\]"):
            absent = set()
            if one(facts, rf"camera2 {m.group(1)} android\.control\.availableSceneModes = \[0\]"):  # DISABLED alone
                absent |= {"scene-mode", "scene-mode-values"}
            if one(facts, rf"camera2 {m.group(1)} android\.flash\.info\.available = false"):
                absent |= {"flash-mode", "flash-mode-values"}
            if m.group(2).split(", ") != [name for name in theirs.group(1).split(", ") if name not in absent]:
                broken.append(f"legacy {m.group(1)}: parameters' names not Android's")
    if one(ours, r"done") is None:
        broken.append("no done line")
    for line in broken:
        print("FAILED   " + line)
    print(f"{app}: " + ("by rule as Android's" if not broken else f"{len(broken)} rules broken"))
    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main())
