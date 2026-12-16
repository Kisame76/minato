// The crash record's allow list (ADR-0032 decision 8): its form, the privacy rule (a library not on the
// list never appears by name), and its matching rule (exact, '_'/'-'/'.' suffix, bare prefix for a few).
#include "crash_report.h"

#include "APKRuntime/guest_interface.h"
#include "bionic_log_formats.h"
#include "check.h"

#include <cstdint>
#include <cstdlib>
#include <format>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <thread>

#include <fcntl.h>
#include <unistd.h>

using apkrt::crash::kept_soname;
using apkrt::crash::keep_libs_list;
using std::string_view;

TEST(the_allow_list_is_sorted_unique_and_holds_basenames_only) {
    const auto libs = keep_libs_list();
    CHECK(!libs.empty());
    for (std::size_t i = 0; i < libs.size(); ++i) {
        CHECK(!libs[i].empty());
        CHECK(libs[i].substr(0, 3) != "lib");        // basename, no "lib" prefix
        CHECK(libs[i].find(".so") == string_view::npos);  // and no ".so"
        if (i > 0) CHECK(libs[i - 1] < libs[i]);     // sorted by byte value, so unique too
    }
}

TEST(listed_libraries_are_kept_by_exact_name_or_a_suffix_delimiter) {
    for (const string_view name : {"libc.so", "libm.so", "libunity.so", "libil2cpp.so", "libGLESv2.so",
                                   "libgodot_android.so", "libSDL2.so", "libart.so", "libapkrt.so",
                                   "libc++_shared.so", "libmonosgen-2.0.so", "ld-android.so", "linker64",
                                   "libminato-vdso.so"}) {  // [vdso]: no "app library N", nor a shift of the rest
        CHECK(kept_soname(name));
    }
}

TEST(the_few_prefix_libraries_are_kept_by_a_bare_prefix) {
    for (const string_view name : {"libpython3.11.so", "libicuuc.so", "libicui18n.so", "libv8android.so",
                                   "libfmodstudio.so", "libgdx-freetype.so", "libcocos2dcpp.so",
                                   "libcrashlytics.so"}) {
        CHECK(kept_soname(name));
    }
}

TEST(an_unlisted_library_is_never_kept_so_its_name_stays_private) {
    // Names that look engine-ish but are not on the list, and plain app names: all masked.
    for (const string_view name : {"libMyGame.so", "libsecretengine.so", "libil2cppextra.so",
                                   "libunityplayer.so", "libsqlite3.so", "libSDL2main.so", "libfoo.so",
                                   "lib.so", "", "libb.so"}) {
        CHECK(!kept_soname(name));
    }
}

namespace {
std::string frame(std::uint64_t address, const apkrt::crash::Module &module) {
    char buffer[128];
    std::size_t at = 0;
    apkrt::crash::format_frame(buffer, sizeof buffer, at, address, module);
    return std::string(buffer, at);
}
}  // namespace

TEST(a_listed_library_frame_shows_its_name_and_offset) {
    CHECK(frame(0x1234, {.found = true, .base = 0x1000, .soname = "libil2cpp.so"}) == "libil2cpp.so+0x234");
    CHECK(frame(0x4008, {.found = true, .base = 0x4000, .soname = "libc.so"}) == "libc.so+0x8");
    CHECK(frame(0x5000, {.found = true, .base = 0x5000, .soname = "libGLESv2.so"}) == "libGLESv2.so+0x0");
}

TEST(an_unlisted_library_frame_is_app_library_n_and_never_shows_the_name) {
    const std::string line = frame(0x20ff, {.found = true, .base = 0x2000, .soname = "libMyGame.so", .app_index = 3});
    CHECK(line == "app library 3+0xff");
    CHECK(line.find("MyGame") == std::string::npos);  // privacy: the name never leaks
}

TEST(an_address_in_no_known_module_is_a_bare_hex_address) {
    CHECK(frame(0xdeadbeef, {.found = false}) == "0xdeadbeef");
}

namespace {
// A synthetic address->module map: 0x1000.. is a listed library, 0x2000.. an app library, else unknown.
apkrt::crash::Module test_resolve(std::uint64_t address, void *) {
    if (address >= 0x1000 && address < 0x2000) return {.found = true, .base = 0x1000, .soname = "libil2cpp.so"};
    if (address >= 0x2000 && address < 0x3000)
        return {.found = true, .base = 0x2000, .soname = "libMyGame.so", .app_index = 2};
    return {.found = false};
}

std::string backtrace(std::uint64_t fp, int limit) {
    char buffer[256];
    std::size_t at = 0;
    apkrt::crash::write_backtrace(buffer, sizeof buffer, at, fp, limit, test_resolve, nullptr);
    return std::string(buffer, at);
}
}  // namespace

TEST(a_backtrace_walks_the_chain_up_and_masks_each_return_address) {
    std::uint64_t frames[6];
    frames[0] = reinterpret_cast<std::uint64_t>(&frames[2]);  // caller frame, strictly upward
    frames[1] = 0x1100;                                       // return address: listed library
    frames[2] = reinterpret_cast<std::uint64_t>(&frames[4]);
    frames[3] = 0x2100;                                       // return address: app library
    frames[4] = 0;                                            // caller 0 -> the record's return address is 0
    frames[5] = 0;
    CHECK(backtrace(reinterpret_cast<std::uint64_t>(&frames[0]), 8) ==
          "#0 libil2cpp.so+0x100\n#1 app library 2+0x100\n");
}

TEST(a_backtrace_from_an_unreadable_frame_pointer_writes_nothing_and_does_not_fault) {
    CHECK(backtrace(0x8, 8).empty());  // 0x8 is aligned and non-zero but unmapped: vm_read_overwrite fails, no crash
}

TEST(a_backtrace_stops_at_a_chain_that_is_not_strictly_upward) {
    std::uint64_t frames[2];
    frames[0] = 0x8;      // caller frame below any real stack address: the chain ends after one frame
    frames[1] = 0x1100;
    CHECK(backtrace(reinterpret_cast<std::uint64_t>(&frames[0]), 8) == "#0 libil2cpp.so+0x100\n");
}

TEST(a_backtrace_honours_the_frame_limit) {
    std::uint64_t frames[8];
    for (int i = 0; i < 3; ++i) {
        frames[2 * i] = reinterpret_cast<std::uint64_t>(&frames[2 * i + 2]);
        frames[2 * i + 1] = 0x1000 + 0x10 * static_cast<std::uint64_t>(i);
    }
    frames[6] = 0;
    frames[7] = 0;
    const std::string two = backtrace(reinterpret_cast<std::uint64_t>(&frames[0]), 2);
    CHECK(two == "#0 libil2cpp.so+0x0\n#1 libil2cpp.so+0x10\n");  // stops at the limit, not at the chain's end
}

TEST(resolve_names_the_object_and_gives_the_guest_vaddr_as_the_offset) {
    using apkrt::crash::LoadedObject;
    const LoadedObject objects[] = {
        {.image_begin = 0x1000, .image_end = 0x2000, .bias = 0x1000, .soname = "libil2cpp.so"},   // listed
        {.image_begin = 0x3000, .image_end = 0x4000, .bias = 0x2800, .soname = "libMyGame.so"},    // app library 1
        {.image_begin = 0x5000, .image_end = 0x6000, .bias = 0x4800, .soname = "libOther.so"},     // app library 2
    };
    // A listed object: its name and the guest vaddr (host - bias).
    const auto il2cpp = apkrt::crash::resolve_in_objects(0x1500, objects);
    char b1[64]; std::size_t a1 = 0;
    apkrt::crash::format_frame(b1, sizeof b1, a1, 0x1500, il2cpp);
    CHECK(std::string(b1, a1) == "libil2cpp.so+0x500");  // 0x1500 - 0x1000
    // Non-listed objects: "app library N" by load order, never the name.
    const auto game = apkrt::crash::resolve_in_objects(0x3500, objects);
    CHECK(game.found && game.app_index == 1);
    char b2[64]; std::size_t a2 = 0;
    apkrt::crash::format_frame(b2, sizeof b2, a2, 0x3500, game);
    CHECK(std::string(b2, a2) == "app library 1+0xd00");  // 0x3500 - 0x2800
    CHECK(apkrt::crash::resolve_in_objects(0x5500, objects).app_index == 2);
    CHECK(!apkrt::crash::resolve_in_objects(0x9999, objects).found);  // in no object
}

TEST(the_vdso_under_its_maps_name_is_kept_so_the_app_libraries_keep_their_numbers) {
    // The exit record names the loaded images by their /proc/self/maps base names (process_exit.cpp), where the
    // vDSO's stand-in is "[vdso]", loaded right after the program.
    using apkrt::crash::LoadedObject;
    const LoadedObject objects[] = {
        {.image_begin = 0x1000, .image_end = 0x2000, .bias = 0x1000, .soname = "app_process64"},
        {.image_begin = 0x3000, .image_end = 0x4000, .bias = 0x3000, .soname = "[vdso]"},
        {.image_begin = 0x5000, .image_end = 0x6000, .bias = 0x5000, .soname = "libMyGame.so"},
    };
    const auto vdso = apkrt::crash::resolve_in_objects(0x3100, objects);
    CHECK(vdso.found && vdso.app_index == 0);
    CHECK(frame(0x3100, vdso) == "[vdso]+0x100");
    CHECK(apkrt::crash::resolve_in_objects(0x5100, objects).app_index == 1);
}

TEST(resolve_registered_matches_resolve_in_objects_but_lock_free) {
    // The signal-frames resolver: the loader appends modules, a signal handler reads them with no lock or allocation.
    apkrt::crash::reset_modules();
    apkrt::crash::register_module(0x1000, 0x2000, 0x1000, "libil2cpp.so");  // listed
    apkrt::crash::register_module(0x3000, 0x4000, 0x2800, "libMyGame.so");   // app library 1
    apkrt::crash::register_module(0x5000, 0x6000, 0x4800, "libOther.so");    // app library 2
    const auto il2cpp = apkrt::crash::resolve_registered(0x1500, nullptr);
    char b1[64]; std::size_t a1 = 0;
    apkrt::crash::format_frame(b1, sizeof b1, a1, 0x1500, il2cpp);
    CHECK(std::string(b1, a1) == "libil2cpp.so+0x500");
    const auto game = apkrt::crash::resolve_registered(0x3500, nullptr);
    CHECK(game.found && game.app_index == 1);
    char b2[64]; std::size_t a2 = 0;
    apkrt::crash::format_frame(b2, sizeof b2, a2, 0x3500, game);
    CHECK(std::string(b2, a2) == "app library 1+0xd00");
    CHECK(apkrt::crash::resolve_registered(0x5500, nullptr).app_index == 2);
    CHECK(!apkrt::crash::resolve_registered(0x9999, nullptr).found);  // in no module
    apkrt::crash::reset_modules();
    CHECK(!apkrt::crash::resolve_registered(0x1500, nullptr).found);  // emptied
}

namespace {
// Captures one write_fault_line() call through a pipe, so the exact bytes it writes can be checked.
std::string fault_line(int signal, int code, std::uint64_t address, std::uint64_t pc) {
    int fds[2];
    if (::pipe(fds) != 0) return "<pipe failed>";
    apkrt::crash::write_fault_line(fds[1], signal, code, address, pc);
    ::close(fds[1]);
    char buffer[512];
    const ssize_t read = ::read(fds[0], buffer, sizeof buffer);
    ::close(fds[0]);
    return read > 0 ? std::string(buffer, static_cast<std::size_t>(read)) : std::string();
}
}  // namespace

TEST(a_fault_line_names_the_signal_the_faulting_library_and_the_fault_address) {
    // The fault diagnostic (ADR-0032 decision 8): when a synchronous fault reaches a guest handler, one line names
    // the signal, the faulting library (masked), the si_code and the fault address. The library comes from the
    // lock-free module registry the loader fills, so it obeys the same privacy mask as the crash record.
    apkrt::crash::reset_modules();
    apkrt::crash::register_module(0x100000, 0x200000, 0x100000, "libil2cpp.so");  // listed engine library
    apkrt::crash::register_module(0x300000, 0x400000, 0x300000, "libMyGame.so");  // app library 1 (masked)
    // A SIGSEGV whose pc is in a listed engine library: named, with the guest vaddr as the offset.
    CHECK(fault_line(11, 1, 0xdead0000, 0x100500) ==
          "E/apkrt: fault SIGSEGV code 1 at libil2cpp.so+0x500, addr 0xdead0000, to the app's handler\n");
    // A pc in an unlisted library never shows the name (privacy): "app library N".
    const std::string masked = fault_line(11, 2, 0x12340000, 0x300040);
    CHECK(masked == "E/apkrt: fault SIGSEGV code 2 at app library 1+0x40, addr 0x12340000, to the app's handler\n");
    CHECK(masked.find("MyGame") == std::string::npos);
    // SIGABRT from abort(): no fault address, a pc in no known module is a bare hex address.
    CHECK(fault_line(6, 0, 0, 0x999) == "E/apkrt: fault SIGABRT code 0 at 0x999, addr 0x0, to the app's handler\n");
    // SIGBUS and a negative si_code (a raised signal, e.g. SI_TKILL) are printed as they are.
    CHECK(fault_line(7, -6, 0, 0x100010) ==
          "E/apkrt: fault SIGBUS code -6 at libil2cpp.so+0x10, addr 0x0, to the app's handler\n");
    apkrt::crash::reset_modules();
}

// MARK: - The fault-back line (how a fault came back from the app's own handler)

namespace {
// Captures one write_fault_back_line() call through a pipe.
std::string back_line(apkrt::crash::FaultBackHow how, std::int64_t value, std::uint32_t syscalls = 2) {
    apkrt::crash::FaultBack back;
    back.number = 3;
    back.signal = 11;
    back.code = 1;
    back.how = how;
    back.value = value;
    back.syscalls = syscalls;
    int fds[2];
    if (::pipe(fds) != 0) return "<pipe failed>";
    apkrt::crash::write_fault_back_line(fds[1], back);
    ::close(fds[1]);
    char buffer[256];
    const ssize_t read = ::read(fds[0], buffer, sizeof buffer);
    ::close(fds[0]);
    return read > 0 ? std::string(buffer, static_cast<std::size_t>(read)) : std::string();
}
}  // namespace

TEST(the_fault_back_line_says_how_a_fault_came_back_from_the_apps_handler_in_numbers_only) {
    using How = apkrt::crash::FaultBackHow;
    const std::string head = "E/apkrt: fault-back 3 sig 11 code 1 ";
    CHECK(back_line(How::returned, 0) == head + "returned pc same syscalls 2\n");
    CHECK(back_line(How::returned, 4) == head + "returned pc +4 syscalls 2\n");
    CHECK(back_line(How::returned, -8) == head + "returned pc -8 syscalls 2\n");
    // A pc a MiB or more away is "far": no line carries an address or a distance that would hint at one.
    CHECK(back_line(How::returned, std::int64_t{1} << 20) == head + "returned pc far syscalls 2\n");
    CHECK(back_line(How::returned, -(std::int64_t{1} << 20)) == head + "returned pc far syscalls 2\n");
    CHECK(back_line(How::returned, std::numeric_limits<std::int64_t>::min()) == head + "returned pc far syscalls 2\n");
    CHECK(back_line(How::left, 0, 0) == head + "left syscalls 0\n");
    CHECK(back_line(How::refault, 100) == head + "refault 100 syscalls 2\n");
    CHECK(back_line(How::faulted_in_handler, 7) == head + "faulted-in-handler sig 7 syscalls 2\n");
    CHECK(back_line(How::exit_thread, 0) == head + "exit-thread 0 syscalls 2\n");
    CHECK(back_line(How::exit, -1) == head + "exit -1 syscalls 2\n");
    CHECK(back_line(How::died_in_handler, 6) == head + "died sig 6 in-handler syscalls 2\n");
    CHECK(back_line(How::died_after_return, 11) == head + "died sig 11 after-return syscalls 2\n");
}

// MARK: - The fault-site line (a real session's guest SIGSEGV or SIGBUS in a converted library)

namespace {

// Captures one write_fault_site_line() call through a pipe.
std::string site_line(const apkrt::crash::FaultSite &site) {
    int fds[2];
    if (::pipe(fds) != 0) return "<pipe failed>";
    apkrt::crash::write_fault_site_line(fds[1], site);
    ::close(fds[1]);
    char buffer[2048];
    const ssize_t read = ::read(fds[0], buffer, sizeof buffer);
    ::close(fds[0]);
    return read > 0 ? std::string(buffer, static_cast<std::size_t>(read)) : std::string();
}

// The line up to its register list (" regs ..."), which the_line_ends_with_every_register_and_sp checks on its own.
std::string before_registers(const std::string &line) { return line.substr(0, line.find(" regs ")); }

// Two converted libraries as the loader registers them: IL2CPP and the app's own (masked) library.
void register_two() {
    apkrt::crash::reset_modules();
    apkrt::crash::register_module(0x100000, 0x200000, 0x100000, "libil2cpp.so");
    apkrt::crash::register_module(0x300000, 0x400000, 0x300000, "libMyGame.so");
}

apkrt::crash::FaultSite site_at(std::uint64_t pc, std::uint64_t lr, std::uint64_t far, std::uint32_t instruction) {
    apkrt::crash::FaultSite site;
    site.signal = 11;
    site.pc = pc;
    site.lr = lr;
    site.far = far;
    for (std::uint64_t &value : site.registers) value = 0x1'2345'6000;  // addresses, none 0, none the far
    site.instruction_read = true;
    site.instruction = instruction;
    site.rewritten_words = 0;
    return site;
}

}  // namespace

TEST(a_zeroed_x18_as_the_base_shows_in_the_fault_site_line) {
    // ldrb w8, [x18, x9] at libil2cpp +0x4df6c with the hardware x18 0 and x9 0x1087b, while the guest's x18 (TSD slot
    // 11) is 0x7000: the line names the role, both offsets, far, the hardware x18 and the guest's with where it came
    // from, the registers that hold 0 and the far, and the form with its base. This is a missed x18 site: the load
    // used the hardware register, which iOS zeroes, where the guest's x18 held a table.
    register_two();
    auto site = site_at(0x14df6c, 0x14de10, 0x1087b, 0x3869'6A48);
    site.registers[18] = 0;
    site.registers[9] = 0x1087b;
    site.guest_x18 = 0x7000;
    CHECK(before_registers(site_line(site)) ==
          "E/apkrt: fault-site SIGSEGV lib IL2CPP pc +0x4df6c lr +0x4de10 far 0x1087b x18 0x0 gx18 0x7000 slot11 zero "
          "x18 far-in x9 rewritten-words 0 form load byte register-offset base x18=0x0 index x9=0x1087b base-is null "
          "base-from none (ring wrapped 0) heap-window - va=0 vahole=0");
    apkrt::crash::reset_modules();
}

TEST(the_fault_site_line_never_names_the_library) {
    // The app's own library is "other", its name never appears; an lr in another library names that one's role.
    register_two();
    auto site = site_at(0x300040, 0x100500, 0x8, 0xF940'0420);  // ldr x0, [x1, #8]
    site.registers[1] = 0;
    site.signal = 7;
    site.rewritten_words = 3;
    const std::string line = site_line(site);
    CHECK(before_registers(line) ==
          "E/apkrt: fault-site SIGBUS lib other pc +0x40 lr IL2CPP +0x500 far 0x8 x18 0x123456000 gx18 0x0 slot11 zero "
          "x1 far-in - rewritten-words 3 form load double unsigned-offset base x1=0x0 imm 0x8 base-is null base-from "
          "none (ring wrapped 0) heap-window - va=0 vahole=0");
    CHECK(line.find("MyGame") == std::string::npos);
    apkrt::crash::reset_modules();
}

TEST(the_fault_site_line_says_when_it_cannot_read_or_decode_and_skips_a_pc_in_no_library) {
    register_two();
    auto unreadable = site_at(0x100010, 0, 0x10, 0);
    unreadable.instruction_read = false;
    unreadable.rewritten_words = -1;
    CHECK(site_line(unreadable).find("lr 0x0 far 0x10 x18 0x123456000 gx18 0x0 slot11 zero - far-in - rewritten-words "
                                     "unknown form unreadable base-is - base-from - heap-window - va=0 vahole=0 "
                                     "regs ") != std::string::npos);
    const auto branch = site_at(0x100010, 0, 0x10, 0xD63F'0100);  // blr x8: no load or store
    CHECK(before_registers(site_line(branch))
              .ends_with(" form none base-is - base-from - heap-window - va=0 vahole=0"));
    CHECK(site_line(site_at(0x9999, 0, 0, 0x3869'6A48)).empty());  // pc in no registered library: nothing
    apkrt::crash::reset_modules();
}

TEST(the_guest_x18_of_a_renamed_function_says_rename) {
    // In a (c)-renamed function's range the guest's x18 lives in the rename register, as setup_frame reads it: the line
    // says so, so a reader does not take slot 11's stale value for it.
    register_two();
    auto site = site_at(0x100040, 0, 0x8, 0xF940'0420);  // ldr x0, [x1, #8]
    site.guest_x18 = 0xabc0;
    site.guest_x18_renamed = true;
    CHECK(site_line(site).find(" x18 0x123456000 gx18 0xabc0 rename zero ") != std::string::npos);
    apkrt::crash::reset_modules();
}

TEST(the_form_gives_the_base_and_index_values_the_offset_and_the_address_space) {
    // ldr x0, [x20, #0x878] faulting at 0x10878, as an app's start did: x20's value and the decoded offset tell a NULL
    // object reached through a split offset (x20 = 0x10000) from a link-time address the loader never biased. A
    // register offset gives the index's value and, where it is not a plain 64-bit index, its extend and shift; sp as
    // the base gives sp's value. va= and vahole= (MiB, as on the mem line) close the line: the address space at the
    // fault.
    register_two();
    auto object = site_at(0x300040, 0, 0x10878, 0xF944'3E80);  // ldr x0, [x20, #0x878]
    object.registers[20] = 0x10000;
    object.virtual_size = std::uint64_t{3} << 30;
    object.largest_hole = std::uint64_t{512} << 20;
    CHECK(before_registers(site_line(object))
              .ends_with(" form load double unsigned-offset base x20=0x10000 imm 0x878 base-is none base-from none "
                         "(ring wrapped 0) heap-window - va=3072 vahole=512"));
    auto indexed = site_at(0x100020, 0, 0x1087b, 0x3869'6A48);  // ldrb w8, [x18, x9]
    indexed.registers[18] = 0;
    indexed.registers[9] = 0x1087b;
    CHECK(before_registers(site_line(indexed))
              .ends_with(" form load byte register-offset base x18=0x0 index x9=0x1087b base-is null base-from none "
                         "(ring wrapped 0) heap-window - va=0 vahole=0"));
    auto scaled = site_at(0x100020, 0, 0x10, 0xF869'DA80);  // ldr x0, [x20, w9, sxtw #3]
    scaled.registers[9] = 0xffff'fffe;
    CHECK(site_line(scaled).find(" base x20=0x123456000 index x9=0xfffffffe sxtw 3 base-is ") != std::string::npos);
    auto below = site_at(0x100020, 0, 0xff8, 0xF85F'8040);  // ldur x0, [x2, #-8]
    CHECK(site_line(below).find(" unscaled base x2=0x123456000 imm -0x8 base-is ") != std::string::npos);
    auto stack = site_at(0x100020, 0, 0x8, 0xF940'07E0);  // ldr x0, [sp, #8]
    stack.sp = 0x16f000;
    CHECK(site_line(stack).find(" unsigned-offset base sp=0x16f000 imm 0x8 base-is ") != std::string::npos);
    apkrt::crash::reset_modules();
}

TEST(the_line_ends_with_every_register_and_sp) {
    // x0..x30 and sp, values only, so a reader can follow where the base's value came from (the register it was loaded
    // through, a caller's argument); still one write.
    register_two();
    auto site = site_at(0x300040, 0, 0x8, 0xF940'0420);  // ldr x0, [x1, #8]
    for (std::uint64_t number = 0; number < 31; ++number) site.registers[number] = 0x7000'0000'0000 + number * 0x10;
    site.sp = 0x16f'e000;
    std::string want = " regs";
    for (std::uint64_t number = 0; number < 31; ++number) {
        want += std::format(" x{}=0x{:x}", number, 0x7000'0000'0000 + number * 0x10);
    }
    want += " sp=0x16fe000 sp-stack none\n";  // no stack known: the_line_names_the_stack_sp_is_on
    const std::string line = site_line(site);
    CHECK(line.ends_with(want));
    CHECK(line.find('\n') == line.size() - 1);  // one line, one write
    apkrt::crash::reset_modules();
}

TEST(the_base_value_is_classified_against_the_small_numbers_minato_hands_out) {
    // The value the faulting access read through, against what Minato gives a guest as a small number where Android
    // gives an address: an ART heap reference (on Android the object's address below 4 GiB, here its offset from the
    // heap window's base, ADR-0033), a thread or process ID, an open file descriptor, and a JNI reference by ART's kind
    // bits. Every class that matches, "none" for none, "null" for 0; "heap-window" names the window's base.
    register_two();
    auto site = site_at(0x300040, 0, 0x10ab8, 0xF942'0680);  // ldr x0, [x20, #0x408]
    site.heap_window_base = 0x2'0000'0000;
    site.heap_window_size = 0x1'0000'0000;
    site.pid = 66000;
    site.last_tid = 67300;
    const auto base_is = [&](std::uint64_t value) {
        site.registers[20] = value;
        const std::string line = before_registers(site_line(site));
        const auto at = line.find(" base-is ");
        return at == std::string::npos ? line : line.substr(at + 9, line.find(' ', at + 9) - at - 9);
    };
    CHECK(base_is(0x106b0) == "heap-ref,tid");  // an object's offset in the window, and among the tids handed out
    CHECK(base_is(0x7'0000'0010) == "none");    // above the window's 4 GiB: an address, no small number
    CHECK(base_is(0x106b4) == "tid");           // not aligned as an object is
    CHECK(base_is(66000) == "heap-ref,pid");
    CHECK(base_is(0) == "null");
    CHECK(base_is(0x2a6) == "jni-global");
    CHECK(base_is(0x2a7) == "jni-weak");
    CHECK(base_is(0x7f00'1234'5679) == "jni-local");
    int fds[2];
    CHECK(::pipe(fds) == 0);
    const int open_fd = ::fcntl(fds[1], F_DUPFD, 200);  // a number whose low bits are no JNI kind
    CHECK(open_fd >= 200 && (open_fd & 3) == 0);
    site.pid = 0;
    site.last_tid = 0;
    site.heap_window_base = 0;
    site.heap_window_size = 0;
    CHECK(base_is(static_cast<std::uint64_t>(open_fd)) == "fd");
    CHECK(before_registers(site_line(site)).ends_with(" heap-window - va=0 vahole=0"));
    site.heap_window_base = 0x2'0000'0000;
    site.heap_window_size = 0x1'0000'0000;
    CHECK(before_registers(site_line(site)).ends_with(" heap-window 0x200000000 va=0 vahole=0"));
    ::close(open_fd);
    ::close(fds[0]);
    ::close(fds[1]);
    apkrt::crash::reset_modules();
}

TEST(the_base_value_names_the_function_of_ours_that_returned_it) {
    // A value one of our functions handed the guest (a syscall's return) that the faulting access read through:
    // base-from names the function, how many recorded returns came after it and whether this thread got it. Only values
    // from 0x1000 up to 4 GiB are kept (no descriptor, no error, no address), in a ring of the last 4096, whose wraps
    // the line counts: "none" from a ring that wrapped may have lost the value. A size a syscall tells in its struct
    // (fstat's st_size) is kept as that syscall's "st_size".
    register_two();
    apkrt::crash::reset_returns();
    auto site = site_at(0x300040, 0, 0x10878, 0xF942'0680);  // ldr x0, [x20, #0x408]
    site.registers[20] = 0x10470;
    const auto base_from = [&] {
        const std::string line = before_registers(site_line(site));
        const auto at = line.find(" base-from ");
        return at == std::string::npos ? line : line.substr(at + 11, line.find(" heap-window ") - at - 11);
    };
    CHECK(base_from() == "none (ring wrapped 0)");
    apkrt::crash::note_return(62, 0x10470);  // lseek's new offset
    apkrt::crash::note_return(63, 0x2000);   // a later read's count
    CHECK(base_from() == "syscall 62 age 1 thread same (ring wrapped 0)");
    std::thread([] { apkrt::crash::note_return(56, 0x10470); }).join();
    CHECK(base_from() == "syscall 56 age 0 thread other (ring wrapped 0)");  // the newest of the two
    apkrt::crash::note_return(64, 7);                        // a descriptor-sized value: not kept
    apkrt::crash::note_return(222, 0x7f00'0000'0000);        // an address: not kept
    apkrt::crash::note_return(57, static_cast<std::uint64_t>(-9));  // an error: not kept
    CHECK(base_from() == "syscall 56 age 0 thread other (ring wrapped 0)");
    apkrt::crash::note_return(80 | apkrt::crash::return_st_size, 0x10470);  // fstat's st_size, not its return
    CHECK(base_from() == "syscall 80 st_size age 0 thread same (ring wrapped 0)");
    for (std::size_t count = 0; count < apkrt::crash::return_ring_size; ++count) apkrt::crash::note_return(63, 0x2000);
    CHECK(base_from() == "none (ring wrapped 1)");  // pushed out of the ring, which says it wrapped
    apkrt::crash::reset_returns();
    apkrt::crash::reset_modules();
}

TEST(the_heap_window_is_read_through_the_variables_the_loader_found) {
    // dl.cpp finds ART's gHeapWindowBase and gHeapWindowSize when the library that defines them loads and hands their
    // addresses over; the fault path reads them with no lock. Before that, or without ART: 0 and 0.
    std::uint64_t base = 0, size = 0;
    apkrt::crash::heap_window(base, size);
    CHECK(base == 0 && size == 0);
    static std::uint64_t art_base = 0x3'0000'0000, art_size = 0x8000'0000;
    apkrt::crash::note_heap_window(&art_base, &art_size);
    apkrt::crash::heap_window(base, size);
    CHECK(base == 0x3'0000'0000 && size == 0x8000'0000);
    apkrt::crash::note_heap_window(nullptr, nullptr);
}

TEST(the_line_names_the_stack_sp_is_on_and_the_bytes_it_had_left) {
    // After sp: which stack it is on and the bytes from the stack's guard up to sp, of the stack's usable size, so a
    // fault near the end of a stack shows as one. The main stack is program.cpp's mapping above its guard; a thread's
    // is bionic's pthread attr of the thread, whose stack_base is the mapping's start, its guard_size bytes the guard.
    // A negative count is sp inside the guard; "sp-stack none" when sp is on neither.
    register_two();
    auto site = site_at(0x300040, 0, 0x8, 0xF940'0420);  // ldr x0, [x1, #8]
    site.sp = 0x1'1000'09c0;
    site.main_stack_low = 0x1'1000'0000;
    site.main_stack_high = 0x1'1080'0000;
    site.main_stack_guard = 0x4000;
    CHECK(site_line(site).ends_with(" sp=0x1100009c0 sp-main 2496/8388608\n"));
    site.sp = 0x1'1000'0000 - 0x10;
    CHECK(site_line(site).ends_with(" sp-main -16/8388608\n"));
    site.main_stack_low = site.main_stack_high = site.main_stack_guard = 0;
    site.thread_stack_base = 0x1'1000'0000 - 0x4000;
    site.thread_stack_size = 0x10'0000 + 0x4000;
    site.thread_stack_guard = 0x4000;
    CHECK(site_line(site).ends_with(" sp-thread -16/1048576\n"));
    site.sp = 0x1'1000'09c0;
    CHECK(site_line(site).ends_with(" sp=0x1100009c0 sp-thread 2496/1048576\n"));
    site.sp = 0x1'1010'0000;  // the thread's static TLS, past its stack
    CHECK(site_line(site).ends_with(" sp=0x110100000 sp-stack none\n"));
    apkrt::crash::reset_modules();
}

TEST(the_stacks_come_from_the_noted_main_stack_and_the_threads_bionic_attr) {
    // program.cpp notes the main stack once at start; the fault path reads it with no lock. Before that: 0, 0, 0.
    std::uint64_t low = 1, high = 1, guard = 1;
    apkrt::crash::main_stack(low, high, guard);
    CHECK(low == 0 && high == 0 && guard == 0);
    apkrt::crash::note_main_stack(0x1'1000'0000, 0x1'1080'0000, 0x4000);
    apkrt::crash::main_stack(low, high, guard);
    CHECK(low == 0x1'1000'0000 && high == 0x1'1080'0000 && guard == 0x4000);
    apkrt::crash::note_main_stack(0, 0, 0);
    // A guest thread's: its thread pointer's slot 1 (bionic's TLS_SLOT_THREAD_ID) points at its pthread_internal_t:
    // next, prev, tid, the cached pid's word, then pthread_attr_t's flags (and padding), stack_base, stack_size and
    // guard_size.
    alignas(16) std::uint64_t thread[8] = {0, 0, 0x2a, 0, 0x7000'0000'0000, 0x10'4000, 0x4000, 0};
    alignas(16) std::uint64_t slots[4] = {0, reinterpret_cast<std::uint64_t>(thread), 0, 0};
    std::uint64_t base = 0, size = 0, thread_guard = 0;
    CHECK(apkrt::crash::guest_thread_stack(reinterpret_cast<std::uint64_t>(slots), base, size, thread_guard));
    CHECK(base == 0x7000'0000'0000 && size == 0x10'4000 && thread_guard == 0x4000);
    // No thread pointer, a thread whose attr has no stack (bionic's main thread), a slot 1 of 0 or one that points at
    // nothing mapped: none, and no fault.
    CHECK(!apkrt::crash::guest_thread_stack(0, base, size, thread_guard));
    CHECK(base == 0 && size == 0 && thread_guard == 0);
    thread[4] = 0;
    CHECK(!apkrt::crash::guest_thread_stack(reinterpret_cast<std::uint64_t>(slots), base, size, thread_guard));
    slots[1] = 0;
    CHECK(!apkrt::crash::guest_thread_stack(reinterpret_cast<std::uint64_t>(slots), base, size, thread_guard));
    slots[1] = 0x10;  // page zero
    CHECK(!apkrt::crash::guest_thread_stack(reinterpret_cast<std::uint64_t>(slots), base, size, thread_guard));
    CHECK(base == 0 && size == 0 && thread_guard == 0);
}

TEST(library_roles_follow_minatos_own_classification) {
    CHECK(std::string(apkrt::crash::library_role("libil2cpp.so")) == "IL2CPP");
    CHECK(std::string(apkrt::crash::library_role("libunity.so")) == "engine");
    CHECK(std::string(apkrt::crash::library_role("libmain.so")) == "engine");
    CHECK(std::string(apkrt::crash::library_role("libmonosgen-2.0.so")) == "engine");
    CHECK(std::string(apkrt::crash::library_role("libc.so")) == "other");     // Android's own: listed, not an engine
    CHECK(std::string(apkrt::crash::library_role("libMyGame.so")) == "other");
    CHECK(std::string(apkrt::crash::library_role("libil2cppx.so")) == "other");  // not il2cpp by a bare prefix
}

TEST(pairs_and_negative_offsets_decode_in_the_form) {
    register_two();
    auto pair = site_at(0x100020, 0, 0x10, 0xA941'0640);  // ldp x0, x1, [x18, #16]
    CHECK(before_registers(site_line(pair))
              .ends_with(" form load pair-double pair-offset base x18=0x123456000 imm 0x10 base-is none base-from none "
                         "(ring wrapped 0) heap-window - va=0 vahole=0"));
    auto unscaled = site_at(0x100020, 0, 0xff8, 0xF85F'8040);  // ldur x0, [x2, #-8]
    CHECK(before_registers(site_line(unscaled))
              .ends_with(" form load double unscaled base x2=0x123456000 imm -0x8 base-is none base-from none "
                         "(ring wrapped 0) heap-window - va=0 vahole=0"));
    auto stack = site_at(0x100020, 0, 0x8, 0xF940'07E0);  // ldr x0, [sp, #8]
    CHECK(before_registers(site_line(stack))
              .ends_with(" form load double unsigned-offset base sp=0x0 imm 0x8 base-is null base-from none "
                         "(ring wrapped 0) heap-window - va=0 vahole=0"));
    apkrt::crash::reset_modules();
}

// MARK: - The abort-site line (a real session's guest death by SIGABRT)

namespace {

// Captures one write_abort_site_line() call through a pipe.
std::string abort_line(const apkrt::crash::AbortSite &site) {
    int fds[2];
    if (::pipe(fds) != 0) return "<pipe failed>";
    apkrt::crash::write_abort_site_line(fds[1], site);
    ::close(fds[1]);
    char buffer[2048];
    const ssize_t read = ::read(fds[0], buffer, sizeof buffer);
    ::close(fds[0]);
    return read > 0 ? std::string(buffer, static_cast<std::size_t>(read)) : std::string();
}

// bionic's magic_abort_msg_t with `text`, as android_set_abort_message lays it out in its mapping.
struct AbortMessage {
    std::uint64_t magic1 = 0xb18e40886ac388f0ULL;
    std::uint64_t magic2 = 0xc6dfba755a1de0b5ULL;
    std::uint64_t size = 0;
    char text[400] = {};
    explicit AbortMessage(std::string_view message) {
        message.copy(text, sizeof text - 1);
        size = 24 + message.size() + 1;
    }
};

}  // namespace

TEST(an_abort_site_line_names_pc_frames_the_abort_message_and_the_last_output) {
    apkrt::crash::reset_modules();
    apkrt::crash::reset_abort_message();
    apkrt::crash::register_module(0x1000, 0x2000, 0x1000, "libc.so");
    apkrt::crash::register_module(0x3000, 0x4000, 0x2800, "libMyGame.so");  // app library 1
    std::uint64_t frames[4];
    frames[0] = reinterpret_cast<std::uint64_t>(&frames[2]);
    frames[1] = 0x3100;  // abort's caller: the app's library
    frames[2] = 0;
    frames[3] = 0;
    apkrt::crash::AbortSite site;
    site.pc = 0x1040;
    site.fp = reinterpret_cast<std::uint64_t>(&frames[0]);
    // Neither a message nor output: "-" for both.
    CHECK(abort_line(site) == "E/apkrt: abort-site pc libc.so+0x40 frames #0 app library 1+0x900 message - output -\n");
    // Both, quoted and masked: a path as <path>, '"' as '\'', any other byte outside printable ASCII as '?'.
    static AbortMessage message("terminating: \"state\" broken at /data/user/0/a.b/files/x\x01 (tid=1)");
    apkrt::crash::note_abort_message(reinterpret_cast<std::uint64_t>(&message));
    static AbortMessage second("a later message");
    apkrt::crash::note_abort_message(reinterpret_cast<std::uint64_t>(&second));  // the first one stands
    const std::string output = "giving up in /sdcard/Android/data/a.b/log.txt";
    site.output = output.data();
    site.output_length = output.size();
    const std::string line = abort_line(site);
    CHECK(line == "E/apkrt: abort-site pc libc.so+0x40 frames #0 app library 1+0x900 message \"terminating: "
                  "'state' broken at <path> (tid=1)\" output \"giving up in <path>\"\n");
    CHECK(line.find("MyGame") == std::string::npos && line.find("a.b") == std::string::npos);
    apkrt::crash::reset_modules();
    apkrt::crash::reset_abort_message();
}

TEST(an_abort_message_without_its_magic_or_past_160_bytes_is_cut_or_left_out) {
    apkrt::crash::reset_modules();
    apkrt::crash::reset_abort_message();
    apkrt::crash::AbortSite site;
    site.pc = 0x999;  // in no module: a bare address; fp 0: no frames
    static AbortMessage broken("no magic");
    broken.magic2 = 0;
    apkrt::crash::note_abort_message(reinterpret_cast<std::uint64_t>(&broken));
    CHECK(abort_line(site) == "E/apkrt: abort-site pc 0x999 frames - message - output -\n");
    apkrt::crash::reset_abort_message();
    static AbortMessage long_one(std::string(300, 'm'));
    apkrt::crash::note_abort_message(reinterpret_cast<std::uint64_t>(&long_one));
    CHECK(abort_line(site) == "E/apkrt: abort-site pc 0x999 frames - message \"" + std::string(160, 'm') +
                                  "\" output -\n");
    apkrt::crash::reset_abort_message();
}

// MARK: - The fault-history line (what led up to the fault)

namespace {

using apkrt::crash::FileClass;

// Captures one write_fault_history_line() call through a pipe.
std::string history_line(const apkrt::crash::FaultHistory &fault) {
    int fds[2];
    if (::pipe(fds) != 0) return "<pipe failed>";
    apkrt::crash::write_fault_history_line(fds[1], fault);
    ::close(fds[1]);
    std::string line;
    char buffer[4096];
    for (ssize_t read; (read = ::read(fds[0], buffer, sizeof buffer)) > 0;) {
        line.append(buffer, static_cast<std::size_t>(read));
    }
    ::close(fds[0]);
    return line;
}

// The number the history shows for known_paths' entry `path` (index + 1), 0 when the list lacks it.
std::uint8_t known_number(string_view path) {
    const auto list = apkrt::crash::known_paths();
    for (std::size_t index = 0; index < list.size(); ++index) {
        if (list[index].path == path) return static_cast<std::uint8_t>(index + 1);
    }
    return 0;
}

apkrt::crash::PathClass class_of(FileClass file, std::uint16_t module = 0) {
    apkrt::crash::PathClass result;
    result.file = file;
    result.module = module;
    return result;
}

}  // namespace

TEST(a_path_is_classed_by_where_it_leads_never_by_its_name) {
    register_two();
    using apkrt::crash::classify_path;
    const auto maps = classify_path("/proc/self/maps");
    CHECK(maps.file == FileClass::proc && std::string(maps.entry) == "self/maps");
    CHECK(std::string(classify_path("/proc/4242/task/4243/stat").entry) == "N/task/N/stat");
    CHECK(std::string(classify_path("/proc/self/map_files/7000-8000").entry) == "self/map_files/N-N");
    CHECK(std::string(classify_path("/proc/self/Status").entry) == "self/?tatus");
    CHECK(std::string(classify_path("/proc/self/task/4243/comm/and/more").entry) == "self/task/N/comm/a");  // 18 bytes
    CHECK(classify_path("/proc").file == FileClass::proc && classify_path("/proc").entry[0] == '\0');
    CHECK(classify_path("/procfs/x").file == FileClass::other);
    CHECK(classify_path("/sys/devices/system/cpu/online").file == FileClass::sys);
    CHECK(classify_path("/dev/__properties__").file == FileClass::dev);
    CHECK(classify_path("/dev").file == FileClass::dev);
    // A loaded library's file by its last component, wherever it lies, and the module it is.
    const auto own = classify_path("/data/app/~~a/com.example-b/lib/arm64/libMyGame.so");
    CHECK(own.file == FileClass::lib && own.module == 2);
    const auto relative = classify_path("libil2cpp.so");
    CHECK(relative.file == FileClass::lib && relative.module == 1);
    CHECK(classify_path("/system/lib64/libc.so").file == FileClass::other);  // a library that is not loaded
    CHECK(classify_path("/data/app/~~a/com.example-b/base.apk").file == FileClass::apk);
    CHECK(classify_path("split_config.arm64_v8a.apk").file == FileClass::apk);
    CHECK(classify_path("/data/app/~~a/com.example-b/oat/arm64/base.odex").file == FileClass::code);
    for (const char *data : {"/data/data/com.example/files/x", "/data/user/0/com.example",
                             "/data/user_de/0/com.example", "/storage/emulated/0/Android/data/com.example",
                             "/sdcard/Download/x"}) {
        CHECK(classify_path(data).file == FileClass::data);
    }
    CHECK(classify_path("/data/local/tmp/x").file == FileClass::other);
    CHECK(classify_path("files/x").file == FileClass::relative);
    CHECK(classify_path("").file == FileClass::none);
    apkrt::crash::reset_modules();
}

TEST(the_history_line_lists_the_last_calls_with_their_classes_and_what_the_process_did_with_the_files) {
    // The app's own library (masked, "other") faults after it read /proc/self/maps, looked for a /dev file, opened,
    // read and mapped its own file and opened an APK: the line names its role, what its converter rewrote, the two
    // files' counts and the calls oldest first, a call on IL2CPP's file as "lib-IL2CPP", never a name.
    register_two();
    apkrt::crash::reset_file_use();
    using apkrt::crash::classify_path;
    using apkrt::crash::record_syscall;
    apkrt::crash::SyscallHistory history;
    record_syscall(history, 56, 3, classify_path("/proc/self/maps"));
    record_syscall(history, 63, 64, class_of(FileClass::proc));
    record_syscall(history, 56, -2, classify_path("/dev/fault-site-none"));
    record_syscall(history, 56, 5, classify_path("/data/app/~~a/com.example-b/lib/arm64/libMyGame.so"));
    record_syscall(history, 222, 0x70'0000'0000, class_of(FileClass::lib, 2));
    record_syscall(history, 79, 0, classify_path("/data/app/~~a/com.example-b/lib/arm64/libil2cpp.so"));
    record_syscall(history, 56, 6, classify_path("/data/app/~~a/com.example-b/base.apk"));
    record_syscall(history, 173, 4242, {});
    apkrt::crash::note_file_use(FileClass::lib, 2, apkrt::crash::FileUse::open);
    apkrt::crash::note_file_use(FileClass::lib, 2, apkrt::crash::FileUse::read, 64);
    apkrt::crash::note_file_use(FileClass::lib, 2, apkrt::crash::FileUse::map);
    apkrt::crash::note_file_use(FileClass::lib, 1, apkrt::crash::FileUse::open);  // IL2CPP's: not the faulting one
    apkrt::crash::note_file_use(FileClass::apk, 0, apkrt::crash::FileUse::open);
    apkrt::crash::note_file_use(FileClass::other, 0, apkrt::crash::FileUse::open);  // counted nowhere
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x300040;
    fault.sites_known = true;
    fault.x18_islands = 2;
    fault.thread_pointer_reads = 1;
    fault.syscalls = 3;
    fault.branch_words = 7;
    fault.history = &history;
    fault.upto = history.count;
    const std::string line = history_line(fault);
    CHECK(line == "E/apkrt: fault-history lib other sites x18 2 tp 1/0 svc 3 hooks 0 branch-words 7 lib-file open 1 "
                  "read 1/64 map 1 apk open 1 read 0/0 map 0 recent 8/8: 56@proc/self/maps=3 63@proc=64 56@dev=e2 "
                  "56@lib-fault/app/shown-none=5 222@lib-fault=0x7000000000 79@lib-IL2CPP/app/shown-none=0 56@apk=6 "
                  "173=4242\n");
    CHECK(line.find("MyGame") == std::string::npos);
    // Without the container's counts or its runs, and without a history.
    fault.sites_known = false;
    fault.history = nullptr;
    CHECK(history_line(fault) == "E/apkrt: fault-history lib other sites - lib-file open 1 read 1/64 map 1 apk open 1 "
                                 "read 0/0 map 0 recent -\n");
    fault.sites_known = true;
    fault.branch_words = -1;
    CHECK(history_line(fault).find(" hooks 0 branch-words unknown lib-file ") != std::string::npos);
    fault.pc = 0x9999;  // in no registered library: nothing
    CHECK(history_line(fault).empty());
    apkrt::crash::reset_file_use();
    CHECK(apkrt::crash::file_use(FileClass::lib, 2).opens == 0 && apkrt::crash::file_use(FileClass::apk, 0).opens == 0);
    apkrt::crash::reset_modules();
}

TEST(the_history_shows_its_newest_255_slots_before_the_fault_and_counts_the_calls_after_it) {
    register_two();
    apkrt::crash::reset_file_use();
    apkrt::crash::SyscallHistory history;
    // 300 reads, each with another result: a slot each.
    for (std::int64_t result = 0; result < 300; ++result) apkrt::crash::record_syscall(history, 63, result, {});
    CHECK(history.count == 300 && history.slots == 300);
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x100040;
    fault.history = &history;
    const auto recent = [&](std::uint64_t upto) {
        fault.upto = upto;
        const std::string line = history_line(fault);
        const auto at = line.find(" recent ");
        return at == std::string::npos ? line : line.substr(at + 1);
    };
    // The newest 255 slots: the 256th may be the one the thread is writing anew.
    std::string newest = "recent 255/300:";
    for (int result = 45; result < 300; ++result) newest += std::format(" 63={}", result);
    CHECK(recent(300) == newest + "\n");
    // A held fault: the handler made 10 calls before the death; the ring still holds 245 of the calls before it.
    std::string held = "recent 245/290 after 10:";
    for (int result = 45; result < 290; ++result) held += std::format(" 63={}", result);
    CHECK(recent(290) == held + "\n");
    // 250 calls after it have overwritten all but the 5 newest before it.
    CHECK(recent(50) == "recent 5/50 after 250: 63=45 63=46 63=47 63=48 63=49\n");
    CHECK(recent(40) == "recent 0/40 after 260:\n");
    CHECK(recent(500) == newest + "\n");  // a count past the history's is the history's
    apkrt::crash::SyscallHistory few;
    apkrt::crash::record_syscall(few, 63, -4095, {});
    apkrt::crash::record_syscall(few, 63, -4096, {});
    apkrt::crash::record_syscall(few, 63, 65535, {});
    apkrt::crash::record_syscall(few, 63, 65536, {});
    fault.history = &few;
    CHECK(recent(4) == "recent 4/4: 63=e4095 63=0xfffffffffffff000 63=65535 63=0x10000\n");
    apkrt::crash::reset_modules();
}

TEST(the_runtimes_own_syscalls_never_push_the_threads_calls_out_of_its_history) {
    register_two();
    apkrt::crash::reset_file_use();
    apkrt::crash::SyscallHistory history;
    apkrt::crash::record_syscall(history, 56, 3, {});
    apkrt::crash::record_syscall(history, 63, 64, {});
    // An engine's thread resolving its functions: 100 dlsym calls (the loader's 4097) and a window post (4121).
    for (int index = 0; index < 100; ++index) apkrt::crash::record_syscall(history, 4097, 0x10abb09d8, {});
    apkrt::crash::record_syscall(history, 4121, 0, {});
    apkrt::crash::record_syscall(history, 4095, 0, {});  // below 4096 still Linux's range: kept
    apkrt::crash::record_syscall(history, 57, 0, {});
    CHECK(history.count == 4);
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x100040;
    fault.history = &history;
    fault.upto = history.count;
    const std::string line = history_line(fault);
    CHECK(line.ends_with(" recent 4/4: 56=3 63=64 4095=0 57=0\n"));
    CHECK(line.find("0x10abb09d8") == std::string::npos);
    apkrt::crash::reset_modules();
}

TEST(a_run_of_the_same_call_takes_one_slot_with_its_count) {
    // An engine's thread spinning on clock_gettime, then reading 256 bytes twice from /dev/urandom: the spin takes one
    // slot, so the ring's slots reach back past the spin to the calls before it.
    register_two();
    apkrt::crash::reset_file_use();
    using apkrt::crash::classify_path;
    using apkrt::crash::record_syscall;
    apkrt::crash::SyscallHistory history;
    for (int index = 0; index < 20; ++index) record_syscall(history, 113, 0, {});
    const auto urandom = classify_path("/dev/urandom");
    record_syscall(history, 56, 19, urandom);
    record_syscall(history, 63, 256, urandom);
    record_syscall(history, 63, 256, urandom);
    record_syscall(history, 63, 255, urandom);  // another result: a slot of its own
    record_syscall(history, 113, 0, {});
    record_syscall(history, 113, 0, {});
    CHECK(history.count == 26 && history.slots == 5);
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x100040;
    fault.history = &history;
    fault.upto = history.count;
    CHECK(history_line(fault).ends_with(
        " recent 26/26: 113=0*20 56@dev/k1=19 63@dev/k1=256*2 63@dev/k1=255 113=0*2\n"));
    // A held fault: the calls after it are left out, also those of a slot the fault falls in.
    fault.upto = 24;
    CHECK(history_line(fault).ends_with(
        " recent 24/24 after 2: 113=0*20 56@dev/k1=19 63@dev/k1=256*2 63@dev/k1=255\n"));
    fault.upto = 10;
    CHECK(history_line(fault).ends_with(" recent 10/10 after 16: 113=0*10\n"));
    // A call with a detail of its own (a memory read, a write to stderr) never joins the slot before it.
    apkrt::crash::SyscallHistory reads;
    record_syscall(reads, 270, 0, {});
    record_syscall(reads, 270, 0, {});
    CHECK(reads.count == 2 && reads.slots == 2);
    apkrt::crash::reset_modules();
}

TEST(a_path_of_androids_own_shows_its_known_number_never_its_text) {
    using apkrt::crash::classify_path;
    const auto list = apkrt::crash::known_paths();
    CHECK(!list.empty() && list.size() <= 255);
    CHECK(list[0].path == "/dev/urandom" && !list[0].prefix);  // the device lines' numbers stay as they were
    for (std::size_t index = 0; index < list.size(); ++index) {
        CHECK(list[index].path.starts_with("/") && !list[index].path.ends_with("/"));
        for (std::size_t other = 0; other < index; ++other) CHECK(list[other].path != list[index].path);
    }
    const auto number = [](string_view path) {
        const std::uint8_t found = known_number(path);
        CHECK(found != 0);
        return found;
    };
    CHECK(classify_path("/dev/urandom").known == 1);
    CHECK(classify_path("/dev//urandom").known == 1);
    CHECK(classify_path("/dev/zero").known == number("/dev/zero"));
    CHECK(classify_path("/dev/fault-site-none").known == 0);
    // A property area by its AOSP context; another context by the folder.
    CHECK(classify_path("/dev/__properties__/u:object_r:build_prop:s0").known ==
          number("/dev/__properties__/u:object_r:build_prop:s0"));
    CHECK(classify_path("/dev/__properties__/u:object_r:other_prop:s0").known == number("/dev/__properties__"));
    // /sys's CPU files: an exact file over the folder, "*" for a CPU's folder.
    CHECK(classify_path("/sys/devices/system/cpu/possible").known == number("/sys/devices/system/cpu/possible"));
    CHECK(classify_path("/sys/devices/system/cpu/cpu3/cpufreq/cpuinfo_max_freq").known ==
          number("/sys/devices/system/cpu/*/cpufreq"));
    CHECK(classify_path("/sys/devices/system/cpu/cpu3").known == number("/sys/devices/system/cpu"));
    // An app's folders by their form: the package's folder is "*", never part of the list.
    CHECK(classify_path("/data/user/0/com.example/files/x.dat").known == number("/data/user/0/*/files"));
    CHECK(classify_path("/data/data/com.example").known == number("/data/data/*"));
    CHECK(classify_path("/storage/emulated/0/Android/obb/com.example/main.1.com.example.obb").known ==
          number("/storage/emulated/0/Android/obb/*"));
    CHECK(classify_path("/data/app/~~a/com.example-b/oat/arm64/base.odex").known == number("/data/app/*/*/oat"));
    CHECK(classify_path("/system/fonts/Roboto-Regular.ttf").known == number("/system/fonts"));
    CHECK(classify_path("/apex/com.android.tzdata/etc/tz/tzdata").known == number("/apex/com.android.tzdata"));
    CHECK(classify_path("/opt/x").known == 0);
    for (const auto &entry : list) CHECK(entry.path.find("example") == string_view::npos);
    // Classes that name the file otherwise carry none: /proc's entry, a library, an APK, a relative path.
    CHECK(classify_path("/proc/cpuinfo").known == 0);
    CHECK(classify_path("/data/app/~~a/com.example-b/base.apk").known == 0);
    CHECK(classify_path("files/x").known == 0);
    // In the line: the number, never the path's text.
    register_two();
    apkrt::crash::reset_file_use();
    apkrt::crash::SyscallHistory history;
    apkrt::crash::record_syscall(history, 56, 3, classify_path("/data/user/0/com.example/files/x.dat"));
    apkrt::crash::record_syscall(history, 56, -2, classify_path("/dev/urandom"));
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x100040;
    fault.history = &history;
    fault.upto = history.count;
    const std::string line = history_line(fault);
    CHECK(line.ends_with(std::format(" recent 2/2: 56@data/k{}=3 56@dev/k1=e2\n", number("/data/user/0/*/files"))));
    for (const string_view text : {"example", "urandom", "files", "x.dat"}) CHECK(line.find(text) == std::string::npos);
    apkrt::crash::reset_modules();
}

TEST(a_history_too_long_for_the_line_keeps_its_newest_slots_and_ends_the_line) {
    register_two();
    apkrt::crash::reset_file_use();
    const auto library = apkrt::crash::classify_path("/data/app/~~a/com.example-b/lib/arm64/libil2cpp.so");
    apkrt::crash::SyscallHistory history;
    for (std::int64_t index = 0; index < 256; ++index) {
        apkrt::crash::record_syscall(history, 56, 0x70'0000'0000 + index, library);  // ~42 bytes a slot
    }
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x100040;
    fault.history = &history;
    fault.upto = history.count;
    const std::string line = history_line(fault);
    CHECK(line.size() <= 8192 && line.ends_with("=0x70000000ff\n"));
    std::size_t shown = 0;
    for (std::size_t at = line.find(" 56@"); at != std::string::npos; at = line.find(" 56@", at + 1)) ++shown;
    CHECK(shown > 128 && shown < 256);
    CHECK(line.find(std::format(" recent {}/256:", shown)) != std::string::npos);
    CHECK(line.find(std::format("=0x{:x} ", 0x70'0000'0000 + (256 - shown))) != std::string::npos);  // the oldest shown
    CHECK(line.find(std::format("=0x{:x} ", 0x70'0000'0000 + (255 - shown))) == std::string::npos);  // one older: out
    apkrt::crash::reset_modules();
}

// MARK: - What a call adds to its class: a library path's form, a memory read's target, stderr's bionic format

namespace {

// The number of bionic_log_formats.h's entry with `format` (the test's own lookup, by text).
std::uint16_t format_numbered(string_view format) {
    std::uint16_t number = 0;
    for (const auto &entry : apkrt::crash::bionic_log_formats) {
        ++number;
        if (format == entry.format) return number;
    }
    return 0;
}

struct Iovec {
    const void *base;
    std::size_t length;
};

}  // namespace

TEST(a_library_path_shows_its_form_and_whether_it_is_the_name_the_guest_sees) {
    register_two();
    using apkrt::crash::classify_path;
    using apkrt::crash::LibraryForm;
    const std::string shown = "/data/app/~~a/com.example-b/lib/arm64/libMyGame.so";
    // Before dl.cpp names the module: the form only.
    const auto early = classify_path(shown);
    CHECK(early.file == FileClass::lib && early.module == 2 && early.form == LibraryForm::app);
    CHECK(early.shown_form == LibraryForm::none && !early.shown);
    apkrt::crash::name_module(0x300000, shown);
    const auto same = classify_path(shown);
    CHECK(same.form == LibraryForm::app && same.shown_form == LibraryForm::app && same.shown);
    const auto bare = classify_path("libMyGame.so");
    CHECK(bare.module == 2 && bare.form == LibraryForm::bare && bare.shown_form == LibraryForm::app && !bare.shown);
    CHECK(classify_path("/data/app/~~a/com.example-b/base.apk!/lib/arm64-v8a/libMyGame.so").form == LibraryForm::apk);
    CHECK(classify_path("/data/app/~~a/com.example-b/lib/arm/libMyGame.so").form == LibraryForm::other);
    CHECK(classify_path("/system/lib64/libMyGame.so").form == LibraryForm::system);
    CHECK(classify_path("/vendor/lib64/libMyGame.so").form == LibraryForm::system);
    CHECK(classify_path("/apex/com.android.runtime/lib64/bionic/libMyGame.so").form == LibraryForm::apex);
    CHECK(classify_path("/data/data/com.example/files/libMyGame.so").form == LibraryForm::other);
    CHECK(classify_path("./libMyGame.so").form == LibraryForm::other);
    // A path one byte off is not the name; a module that is not named stays "none".
    CHECK(!classify_path(shown + "x").shown);
    CHECK(classify_path("/system/lib64/libil2cpp.so").shown_form == LibraryForm::none);
    // Naming another bias names nothing.
    apkrt::crash::name_module(0x999000, "/system/lib64/libil2cpp.so");
    CHECK(classify_path("/system/lib64/libil2cpp.so").shown_form == LibraryForm::none);
    // Registering anew forgets the name.
    register_two();
    CHECK(classify_path(shown).shown_form == LibraryForm::none);
    // Non-library classes carry no form.
    CHECK(classify_path("/proc/self/maps").form == LibraryForm::none);
    apkrt::crash::reset_modules();
}

TEST(a_memory_read_target_is_a_module_with_its_vaddr_a_stack_other_mapped_memory_or_nothing) {
    register_two();
    using apkrt::crash::classify_address;
    using apkrt::crash::MemoryClass;
    const auto in_module = classify_address(0x300040, 0);
    CHECK(in_module.kind == MemoryClass::lib && in_module.module == 2 && in_module.offset == 0x40);
    // An address far above any mapping (2^49).
    CHECK(classify_address(0x2'2483'5fa1'e650, 0).kind == MemoryClass::unmapped);
    void *heap = std::malloc(64);
    CHECK(classify_address(reinterpret_cast<std::uint64_t>(heap), 0).kind == MemoryClass::mapped);
    std::free(heap);
    char stack[256];
    const auto low = reinterpret_cast<std::uint64_t>(stack);
    apkrt::crash::note_main_stack(low + 64, low + 192, 64);  // the guard counts
    CHECK(classify_address(low, 0).kind == MemoryClass::stack);
    CHECK(classify_address(low + 191, 0).kind == MemoryClass::stack);
    CHECK(classify_address(low + 192, 0).kind == MemoryClass::mapped);
    apkrt::crash::note_main_stack(0, 0, 0);
    apkrt::crash::reset_modules();
}

TEST(a_stderr_write_is_named_by_its_bionic_format_and_tag_never_by_its_text) {
    using apkrt::crash::classify_stderr_write;
    using apkrt::crash::StderrShape;
    const auto writev = [](std::initializer_list<string_view> pieces) {
        static Iovec vectors[8];
        std::size_t count = 0;
        for (const string_view piece : pieces) vectors[count++] = {piece.data(), piece.size()};
        return classify_stderr_write(true, reinterpret_cast<std::uint64_t>(vectors), count);
    };
    const std::uint16_t access = format_numbered("Access denied finding property \"%s\"");
    const std::uint16_t fortify = format_numbered("FORTIFY: %s: prevented %zu-byte %s %zu-byte buffer");
    CHECK(access != 0 && fortify != 0);
    // async_safe_format_log when logd does not connect: {tag, ": ", msg, "\n"}.
    const auto log = writev({"libc", ": ", "Access denied finding property \"ro.vendor.secret\"", "\n"});
    CHECK(log.shape == StderrShape::log && log.format == access);
    CHECK(log.tag != 0 && string_view(apkrt::crash::bionic_log_formats[log.tag - 1].tag) == "libc");
    // async_safe_fatal: {msg, "\n"} first, then the log write with tag "libc".
    const auto fatal = writev({"FORTIFY: memcpy: prevented 8-byte write into 4-byte buffer", "\n"});
    CHECK(fatal.shape == StderrShape::fatal && fatal.format == fortify);
    CHECK(writev({"libc", ": ", "FORTIFY: memcpy: prevented 8-byte write into 4-byte buffer", "\n"}).format == fortify);
    // An app's own tag and text: shape and nothing else; a format that is only a conversion never matches.
    const auto own = writev({"MyGame", ": ", "level 3 loaded", "\n"});
    CHECK(own.shape == StderrShape::log && own.tag == 0 && own.format == 0);
    // syslog's tag when the app named none is the program's name (getprogname()): marked as that, whole or after its
    // last '/', and asked for only when no bionic tag fits.
    static int asked = 0;
    const auto program = +[] {
        ++asked;
        return std::string("/system/bin/app_process64");
    };
    Iovec named[4] = {{"app_process64", 13}, {": ", 2}, {"a line", 6}, {"\n", 1}};
    CHECK(classify_stderr_write(true, reinterpret_cast<std::uint64_t>(named), 4, program).tag ==
          apkrt::crash::tag_program);
    named[0] = {"/system/bin/app_process64", 25};
    CHECK(classify_stderr_write(true, reinterpret_cast<std::uint64_t>(named), 4, program).tag ==
          apkrt::crash::tag_program);
    named[0] = {"bin/app_process64", 17};
    CHECK(classify_stderr_write(true, reinterpret_cast<std::uint64_t>(named), 4, program).tag == 0);
    asked = 0;
    named[0] = {"libc", 4};
    CHECK(classify_stderr_write(true, reinterpret_cast<std::uint64_t>(named), 4, program).tag != 0 && asked == 0);
    // A bionic text one byte off at its end, another shape, a plain write: no format.
    CHECK(writev({"libc", ": ", "Access denied finding property \"x\"!", "\n"}).format == 0);
    CHECK(writev({"libc", ": ", "Access denied finding property \"x\"", "\r\n"}).shape == StderrShape::raw);
    CHECK(writev({"libc", ";", "Access denied finding property \"x\"", "\n"}).shape == StderrShape::raw);
    CHECK(writev({"a", "b", "\n"}).shape == StderrShape::raw);
    const char text[] = "hello\n";
    CHECK(classify_stderr_write(false, reinterpret_cast<std::uint64_t>(text), 6).shape == StderrShape::raw);
    CHECK(classify_stderr_write(true, 0x8, 4).shape == StderrShape::raw);  // vectors not mapped: no fault
    // A conversion may stand for nothing.
    CHECK(apkrt::crash::bionic_format_of(StderrShape::log, "libc", "Access denied finding property \"\"") == access);
}

TEST(libsigchains_the_linkers_and_fdtracks_log_writes_are_named_as_libcs) {
    // ART's signal chain, bionic's linker and its fd tracker log through async_safe as libc does, each with its own
    // tag: an app process has libsigchain, and it may have the others.
    const auto named = [](string_view tag, string_view message, string_view format) {
        apkrt::crash::note_log_packet(tag, message);
        const auto packet = apkrt::crash::take_log_packet();
        return packet.tag != 0 && string_view(apkrt::crash::bionic_log_formats[packet.tag - 1].tag) == tag &&
               packet.format != 0 && packet.format == format_numbered(format);
    };
    CHECK(named("libsigchain", "Setting SIGSEGV to SIG_DFL", "Setting SIGSEGV to SIG_DFL"));
    CHECK(named("libsigchain", "reverting to SIG_DFL handler for signal 11, ucontext 0x7fc0001000",
                "reverting to SIG_DFL handler for signal %d, ucontext %p"));
    CHECK(named("linker", "Warning: \"libx.so\" unused DT entry: DT_FOO (type 0x70000001 arg 0x0) (ignoring)",
                "Warning: \"%s\" unused DT entry: %s (type %p arg %p) (ignoring)"));
    CHECK(named("fdtrack", "fd 7: (unowned)", "fd %d: (unowned)"));
}

TEST(a_packet_to_logds_socket_is_named_as_bionics_stderr_write) {
    using apkrt::crash::StderrShape;
    using apkrt::crash::take_log_packet;
    CHECK(take_log_packet().shape == StderrShape::none);
    // What async_safe_format_log sends logd where it writes {tag, ": ", msg, "\n"} to fd 2 without the socket.
    apkrt::crash::note_log_packet("libc", "Access denied finding property \"ro.vendor.secret\"");
    const auto packet = take_log_packet();
    const std::uint16_t access = format_numbered("Access denied finding property \"%s\"");
    CHECK(packet.shape == StderrShape::log && packet.format == access && access != 0);
    CHECK(packet.tag != 0 && string_view(apkrt::crash::bionic_log_formats[packet.tag - 1].tag) == "libc");
    CHECK(take_log_packet().shape == StderrShape::none);  // taken once
    apkrt::crash::note_log_packet("MyGame", "level 3 loaded");
    const auto own = take_log_packet();
    CHECK(own.shape == StderrShape::log && own.tag == 0 && own.format == 0);
    apkrt::crash::note_log_packet("io.example", "a line", +[] { return std::string("io.example"); });
    CHECK(take_log_packet().tag == apkrt::crash::tag_program);
}

TEST(the_history_line_shows_where_the_latest_dl_iterate_phdr_was) {
    // An app's module walk that faults in its dl_iterate_phdr callback: the line counts the walk's calls and names the
    // object the callback was at as a frame names it, the faulting library marked.
    register_two();
    apkrt::crash::reset_file_use();
    apkrt_object objects[3] = {};
    objects[0].phdr = reinterpret_cast<const void *>(0x100040);  // libil2cpp.so, kept by name
    objects[1].phdr = reinterpret_cast<const void *>(0x300040);  // libMyGame.so, the faulting library
    objects[2].phdr = reinterpret_cast<const void *>(0x900040);  // in no registered module
    apkrt_loader loader{};
    loader.objects = objects;
    loader.object_count = 3;
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x300040;
    CHECK(history_line(fault).find("phdr-walk") == std::string::npos);  // without ld-android.so
    apkrt::crash::note_loader(&loader);
    CHECK(history_line(fault).find(" sites - phdr-walk 0 lib-file ") != std::string::npos);
    const auto walk = [&](std::uint32_t at, std::uint32_t state) {
        loader.walk_calls = 2;
        loader.walk_count = 3;
        loader.walk_at = at;
        loader.walk_state = state;
        const std::string line = history_line(fault);
        const auto begin = line.find(" phdr-walk "), end = line.find(" lib-file ");
        return begin == std::string::npos || end == std::string::npos ? std::string()
                                                                       : line.substr(begin + 1, end - begin - 1);
    };
    CHECK(walk(2, APKRT_WALK_IN_CALLBACK) == "phdr-walk 2 in 2/3 app library 1 fault");
    CHECK(walk(1, APKRT_WALK_STOPPED) == "phdr-walk 2 stopped 1/3 libil2cpp.so");
    CHECK(walk(3, APKRT_WALK_ALL) == "phdr-walk 2 all 3/3 -");
    CHECK(walk(0, APKRT_WALK_IN_CALLBACK) == "phdr-walk 2 in 0/3");
    CHECK(history_line(fault).find("MyGame") == std::string::npos);
    apkrt::crash::note_loader(nullptr);
}

TEST(a_fault_with_the_apps_own_handler_keeps_the_calls_before_it_and_what_the_process_had_done_then) {
    // The app's library faults after 10 calls of its own, one walk of the loaded modules and one APK opened. ART's
    // libsigchain or an engine's crash reporter takes the fault and makes 40 calls: its unwinder reads the faulting
    // library's file and an APK, walks the modules, it writes the frames to stderr, re-arms SIG_DFL and returns, and
    // the load faults again. The ring of 64 keeps the 10 calls that led up to the fault, the line counts the handler's
    // and shows the walk and the files as they were when the fault went to it.
    register_two();
    apkrt::crash::reset_file_use();
    apkrt_object objects[2] = {};
    objects[0].phdr = reinterpret_cast<const void *>(0x100040);  // libil2cpp.so
    objects[1].phdr = reinterpret_cast<const void *>(0x300040);  // libMyGame.so, the faulting library
    apkrt_loader loader{};
    loader.objects = objects;
    loader.object_count = 2;
    loader.walk_calls = 1;
    loader.walk_count = 2;
    loader.walk_at = 2;
    loader.walk_state = APKRT_WALK_ALL;
    apkrt::crash::note_loader(&loader);
    using apkrt::crash::record_syscall;
    apkrt::crash::SyscallHistory history;
    for (std::int64_t index = 0; index < 10; ++index) record_syscall(history, 63, index, {});
    apkrt::crash::note_file_use(FileClass::apk, 0, apkrt::crash::FileUse::open);
    // The hand-over (signals.cpp hand_fault), the handler's work, its return to the faulting load (settle_handed).
    history.hand_over = apkrt::crash::hand_over_state(0x300040, history.count);
    history.in_handler = true;
    apkrt::crash::note_file_use(FileClass::lib, 2, apkrt::crash::FileUse::open);
    apkrt::crash::note_file_use(FileClass::apk, 0, apkrt::crash::FileUse::open);
    loader.walk_calls = 2;
    loader.walk_at = 1;
    loader.walk_state = APKRT_WALK_IN_CALLBACK;
    for (std::int64_t index = 0; index < 40; ++index) record_syscall(history, 66, 100 + index, {});
    history.in_handler = false;
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x300040;
    fault.history = &history;
    fault.upto = history.count;
    std::string before = " recent 10/10 handler 40:";
    for (int index = 0; index < 10; ++index) before += std::format(" 63={}", index);
    const std::string line = history_line(fault);
    CHECK(line.ends_with(before + "\n"));
    CHECK(line.find(" phdr-walk 1 all 2/2 app library 1 fault lib-file open 0 read 0/0 map 0 apk open 1 read 0/0 "
                    "map 0 recent ") != std::string::npos);
    // A later fault after a call of the thread's own: what it shows is no longer the handler's fault.
    record_syscall(history, 57, 0, {});
    fault.upto = history.count;
    std::string later = " recent 11/11:";
    for (int index = 0; index < 10; ++index) later += std::format(" 63={}", index);
    const std::string next = history_line(fault);
    CHECK(next.ends_with(later + " 57=0\n"));
    CHECK(next.find(" phdr-walk 2 in 1/2 libil2cpp.so lib-file open 1 read 0/0 map 0 apk open 2 ")
          != std::string::npos);
    apkrt::crash::note_loader(nullptr);
    apkrt::crash::reset_file_use();
    apkrt::crash::reset_modules();
}

TEST(the_history_line_shows_a_paths_form_a_memory_reads_target_and_a_stderr_writes_format) {
    register_two();
    apkrt::crash::reset_file_use();
    apkrt::crash::name_module(0x300000, "/data/app/~~a/com.example-b/lib/arm64/libMyGame.so");
    using apkrt::crash::CallDetail;
    using apkrt::crash::classify_path;
    using apkrt::crash::MemoryClass;
    using apkrt::crash::record_syscall;
    using apkrt::crash::StderrShape;
    apkrt::crash::SyscallHistory history;
    record_syscall(history, 56, -2, classify_path("libMyGame.so"));
    record_syscall(history, 48, 0, classify_path("/data/app/~~a/com.example-b/lib/arm64/libMyGame.so"));
    CallDetail header{.remote_self = true, .remote_ranges = 1, .target = {MemoryClass::lib, 2, 0x40}};
    record_syscall(history, 270, 56, {}, header);
    CallDetail others{.remote_self = true, .remote_ranges = 3, .target = {MemoryClass::lib, 1, 0x1000}};
    record_syscall(history, 270, 12, {}, others);
    record_syscall(history, 270, 4, {}, {.remote_self = true, .remote_ranges = 1, .target = {MemoryClass::unmapped}});
    record_syscall(history, 270, -3, {}, {.remote_self = false, .remote_ranges = 1});
    record_syscall(history, 270, -22, {}, {.remote_self = true});
    const std::uint16_t access = format_numbered("Access denied finding property \"%s\"");
    record_syscall(history, 66, 92, {}, {.stderr_write = {StderrShape::log, 1, access}});
    record_syscall(history, 66, 40, {}, {.stderr_write = {StderrShape::log, 0, 0}});
    record_syscall(history, 66, 41, {}, {.stderr_write = {StderrShape::log, apkrt::crash::tag_program, 0}});
    record_syscall(history, 66, 60, {}, {.stderr_write = {StderrShape::fatal, 0, 7}});
    record_syscall(history, 64, 6, {}, {.stderr_write = {StderrShape::raw}});
    apkrt::crash::FaultHistory fault;
    fault.pc = 0x300040;
    fault.history = &history;
    fault.upto = history.count;
    const std::string line = history_line(fault);
    const std::string libc_tag = apkrt::crash::bionic_log_formats[0].tag != nullptr
                                     ? apkrt::crash::bionic_log_formats[0].tag : "tag?";
    CHECK(line.ends_with(std::format(
        " recent 12/12: 56@lib-fault/bare/shown-app=e2 48@lib-fault/app/shown=0 270@vm-self/lib-fault+0x40=56 "
        "270@vm-self/lib-IL2CPP+0x1000/x3=12 270@vm-self/unmapped=4 270@vm-other=e3 270@vm-self/-=e22 "
        "66@stderr/log/{}/f{}=92 66@stderr/log/tag?/f?=40 66@stderr/log/proc/f?=41 66@stderr/fatal/f7=60 "
        "64@stderr/raw=6\n", libc_tag, access)));
    CHECK(line.find("MyGame") == std::string::npos);
    apkrt::crash::reset_modules();
}

int main() { return apk::testing::run_all(); }
