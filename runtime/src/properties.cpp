/*
 * Copyright (C) 2008 The Android Open Source Project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

// The system property area as init writes it (properties.h). Derived from bionic's
// libc/system_properties/prop_area.cpp at android-15.0.0_r1 (commit 361ba86734fb2821a6adcfdf775db8abd04e0de0):
// Area::add follows prop_area::add, find_property, find_prop_trie_node, new_prop_trie_node, new_prop_info and
// allocate_obj, and prop_info.cpp's two constructors, on the layout of prop_area.h and prop_info.h, writing into a
// buffer instead of a mapping. The folder's property_info follows the format that system/core's
// libpropertyinfoparser reads (property_info_parser.h) at android-15.0.0_r1, one node with the rules as its prefixes
// and exact matches; bionic's ContextsSerialized reads it once /dev/__properties__ is a folder, and opens the area of a
// property's context.
#include "properties.h"

#include "APKRuntime/apkrt.h"
#include "host_calls.h"
#include "install_sources.h"

#include <CoreFoundation/CoreFoundation.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace apkrt::properties {
namespace {

constexpr std::size_t area_size = 128 * 1024;       // PA_SIZE
constexpr std::uint32_t area_magic = 0x504f5250;    // PROP_AREA_MAGIC
constexpr std::uint32_t area_version = 0xfc6ed0ab;  // PROP_AREA_VERSION
// struct prop_area: bytes_used_, serial_, magic_, version_, reserved_[28], then data_.
constexpr std::size_t header_size = 128;
constexpr std::size_t value_max = 92;  // PROP_VALUE_MAX
// struct prop_trie_node: namelen, then the offsets prop, left, right and children, then the name.
constexpr std::uint32_t node_size = 20, node_prop = 4, node_left = 8, node_right = 12, node_children = 16;
// struct prop_info: serial, the value, then the name. A long value (kLongFlag) lies on its own: the value's place
// holds a message for __system_property_get in its first 56 bytes, then the value's offset from the prop_info.
constexpr std::uint32_t info_size = 4 + value_max, info_value = 4, info_long_offset = info_value + 56;
constexpr std::uint32_t long_flag = 1u << 16;
constexpr std::string_view long_error = "Must use __system_property_read_callback() to read";

// The properties the runtime sets, as init would from the build's property files.
constexpr std::pair<std::string_view, std::string_view> properties[] = {
    // The heap of AOSP's phone-xhdpi-6144-dalvik-heap.mk, its largest phone's (ADR-0039 decision 4).
    {"dalvik.vm.heapstartsize", "16m"},
    {"dalvik.vm.heapgrowthlimit", "256m"},
    {"dalvik.vm.heapsize", "512m"},
    {"dalvik.vm.heaptargetutilization", "0.5"},
    {"dalvik.vm.heapminfree", "8m"},
    {"dalvik.vm.heapmaxfree", "32m"},
    // Android 15's version (ADR-0039 decision 9) [verified: the emulator's getprop, 2026-10-01], as a user build
    // with release keys, which is not debuggable. Build.VERSION.ACTIVE_CODENAMES reads the first of all_codenames.
    {"ro.build.version.sdk", "35"},
    {"ro.build.version.release", "15"},
    {"ro.build.version.release_or_codename", "15"},
    {"ro.build.version.release_or_preview_display", "15"},
    {"ro.build.version.codename", "REL"},
    {"ro.build.version.all_codenames", "REL"},
    {"ro.build.version.known_codenames",
     "Base,Base11,Cupcake,Donut,Eclair,Eclair01,EclairMr1,Froyo,Gingerbread,GingerbreadMr1,Honeycomb,HoneycombMr1,"
     "HoneycombMr2,IceCreamSandwich,IceCreamSandwichMr1,JellyBean,JellyBeanMr1,JellyBeanMr2,Kitkat,KitkatWatch,"
     "Lollipop,LollipopMr1,M,N,NMr1,O,OMr1,P,Q,R,S,Sv2,Tiramisu,UpsideDownCake,VanillaIceCream"},
    {"ro.build.version.min_supported_target_sdk", "28"},
    {"ro.build.version.incremental", "12368160"},
    {"ro.build.version.security_patch", "2024-09-05"},
    {"ro.build.id", "AE3A.240806.019"},
    {"ro.build.type", "user"},
    {"ro.build.tags", "release-keys"},
    // The same build's date [verified: the build.prop of the SDK's Android 15 image, build AE3A.240806.019 12368160],
    // and its display ID as a user build shows it in Settings, the build's ID. No ro.debuggable: Android 15's policy
    // never lets an app read it (a neverallow on userdebug_or_eng_prop for untrusted_app_all), so an app finds none
    // and Build.IS_DEBUGGABLE reads its default, false.
    {"ro.build.date.utc", "1726262582"},
    {"ro.build.display.id", "AE3A.240806.019"},
    // The device (decision 9): Apple's, with the model as the host names it (area()), not the emulator's; the ABI
    // arm64-v8a alone, whose 64-bit list gives Build.CPU_ABI, and a 64-bit zygote, from which ART's
    // GetSupportedInstructionSets takes arm64 alone; and the density that DisplayMetrics.DENSITY_DEVICE reads (the
    // emulator sets qemu.sf.lcd_density in its place; a device sets this one, and Android 15's policy lets every
    // domain read it). GLES follows ANGLE's backend (area()), whose driver ro.hardware.egl names as Android does for
    // ANGLE. No ro.boot.qemu. A profile replaces the names it has (device_profiles); the product's name, the SoC's
    // model, the flavor and the fingerprint follow the names (area()).
    {"ro.product.manufacturer", "Apple"},
    {"ro.product.brand", "Apple"},
    {"ro.hardware", "minato"},
    {"ro.product.board", "minato"},
    {"ro.soc.manufacturer", "Apple"},
    {"ro.hardware.egl", "angle"},
    {"ro.product.cpu.abi", "arm64-v8a"},
    {"ro.product.cpu.abilist", "arm64-v8a"},
    {"ro.product.cpu.abilist32", ""},
    {"ro.product.cpu.abilist64", "arm64-v8a"},
    {"ro.product.first_api_level", "35"},
    {"ro.build.characteristics", "default"},
    {"ro.zygote", "zygote64"},
    {"ro.sf.lcd_density", "480"},
    // ART's: no native bridge ("0", as AndroidRuntime reads it), and the CPU that dex2oat compiles for, the generic
    // ARMv8 of AOSP's arm64 targets with the features the variant implies [verified: the SDK's Android 15 image].
    {"ro.dalvik.vm.native.bridge", "0"},
    {"dalvik.vm.isa.arm64.variant", "generic"},
    {"dalvik.vm.isa.arm64.features", "default"},
    // libcutils' ashmem takes memfd_create only with both (ashmem-dev.cpp, __has_memfd_support): ro.treble.enabled as
    // on every Android 15 device, and sys.use_memfd, which Android 15 keeps off for vendor processes that make ashmem's
    // ioctls themselves. Minato has no /dev/ashmem (the memfd step, the decision).
    {"ro.treble.enabled", "true"},
    {"sys.use_memfd", "true"},
};

/// Where Android 15 puts the names the runtime sets: the lines of AOSP's private/property_contexts at
/// android15-release for them, exact names and prefixes; a name no line matches is default_prop's (its "*" line).
/// The other partitions' property_contexts add none of these names on the emulator [to verify: props-trace-test's
/// context lines on the AVD]. The build's date, display ID, characteristics and flavor, the board, the first API
/// level, the ABI, ro.hardware.egl, the zygote, the native bridge and the ISA's [verified: plat_property_contexts of
/// the SDK's Android 15 image].
struct ContextRule {
    std::string_view name;
    std::string_view context;
    bool exact;
};
constexpr std::string_view default_context = "u:object_r:default_prop:s0";
constexpr ContextRule context_rules[] = {
    {"dalvik.vm.", "u:object_r:dalvik_config_prop:s0", false},
    {"dalvik.vm.heapgrowthlimit", "u:object_r:dalvik_config_prop:s0", true},
    {"dalvik.vm.heapmaxfree", "u:object_r:dalvik_config_prop:s0", true},
    {"dalvik.vm.heapminfree", "u:object_r:dalvik_config_prop:s0", true},
    {"dalvik.vm.heapsize", "u:object_r:dalvik_config_prop:s0", true},
    {"dalvik.vm.heapstartsize", "u:object_r:dalvik_config_prop:s0", true},
    {"dalvik.vm.heaptargetutilization", "u:object_r:dalvik_config_prop:s0", true},
    {"dalvik.vm.isa.arm64.features", "u:object_r:dalvik_config_prop:s0", true},
    {"dalvik.vm.isa.arm64.variant", "u:object_r:dalvik_config_prop:s0", true},
    {"hw.", "u:object_r:system_prop:s0", false},
    {"persist.sys.", "u:object_r:system_prop:s0", false},
    {"persist.sys.timezone", "u:object_r:timezone_prop:s0", true},
    {"ro.build.characteristics", "u:object_r:build_prop:s0", true},
    {"ro.build.date.utc", "u:object_r:build_prop:s0", true},
    {"ro.build.display.id", "u:object_r:build_prop:s0", true},
    {"ro.build.fingerprint", "u:object_r:fingerprint_prop:s0", true},
    {"ro.build.flavor", "u:object_r:build_prop:s0", true},
    {"ro.build.id", "u:object_r:build_prop:s0", true},
    {"ro.build.tags", "u:object_r:build_prop:s0", true},
    {"ro.build.type", "u:object_r:build_prop:s0", true},
    {"ro.build.version.all_codenames", "u:object_r:build_prop:s0", true},
    {"ro.build.version.codename", "u:object_r:build_prop:s0", true},
    {"ro.build.version.incremental", "u:object_r:build_prop:s0", true},
    {"ro.build.version.min_supported_target_sdk", "u:object_r:build_prop:s0", true},
    {"ro.build.version.release", "u:object_r:build_prop:s0", true},
    {"ro.build.version.release_or_codename", "u:object_r:build_prop:s0", true},
    {"ro.build.version.sdk", "u:object_r:build_prop:s0", true},
    {"ro.build.version.security_patch", "u:object_r:build_prop:s0", true},
    {"ro.dalvik.vm.native.bridge", "u:object_r:dalvik_config_prop:s0", true},
    {"ro.debuggable", "u:object_r:userdebug_or_eng_prop:s0", true},
    {"ro.hardware", "u:object_r:bootloader_prop:s0", true},
    {"ro.hardware.", "u:object_r:vendor_default_prop:s0", false},
    {"ro.hardware.egl", "u:object_r:exported_default_prop:s0", true},
    {"ro.hardware.vulkan", "u:object_r:exported_default_prop:s0", true},
    {"ro.hw.", "u:object_r:system_prop:s0", false},
    {"ro.opengles.version", "u:object_r:graphics_config_prop:s0", true},
    {"ro.product.board", "u:object_r:build_vendor_prop:s0", true},
    {"ro.product.brand", "u:object_r:build_prop:s0", true},
    {"ro.product.cpu.abi", "u:object_r:build_prop:s0", true},
    {"ro.product.cpu.abilist", "u:object_r:build_prop:s0", true},
    {"ro.product.cpu.abilist32", "u:object_r:build_prop:s0", true},
    {"ro.product.cpu.abilist64", "u:object_r:build_prop:s0", true},
    {"ro.product.device", "u:object_r:build_prop:s0", true},
    {"ro.product.first_api_level", "u:object_r:build_vendor_prop:s0", true},
    {"ro.product.manufacturer", "u:object_r:build_prop:s0", true},
    {"ro.product.model", "u:object_r:build_prop:s0", true},
    {"ro.product.name", "u:object_r:build_prop:s0", true},
    {"ro.sf.lcd_density", "u:object_r:surfaceflinger_prop:s0", true},
    {"ro.soc.manufacturer", "u:object_r:soc_prop:s0", true},
    {"ro.soc.model", "u:object_r:soc_prop:s0", true},
    {"ro.treble.enabled", "u:object_r:build_prop:s0", true},
    {"ro.zygote", "u:object_r:dalvik_config_prop:s0", true},
    {"sys.", "u:object_r:system_prop:s0", false},
    {"sys.use_memfd", "u:object_r:use_memfd_prop:s0", true},
};

/// A device profile (ADR-0065): the names android.os.Build reads, as a phone's build properties give them, from the
/// public device listings; the default has none and keeps the host's own (area()). With them the device's own
/// properties that Android 15 gives an app: its board, the API level it shipped with, its characteristics, its GLES
/// driver's name and the CPU its ART compiles for, from the phone's public device tree where one exists.
struct DeviceProfile {
    std::string_view name;
    std::pair<std::string_view, std::string_view> values[24];
};
constexpr DeviceProfile device_profiles[] = {
    {"pixel",
     {{"ro.product.manufacturer", "Google"},
      {"ro.product.brand", "google"},
      {"ro.product.model", "Pixel 9"},
      {"ro.product.device", "tokay"},
      {"ro.product.name", "tokay"},
      {"ro.hardware", "tokay"},
      {"ro.soc.manufacturer", "Google"},
      {"ro.soc.model", "Tensor G4"},
      // device/google/caimito and zumapro: SHIPPING_API_LEVEL 34, PRODUCT_CHARACTERISTICS nosdcard, ro.hardware.egl
      // mali, TARGET_CPU_VARIANT cortex-a55; the board by the codename, as Pixels name it. Its ro.hardware.vulkan
      // (mali) is not taken: libvulkan loads vulkan.<value>.so, and the driver is MoltenVK's (area()).
      {"ro.product.board", "tokay"},
      {"ro.product.first_api_level", "34"},
      {"ro.build.characteristics", "nosdcard"},
      {"ro.hardware.egl", "mali"},
      {"dalvik.vm.isa.arm64.variant", "cortex-a55"},
      // The GPU's identity (step 4 and the amendment), which the front libs of GLES and Vulkan read to replace
      // ANGLE's and MoltenVK's, only under a profile: the real device's, from its public gpuinfo.org reports (Android
      // 15, driver r50p0). Numbers in decimal: vendorID 0x13B5 (ARM's), deviceID 0xB8A20000, driverVersion
      // VK_MAKE_VERSION(50, 0, 0) as ARM encodes rNpM; driverID 9 is VK_DRIVER_ID_ARM_PROPRIETARY. GL_VERSION keeps
      // the true "OpenGL ES X.Y" and takes the tag after it.
      {"ro.minato.gpu.gl_vendor", "ARM"},
      {"ro.minato.gpu.gl_renderer", "Mali-G715"},
      {"ro.minato.gpu.gl_version_tag", " v1.r50p0-00eac0.81b105a98eb8ea9f0949c962642acd8b"},
      {"ro.minato.gpu.vk_device_name", "Mali-G715"},
      {"ro.minato.gpu.vk_vendor_id", "5045"},
      {"ro.minato.gpu.vk_device_id", "3097624576"},
      {"ro.minato.gpu.vk_driver_version", "209715200"},
      {"ro.minato.gpu.vk_driver_id", "9"},
      {"ro.minato.gpu.vk_driver_name", "Mali-G715"},
      {"ro.minato.gpu.vk_driver_info", "v1.r50p0-00eac0.81b105a98eb8ea9f0949c962642acd8b"}}},
    {"galaxy",
     {{"ro.product.manufacturer", "samsung"},
      {"ro.product.brand", "samsung"},
      {"ro.product.model", "SM-S921B"},
      {"ro.product.device", "e1s"},
      {"ro.product.name", "e1sxxx"},
      {"ro.hardware", "s5e9945"},
      {"ro.soc.manufacturer", "Samsung"},
      {"ro.soc.model", "S5E9945"},
      // The s5e9945 board's public tree: PRODUCT_SHIPPING_API_LEVEL 34, ro.hardware.egl angle (its GLES is ANGLE, as
      // the renderer below says), TARGET_CPU_VARIANT cortex-a76; no characteristics, so the build's default stays;
      // the board by the hardware's name.
      {"ro.product.board", "s5e9945"},
      {"ro.product.first_api_level", "34"},
      {"ro.hardware.egl", "angle"},
      {"dalvik.vm.isa.arm64.variant", "cortex-a76"},
      // The real device's GPU identity (Android 15, driver 24.3.9): its GLES is ANGLE on Vulkan, as ours. vendorID
      // 0x144D (Samsung's), deviceID 0x02600200, driverVersion 0x06003009; driverID 21 is
      // VK_DRIVER_ID_SAMSUNG_PROPRIETARY. The GL_RENDERER is longer than PROP_VALUE_MAX: a long read-only value.
      {"ro.minato.gpu.gl_vendor", "Google Inc. (Samsung Electronics Co., Ltd.)"},
      {"ro.minato.gpu.gl_renderer", "ANGLE (Samsung Electronics Co. Ltd., Vulkan 1.3.279 (Samsung Xclipse 940 "
                                    "(0x02600200)), Samsung Proprietary driver-24.3.9)"},
      {"ro.minato.gpu.gl_version_tag", ".0 (ANGLE 2.1.0 git hash: unknown hash)"},
      {"ro.minato.gpu.vk_device_name", "Samsung Xclipse 940"},
      {"ro.minato.gpu.vk_vendor_id", "5197"},
      {"ro.minato.gpu.vk_device_id", "39846400"},
      {"ro.minato.gpu.vk_driver_version", "100675593"},
      {"ro.minato.gpu.vk_driver_id", "21"},
      {"ro.minato.gpu.vk_driver_name", "Samsung Proprietary driver"},
      {"ro.minato.gpu.vk_driver_info", "Driver version: 24.3.9, git hash: e5014ade39 "}}},
    // graphics.vulkan_profile_partial's profile, no real device: the GPU's identity without the driver's properties,
    // as a profile from the report of a driver without VK_KHR_driver_properties would give it. libvulkan keeps the
    // driver's own ID, name and info in a chain then. No Build names, so they stay the host's.
    {"partial",
     {{"ro.minato.gpu.vk_device_name", "Partial GPU"},
      {"ro.minato.gpu.vk_vendor_id", "5045"},
      {"ro.minato.gpu.vk_device_id", "1"},
      {"ro.minato.gpu.vk_driver_version", "1"}}},
};
/// apkrt_set_device_profile's, none (the host's own names) until it is called.
std::atomic<const DeviceProfile *> device_profile{nullptr};

/// The profile the last line of note_profile named: its index in device_profiles, -1 the default, -2 none yet.
std::atomic<std::ptrdiff_t> noted_profile{-2};

/// The value `name` has in an area built with `profile`: the profile's, else `host`, which area() adds after it.
std::string_view value_under(const DeviceProfile *profile, std::string_view name, std::string_view host) {
    if (profile != nullptr) {
        for (const auto &[key, value] : profile->values) {
            if (key == name) return value;
        }
    }
    return host;
}

/// In a real session (MINATO_LOADER_LOG), one line when an area holds another profile than the last line named:
/// "I/apkrt   : device profile galaxy: ro.product.model SM-S921B, ro.product.device e1s", the profile's name or
/// "default" and the values Build.MODEL and Build.DEVICE read. bionic opens the area at libc's start, so an app's start
/// writes it once, and its session log says which profile it ran with.
void note_profile(const DeviceProfile *profile, std::string_view host) {
    if (::getenv("MINATO_LOADER_LOG") == nullptr) return;
    const std::ptrdiff_t index = profile != nullptr ? profile - device_profiles : -1;
    if (noted_profile.exchange(index, std::memory_order_relaxed) == index) return;
    const std::string line =
        std::format("I/apkrt   : device profile {}: ro.product.model {}, ro.product.device {}\n",
                    profile != nullptr ? profile->name : "default", value_under(profile, "ro.product.model", host),
                    value_under(profile, "ro.product.device", host));
    static_cast<void>(::write(STDERR_FILENO, line.data(), line.size()));
}

/// apkrt_set_opengles_version's, ES 3.0 until graphics/host puts ANGLE on its Vulkan backend.
std::atomic<std::uint32_t> opengles_version{0x30000};

/// The host's hw.machine, Apple's name of the device: "iPhone16,2" for the iPhone 15 Pro Max; on the Mac, its
/// processor's. No table turns it into a marketing name (decision 9).
std::string machine() {
    char name[64] = "";
    std::size_t size = sizeof name;
    if (::sysctlbyname("hw.machine", name, &size, nullptr, 0) != 0) return {};
    return name;
}

/// The host's time zone as the system names it, an IANA ID such as "Europe/Berlin": the iPhone's zone, or the Mac's.
/// Empty when it has none.
std::string time_zone() {
    const CFTimeZoneRef zone = CFTimeZoneCopySystem();
    if (zone == nullptr) return {};
    char name[value_max] = "";
    const bool named = CFStringGetCString(CFTimeZoneGetName(zone), name, sizeof name, kCFStringEncodingUTF8);
    CFRelease(zone);
    return named ? name : std::string();
}

/// The area as it is written: data_'s objects at offsets from data_, which the trie's links hold.
class Area {
public:
    /// prop_area's constructor: the root node, then the dirty backup area of PROP_VALUE_MAX bytes.
    Area() : bytes_(area_size, '\0') {
        store_header(8, area_magic);
        store_header(12, area_version);
        used_ = node_size + value_max;
    }

    /// prop_area::add: the property `name` with `value`, under the nodes of its dot-separated parts; false when
    /// a part is empty, the area full, or the value too long for a property that is not read-only, as
    /// __system_property_add refuses it. A name already there keeps its value.
    bool add(std::string_view name, std::string_view value) {
        if (value.size() >= value_max && !name.starts_with("ro.")) return false;
        std::uint32_t current = 0;  // the root node
        for (std::string_view rest = name;;) {
            const auto dot = rest.find('.');
            const auto part = rest.substr(0, dot);
            if (part.empty()) return false;
            std::optional<std::uint32_t> next;
            if (load(current + node_children) == 0) {
                next = new_node(part);
                if (next) store(current + node_children, *next);
            } else {
                next = node_in(load(current + node_children), part);
            }
            if (!next) return false;
            current = *next;
            if (dot == std::string_view::npos) break;
            rest = rest.substr(dot + 1);
        }
        if (load(current + node_prop) != 0) return true;
        const auto info = new_info(name, value);
        if (!info) return false;
        store(current + node_prop, *info);
        return true;
    }

    /// The area's bytes, with bytes_used_ in its header.
    std::string bytes() && {
        store_header(0, used_);
        return std::move(bytes_);
    }

private:
    std::string bytes_;
    std::uint32_t used_ = 0;

    char *data() { return bytes_.data() + header_size; }

    std::uint32_t load(std::uint32_t offset) {
        std::uint32_t value;
        std::memcpy(&value, data() + offset, sizeof value);
        return value;
    }
    void store(std::uint32_t offset, std::uint32_t value) { std::memcpy(data() + offset, &value, sizeof value); }
    void store_header(std::size_t offset, std::uint32_t value) {
        std::memcpy(bytes_.data() + offset, &value, sizeof value);
    }

    /// allocate_obj: `size` bytes, aligned to 4, after what is used; nothing when the area is full.
    std::optional<std::uint32_t> allocate(std::size_t size) {
        const auto aligned = static_cast<std::uint32_t>((size + 3) & ~std::size_t{3});
        if (used_ + aligned > area_size - header_size) return std::nullopt;
        const auto offset = used_;
        used_ += aligned;
        return offset;
    }

    /// new_prop_trie_node: a node named `name`, its name NUL-terminated.
    std::optional<std::uint32_t> new_node(std::string_view name) {
        const auto offset = allocate(node_size + name.size() + 1);
        if (!offset) return offset;
        store(*offset, static_cast<std::uint32_t>(name.size()));
        std::memcpy(data() + *offset + node_size, name.data(), name.size());
        return offset;
    }

    /// new_prop_info: a short value in the prop_info, its length in the serial's top byte; a value of
    /// PROP_VALUE_MAX bytes or more after it, with kLongFlag and the message for get, as prop_info's long form.
    std::optional<std::uint32_t> new_info(std::string_view name, std::string_view value) {
        const auto offset = allocate(info_size + name.size() + 1);
        if (!offset) return offset;
        if (value.size() >= value_max) {
            const auto long_value = allocate(value.size() + 1);
            if (!long_value) return long_value;
            std::memcpy(data() + *long_value, value.data(), value.size());
            store(*offset, static_cast<std::uint32_t>(long_error.size()) << 24 | long_flag);
            std::memcpy(data() + *offset + info_value, long_error.data(), long_error.size());
            store(*offset + info_long_offset, *long_value - *offset);
        } else {
            store(*offset, static_cast<std::uint32_t>(value.size()) << 24);
            std::memcpy(data() + *offset + info_value, value.data(), value.size());
        }
        std::memcpy(data() + *offset + info_size, name.data(), name.size());
        return offset;
    }

    /// find_prop_trie_node with alloc_if_needed: `name`'s node in the binary tree of one level, ordered by
    /// length first (cmp_prop_name), added where the search ends.
    std::optional<std::uint32_t> node_in(std::uint32_t current, std::string_view name) {
        while (true) {
            const std::uint32_t length = load(current);
            const std::string_view node_name(data() + current + node_size, length);
            const int order = name.size() != length ? (name.size() < length ? -1 : 1) : name.compare(node_name);
            if (order == 0) return current;
            const std::uint32_t link = current + (order < 0 ? node_left : node_right);
            if (load(link) == 0) {
                const auto added = new_node(name);
                if (added) store(link, *added);
                return added;
            }
            current = load(link);
        }
    }
};

/// Every property the runtime sets, in the order an Area takes them, each name once with its first value: the
/// profile's names first, so they win over the table's and the host's below. The profile is loaded once, so that the
/// line names the profile these values hold.
std::vector<std::pair<std::string, std::string>> values() {
    std::vector<std::pair<std::string, std::string>> all;
    const auto add = [&all](std::string_view name, std::string_view value) {
        for (const auto &[known, _] : all) {
            if (known == name) return;
        }
        all.emplace_back(name, value);
    };
    const DeviceProfile *const profile = device_profile.load();
    if (profile != nullptr) {
        for (const auto &[name, value] : profile->values) {
            if (!name.empty()) add(name, value);  // a profile with fewer names leaves the rest empty
        }
    }
    for (const auto &[name, value] : properties) add(name, value);
    const std::string model = machine();
    add("ro.product.model", model);
    add("ro.product.device", model);
    add("ro.product.name", model);
    add("ro.soc.model", model);
    note_profile(profile, model);
    // The device's time zone, which Android keeps in persist.sys.timezone and every process reads: bionic's
    // localtime, libcore's default time zone and ICU's through it. Without it they
    // take GMT, as on an Android device whose zone was never set.
    if (const std::string zone = time_zone(); !zone.empty()) add("persist.sys.timezone", zone);
    // The Vulkan driver's name, which Android 15's libvulkan reads to load vulkan.<name>.so (driver.cpp), only while
    // graphics/host provides Vulkan: MoltenVK, none in the Simulator. The framework reports the vulkan.* features
    // only with it (ADR-0045). The host sets its providers before the program starts, so before libc opens the area.
    if (host_calls::has_provider("vulkan")) add("ro.hardware.vulkan", "moltenvk");
    // ES 3.1 on ANGLE's Vulkan backend, ES 3.0 on Metal (ADR-0044 d)), set before the program starts as the
    // providers are.
    add("ro.opengles.version", std::to_string(opengles_version.load()));
    // The install-sources grant (apkrt_set_install_sources) for PackageManager.canRequestPackageInstalls, read at the
    // start; a run-time grant reaches the framework by APKRT_EVENT_INSTALL_SOURCES_RESULT (the area is a snapshot).
    add("minato.install_sources", install_sources::granted() ? "1" : "0");
    // The build's flavor and fingerprint, made of the names above as the build makes them: the product and the
    // build's type, and the form Build.deriveFingerprint gives where a device has none, so Build.FINGERPRINT stays.
    const auto value_of = [&all](std::string_view name) {
        for (const auto &[known, value] : all) {
            if (known == name) return value;
        }
        return std::string();
    };
    const std::string flavor = value_of("ro.product.name") + "-" + value_of("ro.build.type");
    const std::string fingerprint =
        std::format("{}/{}/{}:{}/{}/{}:{}/{}", value_of("ro.product.brand"), value_of("ro.product.name"),
                    value_of("ro.product.device"), value_of("ro.build.version.release"), value_of("ro.build.id"),
                    value_of("ro.build.version.incremental"), value_of("ro.build.type"), value_of("ro.build.tags"));
    add("ro.build.flavor", flavor);
    add("ro.build.fingerprint", fingerprint);
    return all;
}

/// The area of the properties in `context`, or of all of them without one.
std::string area_holding(std::optional<std::string_view> context) {
    Area written;
    for (const auto &[name, value] : values()) {
        if (!context || context_of(name) == *context) written.add(name, value);
    }
    return std::move(written).bytes();
}

/// The contexts property_info names, sorted as its FindContextIndex's binary search needs: every rule's and
/// default_prop. Each has its area in the folder, an empty one where the runtime sets nothing in it, as init makes
/// one for every context.
std::vector<std::string_view> contexts_named() {
    std::vector<std::string_view> names{default_context};
    for (const auto &rule : context_rules) names.push_back(rule.context);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

/// property_info (property_info_parser.h): the header (current and minimum version 1, as libpropertyinfoserializer
/// writes them), the contexts, the one type "string", and a root node "root" with default_prop's context, whose
/// prefixes (the longest first: CheckPrefixMatch takes the first that matches) and exact matches are the rules.
/// The node has no children, so GetPropertyInfoIndexes matches each rule against the whole name there.
std::string serialized_info() {
    const auto contexts = contexts_named();
    std::string bytes(24, '\0');  // PropertyInfoAreaHeader, filled in last
    const auto here = [&bytes] { return static_cast<std::uint32_t>(bytes.size()); };
    const auto put = [&bytes](std::uint32_t value) { bytes.append(reinterpret_cast<const char *>(&value), 4); };
    const auto text = [&bytes, &here](std::string_view string) {
        const auto at = here();
        bytes.append(string);
        bytes.push_back('\0');
        return at;
    };
    std::vector<std::uint32_t> context_names;
    for (const auto context : contexts) context_names.push_back(text(context));
    const auto type_name = text("string");
    const auto root_name = text("root");
    std::vector<const ContextRule *> prefixes, exacts;
    for (const auto &rule : context_rules) (rule.exact ? exacts : prefixes).push_back(&rule);
    std::stable_sort(prefixes.begin(), prefixes.end(),
                     [](const ContextRule *a, const ContextRule *b) { return a->name.size() > b->name.size(); });
    std::vector<std::uint32_t> rule_names;
    for (const auto *rule : prefixes) rule_names.push_back(text(rule->name));
    for (const auto *rule : exacts) rule_names.push_back(text(rule->name));
    bytes.resize((bytes.size() + 3) & ~std::size_t{3});  // the arrays and structs that follow are read as uint32_t
    const auto index_of = [&contexts](std::string_view context) {
        return static_cast<std::uint32_t>(std::lower_bound(contexts.begin(), contexts.end(), context) -
                                          contexts.begin());
    };
    const auto contexts_offset = here();
    put(static_cast<std::uint32_t>(contexts.size()));
    for (const auto name : context_names) put(name);
    const auto types_offset = here();
    put(1);
    put(type_name);
    const auto entry = [&](std::uint32_t name, std::size_t length, std::uint32_t context, std::uint32_t type) {
        const auto at = here();  // PropertyEntry
        put(name);
        put(static_cast<std::uint32_t>(length));
        put(context);
        put(type);
        return at;
    };
    const auto root_entry = entry(root_name, 4, index_of(default_context), 0);
    std::vector<std::uint32_t> entries;
    std::size_t next_name = 0;
    for (const auto *rule : prefixes) {
        entries.push_back(entry(rule_names[next_name++], rule->name.size(), index_of(rule->context), ~0u));
    }
    for (const auto *rule : exacts) {
        entries.push_back(entry(rule_names[next_name++], rule->name.size(), index_of(rule->context), ~0u));
    }
    const auto prefix_array = here();
    for (std::size_t index = 0; index < prefixes.size(); ++index) put(entries[index]);
    const auto exact_array = here();
    for (std::size_t index = prefixes.size(); index < entries.size(); ++index) put(entries[index]);
    const auto root = here();  // TrieNodeInternal
    put(root_entry);
    put(0);  // no child nodes
    put(0);
    put(static_cast<std::uint32_t>(prefixes.size()));
    put(prefix_array);
    put(static_cast<std::uint32_t>(exacts.size()));
    put(exact_array);
    const std::uint32_t header[] = {1, 1, here(), contexts_offset, types_offset, root};
    std::memcpy(bytes.data(), header, sizeof header);
    return bytes;
}

}  // namespace

std::string_view context_of(std::string_view name) {
    for (const auto &rule : context_rules) {
        if (rule.exact && rule.name == name) return rule.context;
    }
    const ContextRule *longest = nullptr;
    for (const auto &rule : context_rules) {
        if (rule.exact || !name.starts_with(rule.name)) continue;
        if (longest == nullptr || rule.name.size() > longest->name.size()) longest = &rule;
    }
    return longest != nullptr ? longest->context : default_context;
}

std::optional<std::string> file(std::string_view name) {
    if (name == "property_info") return serialized_info();
    if (name == "properties_serial") return Area().bytes();  // init's serial area: an area without properties
    for (const auto context : contexts_named()) {
        if (context == name) return area_holding(context);
    }
    return std::nullopt;
}

std::optional<std::size_t> size_of(std::string_view name) {
    if (name == "property_info") return serialized_info().size();
    if (name == "properties_serial") return area_size;
    for (const auto context : contexts_named()) {
        if (context == name) return area_size;
    }
    return std::nullopt;
}

std::vector<std::string> files() {
    std::vector<std::string> names{"property_info", "properties_serial"};
    for (const auto context : contexts_named()) names.emplace_back(context);
    return names;
}

std::string area() { return area_holding(std::nullopt); }

}  // namespace apkrt::properties

extern "C" int apkrt_set_opengles_version(uint32_t version) {
    if (version != 0x30000 && version != 0x30001) return -1;
    apkrt::properties::opengles_version.store(version);
    return 0;
}

extern "C" int apkrt_set_device_profile(const char *name) {
    if (name == nullptr || *name == '\0') {
        apkrt::properties::device_profile.store(nullptr);
        return 0;
    }
    for (const auto &profile : apkrt::properties::device_profiles) {
        if (profile.name == name) {
            apkrt::properties::device_profile.store(&profile);
            return 0;
        }
    }
    return -1;
}
