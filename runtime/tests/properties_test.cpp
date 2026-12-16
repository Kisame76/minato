// Checks the device and version values of the property area (ADR-0039 decision 9) as android.os.Build reads them at
// its start: the ABI lists, whose 64-bit one gives Build.CPU_ABI; Android 15's version as a user build, whose code
// names give Build.VERSION.ACTIVE_CODENAMES, the list of known ones too long for a short value; the device as the
// host names it, not an emulator, with the fingerprint that Build would derive from its names; the properties of its
// own that Android 15 gives an app, and no ro.debuggable, which no app may read there; the density and the GLES
// version; the Vulkan driver's name only while graphics/host provides Vulkan; in a real session, the line that names
// the device profile.
// The area is read as bionic reads it (prop_area.cpp's find_property, prop_info's short and long values);
// fixture.property-test reads it through bionic itself. Then the folder /dev/__properties__ as Android 15 lays it out:
// property_info, walked as system/core's property_info_parser.cpp walks it, names each property's context as
// AOSP's property_contexts does, and each context's area holds its properties and no others.
#include "install_sources.h"
#include "properties.h"

#include "APKRuntime/apkrt.h"
#include "check.h"

#include <CoreFoundation/CoreFoundation.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::size_t header_size = 128;
// struct prop_trie_node: namelen, prop, left, right, children, then the name.
constexpr std::uint32_t node_prop = 4, node_left = 8, node_right = 12, node_children = 16, node_name = 20;
// struct prop_info: serial, then the value, or for a long one a message for get and the value's offset.
constexpr std::uint32_t info_value = 4, info_long_offset = info_value + 56, info_size = 96;
constexpr std::uint32_t long_flag = 1u << 16;
constexpr std::string_view long_error = "Must use __system_property_read_callback() to read";

std::string area = apkrt::properties::area();  // without providers; the Vulkan test builds it again

std::uint32_t load(std::uint32_t offset, const std::string &bytes = area) {
    std::uint32_t value;
    std::memcpy(&value, bytes.data() + header_size + offset, sizeof value);
    return value;
}

/// The offset of `name`'s prop_info in `bytes`, as bionic's find_property follows the trie; nothing when it is not
/// there.
std::optional<std::uint32_t> find(std::string_view name, const std::string &bytes = area) {
    std::uint32_t current = 0;  // the root node
    for (std::string_view rest = name;;) {
        const auto dot = rest.find('.');
        const auto part = rest.substr(0, dot);
        std::uint32_t node = load(current + node_children, bytes);
        while (node != 0) {
            const std::uint32_t length = load(node, bytes);
            const std::string_view node_part(bytes.data() + header_size + node + node_name, length);
            const int order = part.size() != length ? (part.size() < length ? -1 : 1) : part.compare(node_part);
            if (order == 0) break;
            node = load(node + (order < 0 ? node_left : node_right), bytes);
        }
        if (node == 0) return std::nullopt;
        current = node;
        if (dot == std::string_view::npos) break;
        rest = rest.substr(dot + 1);
    }
    const std::uint32_t info = load(current + node_prop, bytes);
    return info != 0 ? std::optional(info) : std::nullopt;
}

/// `name`'s value in `bytes` as __system_property_read_callback gives it, a long one whole; nothing when it is not
/// there.
std::optional<std::string> get(std::string_view name, const std::string &bytes = area) {
    const auto info = find(name, bytes);
    if (!info) return std::nullopt;
    const std::uint32_t serial = load(*info, bytes);
    const char *const at = bytes.data() + header_size + *info;
    if ((serial & long_flag) != 0) return std::string(at + load(*info + info_long_offset, bytes));
    return std::string(at + info_value, serial >> 24);
}

/// The host's hw.machine, as iOS names the iPhone ("iPhone16,2") and macOS the Mac's processor.
std::string machine() {
    char name[64] = "";
    std::size_t size = sizeof name;
    CHECK(::sysctlbyname("hw.machine", name, &size, nullptr, 0) == 0);
    return name;
}

/// The host's time zone, as the system names it: an IANA ID such as "Europe/Berlin".
std::string host_time_zone() {
    const CFTimeZoneRef zone = CFTimeZoneCopySystem();
    CHECK(zone != nullptr);
    char name[92] = "";
    CHECK(CFStringGetCString(CFTimeZoneGetName(zone), name, sizeof name, kCFStringEncodingUTF8));
    CFRelease(zone);
    return name;
}

TEST(the_abi_lists_name_arm64_v8a_alone) {
    CHECK(get("ro.product.cpu.abilist") == "arm64-v8a");
    CHECK(get("ro.product.cpu.abilist64") == "arm64-v8a");
    CHECK(get("ro.product.cpu.abilist32") == "");
}

TEST(the_version_is_android_15s_as_a_user_build) {
    // [verified: the emulator's getprop, 2026-10-01], but for the build's type and tags.
    CHECK(get("ro.build.id") == "AE3A.240806.019");
    CHECK(get("ro.build.version.incremental") == "12368160");
    CHECK(get("ro.build.version.release_or_preview_display") == "15");
    CHECK(get("ro.build.version.all_codenames") == "REL");
    CHECK(get("ro.build.version.known_codenames") ==
          "Base,Base11,Cupcake,Donut,Eclair,Eclair01,EclairMr1,Froyo,Gingerbread,GingerbreadMr1,Honeycomb,"
          "HoneycombMr1,HoneycombMr2,IceCreamSandwich,IceCreamSandwichMr1,JellyBean,JellyBeanMr1,JellyBeanMr2,"
          "Kitkat,KitkatWatch,Lollipop,LollipopMr1,M,N,NMr1,O,OMr1,P,Q,R,S,Sv2,Tiramisu,UpsideDownCake,"
          "VanillaIceCream");
    CHECK(get("ro.build.version.min_supported_target_sdk") == "28");
    CHECK(get("ro.build.type") == "user");
    CHECK(get("ro.build.tags") == "release-keys");
}

TEST(a_long_value_is_written_as_bionic_writes_it) {
    const auto info = find("ro.build.version.known_codenames");
    CHECK(info.has_value());
    if (!info) return;
    CHECK(load(*info) == (static_cast<std::uint32_t>(long_error.size()) << 24 | long_flag));
    CHECK(std::string_view(area.data() + header_size + *info + info_value) == long_error);
    // The value lies past the prop_info and its name, at an offset from the prop_info.
    CHECK(load(*info + info_long_offset) >= info_size + std::strlen("ro.build.version.known_codenames") + 1);
}

TEST(the_device_is_the_host_and_no_emulator) {
    CHECK(get("ro.product.manufacturer") == "Apple");
    CHECK(get("ro.product.brand") == "Apple");
    CHECK(get("ro.hardware") == "minato");
    CHECK(get("ro.product.model") == machine());
    CHECK(get("ro.product.device") == machine());
    CHECK(get("ro.product.name") == machine());
    CHECK(get("ro.product.board") == "minato");
    CHECK(get("ro.soc.manufacturer") == "Apple");
    CHECK(get("ro.soc.model") == machine());
    CHECK(get("ro.hardware.egl") == "angle");  // ANGLE's GLES, named as Android names it
    // The fingerprint and the flavor as the build makes them from the values above; no emulator's flag.
    CHECK(get("ro.build.fingerprint") ==
          "Apple/" + machine() + "/" + machine() + ":15/AE3A.240806.019/12368160:user/release-keys");
    CHECK(get("ro.build.flavor") == machine() + "-user");
    CHECK(!get("ro.boot.qemu"));
    CHECK(!get("ro.kernel.qemu"));
}

TEST(the_properties_android_15_gives_an_app_of_its_own_device_are_there) {
    // What an app reads of Android 15's own device beside Build's names [verified: the SDK's Android 15 image]: the
    // ABI and a 64-bit zygote, no native bridge, the CPU that dex2oat compiles for, the build's date and display ID
    // (its ID, as a user build shows it), and the characteristics and first API level of a device that sets none.
    CHECK(get("ro.product.cpu.abi") == "arm64-v8a");
    CHECK(get("ro.zygote") == "zygote64");
    CHECK(get("ro.dalvik.vm.native.bridge") == "0");
    CHECK(get("dalvik.vm.isa.arm64.variant") == "generic");
    CHECK(get("dalvik.vm.isa.arm64.features") == "default");
    CHECK(get("ro.build.date.utc") == "1726262582");
    CHECK(get("ro.build.display.id") == "AE3A.240806.019");
    CHECK(get("ro.build.characteristics") == "default");
    CHECK(get("ro.product.first_api_level") == "35");
}

TEST(the_density_is_480_and_gles_3_0) {
    CHECK(get("ro.sf.lcd_density") == "480");
    CHECK(get("ro.opengles.version") == "196608");
}

TEST(the_earlier_values_stay) {
    CHECK(get("ro.build.version.sdk") == "35");
    CHECK(get("ro.build.version.release") == "15");
    CHECK(get("dalvik.vm.heapsize") == "512m");
    // Android 15 never lets an app read ro.debuggable (userdebug_or_eng_prop), so an app finds none.
    CHECK(!get("ro.debuggable"));
}

TEST(the_time_zone_is_the_hosts) {
    // Android keeps the device's zone in persist.sys.timezone, which bionic's localtime and libcore's default time
    // zone read: the iPhone's zone, or the Mac's.
    CHECK(get("persist.sys.timezone") == host_time_zone());
}

TEST(libcutils_ashmem_takes_memfd_create) {
    // ashmem-dev.cpp's __has_memfd_support wants both before it tries memfd_create; Minato has no /dev/ashmem.
    CHECK(get("ro.treble.enabled") == "true");
    CHECK(get("sys.use_memfd") == "true");
}

TEST(the_vulkan_driver_is_named_only_while_graphics_host_provides_vulkan) {
    // ro.hardware.vulkan names the driver that Android 15's libvulkan loads, vulkan.<value>.so (driver.cpp), and the
    // framework reports the vulkan.* features only with it (ADR-0045). graphics/host provides Vulkan with MoltenVK
    // on the iPhone and the Mac, and not in the Simulator (ADR-0030 decision 3).
    CHECK(!get("ro.hardware.vulkan"));
    const apkrt_host_provider provider = [](void *, void **, std::size_t, std::uint64_t) { return 0; };
    CHECK(apkrt_set_host_provider("gles", provider, nullptr) == 0);
    area = apkrt::properties::area();
    CHECK(!get("ro.hardware.vulkan"));
    CHECK(apkrt_set_host_provider("vulkan", provider, nullptr) == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.hardware.vulkan") == "moltenvk");
    CHECK(apkrt_set_host_provider("vulkan", nullptr, nullptr) == 0);
    area = apkrt::properties::area();
    CHECK(!get("ro.hardware.vulkan"));
    CHECK(apkrt_set_host_provider("gles", nullptr, nullptr) == 0);
}

TEST(the_gles_version_follows_angles_backend) {
    // ADR-0044 d): ES 3.1 while ANGLE draws on its Vulkan backend, which graphics/host sets before the program
    // starts; ES 3.0 on Metal. ActivityManager's reqGlEsVersion reads the property (ApplicationPackageManager).
    CHECK(apkrt_set_opengles_version(0x30001) == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.opengles.version") == "196609");
    CHECK(apkrt_set_opengles_version(0x30002) == -1);
    CHECK(apkrt_set_opengles_version(0x20000) == -1);
    area = apkrt::properties::area();
    CHECK(get("ro.opengles.version") == "196609");
    CHECK(apkrt_set_opengles_version(0x30000) == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.opengles.version") == "196608");
}

TEST(a_device_profile_replaces_the_names_build_reads_and_nothing_else) {
    // ADR-0065: the defaults are the host's (the test above); a profile gives a phone's names for the Build fields and
    // its device's own properties, and leaves the build type, the keys, the density and the Vulkan driver's name as
    // they are; the fingerprint follows its names.
    CHECK(apkrt_set_device_profile("pixel") == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.product.manufacturer") == "Google");
    CHECK(get("ro.product.brand") == "google");
    CHECK(get("ro.product.model") == "Pixel 9");
    CHECK(get("ro.product.device") == "tokay");
    CHECK(get("ro.product.name") == "tokay");
    CHECK(get("ro.hardware") == "tokay");
    CHECK(get("ro.soc.manufacturer") == "Google");
    CHECK(get("ro.soc.model") == "Tensor G4");
    CHECK(get("ro.product.board") == "tokay");
    CHECK(get("ro.product.first_api_level") == "34");
    CHECK(get("ro.build.characteristics") == "nosdcard");
    CHECK(get("ro.hardware.egl") == "mali");
    CHECK(get("dalvik.vm.isa.arm64.variant") == "cortex-a55");
    CHECK(get("ro.build.fingerprint") == "google/tokay/tokay:15/AE3A.240806.019/12368160:user/release-keys");
    CHECK(get("ro.build.flavor") == "tokay-user");
    CHECK(apkrt_set_device_profile("galaxy") == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.product.manufacturer") == "samsung");
    CHECK(get("ro.product.brand") == "samsung");
    CHECK(get("ro.product.model") == "SM-S921B");
    CHECK(get("ro.product.device") == "e1s");
    CHECK(get("ro.product.name") == "e1sxxx");
    CHECK(get("ro.hardware") == "s5e9945");
    CHECK(get("ro.soc.manufacturer") == "Samsung");
    CHECK(get("ro.soc.model") == "S5E9945");
    CHECK(get("ro.product.board") == "s5e9945");
    CHECK(get("ro.product.first_api_level") == "34");
    CHECK(get("ro.build.characteristics") == "default");
    CHECK(get("ro.hardware.egl") == "angle");
    CHECK(get("dalvik.vm.isa.arm64.variant") == "cortex-a76");
    CHECK(get("dalvik.vm.isa.arm64.features") == "default");
    CHECK(get("ro.build.type") == "user");
    CHECK(get("ro.build.tags") == "release-keys");
    CHECK(!get("ro.debuggable"));
    CHECK(get("ro.sf.lcd_density") == "480");
    CHECK(get("ro.product.cpu.abilist") == "arm64-v8a");
    CHECK(get("ro.build.fingerprint") == "samsung/e1sxxx/e1s:15/AE3A.240806.019/12368160:user/release-keys");
    CHECK(get("ro.build.flavor") == "e1sxxx-user");
    CHECK(!get("ro.hardware.vulkan"));
    CHECK(!get("ro.boot.qemu"));
}

TEST(a_profile_names_the_gpu_in_properties_that_exist_only_under_it) {
    // ADR-0065 step 4 and its amendment: the front libs of GLES and Vulkan read these to replace the GPU's identity
    // with the profile's real device's; without a profile none of them exists, so the host's own (ANGLE's,
    // MoltenVK's) stays.
    static const char *const names[] = {
        "ro.minato.gpu.gl_vendor",         "ro.minato.gpu.gl_renderer",      "ro.minato.gpu.gl_version_tag",
        "ro.minato.gpu.vk_device_name",    "ro.minato.gpu.vk_vendor_id",     "ro.minato.gpu.vk_device_id",
        "ro.minato.gpu.vk_driver_version", "ro.minato.gpu.vk_driver_id",     "ro.minato.gpu.vk_driver_name",
        "ro.minato.gpu.vk_driver_info"};
    CHECK(apkrt_set_device_profile("") == 0);
    area = apkrt::properties::area();
    for (const char *name : names) CHECK(!get(name));
    CHECK(apkrt_set_device_profile("pixel") == 0);
    area = apkrt::properties::area();
    for (const char *name : names) CHECK(get(name).has_value());
    CHECK(get("ro.minato.gpu.gl_vendor") == "ARM");
    CHECK(get("ro.minato.gpu.gl_renderer") == "Mali-G715");
    CHECK(get("ro.minato.gpu.vk_device_name") == "Mali-G715");
    CHECK(get("ro.minato.gpu.vk_vendor_id") == "5045");              // 0x13B5
    CHECK(get("ro.minato.gpu.vk_device_id") == "3097624576");        // 0xB8A20000
    CHECK(get("ro.minato.gpu.vk_driver_version") == "209715200");    // r50p0
    CHECK(get("ro.minato.gpu.vk_driver_id") == "9");                 // VK_DRIVER_ID_ARM_PROPRIETARY
    CHECK(apkrt_set_device_profile("galaxy") == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.minato.gpu.gl_vendor") == "Google Inc. (Samsung Electronics Co., Ltd.)");
    // Past PROP_VALUE_MAX: a long read-only value, whole.
    CHECK(get("ro.minato.gpu.gl_renderer") ==
          "ANGLE (Samsung Electronics Co. Ltd., Vulkan 1.3.279 (Samsung Xclipse 940 (0x02600200)), Samsung "
          "Proprietary driver-24.3.9)");
    CHECK(get("ro.minato.gpu.vk_device_name") == "Samsung Xclipse 940");
    CHECK(get("ro.minato.gpu.vk_vendor_id") == "5197");              // 0x144D
    CHECK(get("ro.minato.gpu.vk_device_id") == "39846400");          // 0x02600200
    CHECK(get("ro.minato.gpu.vk_driver_version") == "100675593");    // 24.3.9
    CHECK(get("ro.minato.gpu.vk_driver_id") == "21");                // VK_DRIVER_ID_SAMSUNG_PROPRIETARY
    CHECK(apkrt_set_device_profile("") == 0);
    area = apkrt::properties::area();
    CHECK(!get("ro.minato.gpu.gl_renderer"));
}

TEST(an_unknown_profile_is_refused_and_the_default_comes_back) {
    CHECK(apkrt_set_device_profile("pixel") == 0);
    CHECK(apkrt_set_device_profile("nokia") == -1);
    CHECK(apkrt_set_device_profile("Pixel") == -1);
    area = apkrt::properties::area();
    CHECK(get("ro.product.model") == "Pixel 9");  // the refused name left the profile as it was
    CHECK(apkrt_set_device_profile("") == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.product.manufacturer") == "Apple");
    CHECK(get("ro.product.brand") == "Apple");
    CHECK(get("ro.hardware") == "minato");
    CHECK(get("ro.product.model") == machine());
    CHECK(get("ro.product.device") == machine());
    CHECK(get("ro.product.name") == machine());
    CHECK(get("ro.soc.model") == machine());
    CHECK(get("ro.product.board") == "minato");
    CHECK(apkrt_set_device_profile("galaxy") == 0);
    CHECK(apkrt_set_device_profile(nullptr) == 0);
    area = apkrt::properties::area();
    CHECK(get("ro.product.manufacturer") == "Apple");
}

/// What the runtime writes to the process's stderr while `body` runs.
template <typename Body>
std::string stderr_of(Body body) {
    char path[] = "/tmp/apkrt-stderr-XXXXXX";
    const int file = ::mkstemp(path);
    const int saved = ::dup(STDERR_FILENO);
    ::dup2(file, STDERR_FILENO);
    body();
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
    std::string text(4096, '\0');
    const auto length = ::pread(file, text.data(), text.size(), 0);
    ::close(file);
    ::unlink(path);
    text.resize(length > 0 ? static_cast<std::size_t>(length) : 0);
    return text;
}

TEST(a_real_session_names_the_device_profile_and_the_model_and_device_its_area_gives) {
    // Which profile an app's start had, in the session log: bionic opens /dev/__properties__ at libc's start, and the
    // area is built then (proc.cpp). In a real session (MINATO_LOADER_LOG) the build names its profile and the two
    // values Build.MODEL and Build.DEVICE read from it, once while the profile stays; without a session, nothing.
    CHECK(apkrt_set_device_profile("galaxy") == 0);
    CHECK(stderr_of([] { area = apkrt::properties::area(); }).empty());
    ::setenv("MINATO_LOADER_LOG", "1", 1);
    const std::string galaxy = stderr_of([] { area = apkrt::properties::area(); });
    const std::string again = stderr_of([] { area = apkrt::properties::area(); });
    CHECK(galaxy == "I/apkrt   : device profile galaxy: ro.product.model SM-S921B, ro.product.device e1s\n");
    CHECK(get("ro.product.model") == "SM-S921B");
    CHECK(get("ro.product.device") == "e1s");
    CHECK(again.empty());
    CHECK(apkrt_set_device_profile("pixel") == 0);
    const std::string pixel = stderr_of([] { area = apkrt::properties::area(); });
    CHECK(pixel == "I/apkrt   : device profile pixel: ro.product.model Pixel 9, ro.product.device tokay\n");
    CHECK(apkrt_set_device_profile("") == 0);
    const std::string host = stderr_of([] { area = apkrt::properties::area(); });
    CHECK(host == "I/apkrt   : device profile default: ro.product.model " + machine() + ", ro.product.device " +
                      machine() + "\n");
    CHECK(get("ro.product.model") == machine());
    ::unsetenv("MINATO_LOADER_LOG");
    CHECK(apkrt_set_device_profile("galaxy") == 0);
    CHECK(stderr_of([] { area = apkrt::properties::area(); }).empty());
    CHECK(apkrt_set_device_profile("") == 0);
    area = apkrt::properties::area();  // leave the default for any later test
}

TEST(install_sources_publishes_minato_install_sources_from_the_grant) {
    // canRequestPackageInstalls reads minato.install_sources at the start (the property area is a start snapshot); the
    // host sets the grant with apkrt_set_install_sources before the program starts. Denied by default.
    apkrt::install_sources::reset();
    area = apkrt::properties::area();
    CHECK(get("minato.install_sources") == "0");
    apkrt::install_sources::set(true);
    area = apkrt::properties::area();
    CHECK(get("minato.install_sources") == "1");
    apkrt::install_sources::reset();
    area = apkrt::properties::area();  // leave the default for any later test
}

/// The context property_info (`info`) gives `name`, walked as system/core's property_info_parser.cpp
/// GetPropertyInfoIndexes walks it: down the nodes of its dot-separated parts, each node's context and then its
/// first matching prefix taken on the way, at the last node an exact match, else its prefixes again. Empty when the
/// file is too short to walk.
std::string context_in(const std::string &info, std::string_view name) {
    if (info.size() < 24) return {};
    const auto word = [&info](std::uint32_t offset) {
        std::uint32_t value = 0;
        if (offset + 4 <= info.size()) std::memcpy(&value, info.data() + offset, sizeof value);
        return value;
    };
    const auto text = [&info](std::uint32_t offset) { return std::string_view(info.data() + offset); };
    // PropertyEntry: name_offset, namelen, context_index, type_index. TrieNodeInternal: property_entry,
    // num_child_nodes, child_nodes, num_prefixes, prefix_entries, num_exact_matches, exact_match_entries.
    constexpr std::uint32_t none = ~0u;
    std::uint32_t context = none;
    const auto check_prefixes = [&](std::uint32_t node, std::string_view rest) {
        for (std::uint32_t index = 0; index < word(node + 12); ++index) {
            const std::uint32_t entry = word(word(node + 16) + 4 * index);
            if (!rest.starts_with(std::string_view(info.data() + word(entry), word(entry + 4)))) continue;
            if (word(entry + 8) != none) context = word(entry + 8);
            return;
        }
    };
    std::uint32_t node = word(20);
    std::string_view rest = name;
    for (;;) {
        if (const std::uint32_t own = word(word(node) + 8); own != none) context = own;
        check_prefixes(node, rest);
        const auto dot = rest.find('.');
        if (dot == std::string_view::npos) break;
        std::optional<std::uint32_t> child;
        for (std::uint32_t index = 0; index < word(node + 4); ++index) {
            const std::uint32_t candidate = word(word(node + 8) + 4 * index);
            if (text(word(word(candidate))) == rest.substr(0, dot)) child = candidate;
        }
        if (!child) break;
        node = *child;
        rest = rest.substr(dot + 1);
    }
    bool exact = false;
    for (std::uint32_t index = 0; index < word(node + 20) && !exact; ++index) {
        const std::uint32_t entry = word(word(node + 24) + 4 * index);
        if (text(word(entry)) != rest) continue;
        if (word(entry + 8) != none) context = word(entry + 8);
        exact = true;
    }
    if (!exact) check_prefixes(node, rest);
    if (context == none || context >= word(word(12))) return {};
    return std::string(text(word(word(12) + 4 + 4 * context)));
}

TEST(property_info_names_each_propertys_context_as_android_15) {
    // AOSP's private/property_contexts at android15-release for the names the runtime sets, and default_prop for a
    // name no line names.
    const auto info = apkrt::properties::file("property_info");
    CHECK(info.has_value());
    if (!info) return;
    std::uint32_t header[6] = {};
    CHECK(info->size() >= sizeof header);
    if (info->size() < sizeof header) return;
    std::memcpy(header, info->data(), sizeof header);
    CHECK(header[0] == 1 && header[1] == 1 && header[2] == info->size());  // versions, size (LoadPath's checks)
    CHECK(apkrt::properties::size_of("property_info") == info->size());
    const std::pair<std::string_view, std::string_view> wanted[] = {
        {"dalvik.vm.heapsize", "dalvik_config_prop"},
        {"dalvik.vm.isa.arm64.variant", "dalvik_config_prop"},
        {"dalvik.vm.usejit", "dalvik_config_prop"},
        {"hw.cameras", "system_prop"},
        {"minato.install_sources", "default_prop"},
        {"persist.sys.locale", "system_prop"},
        {"persist.sys.timezone", "timezone_prop"},
        {"ro.build.characteristics", "build_prop"},
        {"ro.build.date.utc", "build_prop"},
        {"ro.build.display.id", "build_prop"},
        {"ro.build.fingerprint", "fingerprint_prop"},
        {"ro.build.flavor", "build_prop"},
        {"ro.build.version.known_codenames", "default_prop"},
        {"ro.build.version.release_or_preview_display", "default_prop"},
        {"ro.build.version.sdk", "build_prop"},
        {"ro.dalvik.vm.native.bridge", "dalvik_config_prop"},
        {"ro.debuggable", "userdebug_or_eng_prop"},
        {"ro.hardware", "bootloader_prop"},
        {"ro.hardware.egl", "exported_default_prop"},
        {"ro.hardware.gralloc", "vendor_default_prop"},
        {"ro.hardware.vulkan", "exported_default_prop"},
        {"ro.hw.timeout_multiplier", "system_prop"},
        {"ro.minato.gpu.renderer", "default_prop"},
        {"ro.opengles.version", "graphics_config_prop"},
        {"ro.product.board", "build_vendor_prop"},
        {"ro.product.cpu.abi", "build_prop"},
        {"ro.product.cpu.abilist64", "build_prop"},
        {"ro.product.first_api_level", "build_vendor_prop"},
        {"ro.product.model", "build_prop"},
        {"ro.sf.lcd_density", "surfaceflinger_prop"},
        {"ro.soc.model", "soc_prop"},
        {"ro.treble.enabled", "build_prop"},
        {"ro.zygote", "dalvik_config_prop"},
        {"sys.boot_completed", "system_prop"},
        {"sys.use_memfd", "use_memfd_prop"},
    };
    for (const auto &[name, type] : wanted) {
        const std::string context = "u:object_r:" + std::string(type) + ":s0";
        CHECK(context_in(*info, name) == context);
        CHECK(apkrt::properties::context_of(name) == context);
    }
}

TEST(each_context_has_an_area_with_its_properties_alone) {
    // The folder's files: property_info, properties_serial (an area without properties), then one area of 128 KiB per
    // context property_info names, each holding the properties of its context with the values of the one area.
    const auto names = apkrt::properties::files();
    CHECK(names.size() > 2 && names[0] == "property_info" && names[1] == "properties_serial");
    const auto info = apkrt::properties::file("property_info");
    CHECK(info.has_value());
    if (!info || info->size() < 24 || names.size() <= 2) return;
    std::uint32_t contexts = 0, count = 0;
    std::memcpy(&contexts, info->data() + 12, sizeof contexts);
    std::memcpy(&count, info->data() + contexts, sizeof count);
    CHECK(count == names.size() - 2);
    for (std::size_t index = 2; index < names.size(); ++index) {
        std::uint32_t offset = 0;
        std::memcpy(&offset, info->data() + contexts + 4 * index - 4, sizeof offset);
        CHECK(names[index] == std::string_view(info->data() + offset));  // property_info's order, sorted
        CHECK(index == 2 || names[index - 1] < names[index]);
        const auto bytes = apkrt::properties::file(names[index]);
        CHECK(bytes && bytes->size() == area.size() && apkrt::properties::size_of(names[index]) == area.size());
    }
    const auto serial = apkrt::properties::file("properties_serial");
    CHECK(serial && serial->size() == area.size() && load(0 + node_children, *serial) == 0);
    CHECK(serial && serial->compare(8, 8, area, 8, 8) == 0);  // the area's magic and version
    for (const std::string_view name :
         {"dalvik.vm.heapsize", "ro.build.version.sdk", "ro.build.version.known_codenames", "ro.product.board",
          "ro.product.model", "ro.opengles.version", "sys.use_memfd", "minato.install_sources"}) {
        const std::string own(apkrt::properties::context_of(name));
        const auto bytes = apkrt::properties::file(own);
        CHECK(bytes.has_value() && get(name).has_value());
        if (!bytes) continue;
        CHECK(get(name, *bytes) == get(name));
        const auto other = apkrt::properties::file(own == "u:object_r:build_prop:s0" ? "u:object_r:default_prop:s0"
                                                                                     : "u:object_r:build_prop:s0");
        CHECK(other && !get(name, *other));
    }
    // ro.debuggable's context keeps its area, as init makes one for every context, with nothing in it.
    const auto debuggable = apkrt::properties::file("u:object_r:userdebug_or_eng_prop:s0");
    CHECK(debuggable && debuggable->size() == area.size() && load(0 + node_children, *debuggable) == 0);
    CHECK(!apkrt::properties::file("nonsense") && !apkrt::properties::size_of("nonsense"));
}

}  // namespace

int main() {
    return apk::testing::run_all();
}
