// Checks the path table of the guest's file system (ARCHITECTURE.md 4.5): Android paths, their
// normal form, and which host path a guest path is.
#include "vfs.h"

#include "check.h"
#include "dl.h"
#include "sys_cpu.h"

#include <fcntl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using apkrt::vfs::absolute;
using apkrt::vfs::guest_path;
using apkrt::vfs::host_path;
using apkrt::vfs::normalize;

// A fresh empty host directory for the live-mount tests; the test removes it.
std::string temp_dir() {
    char path[] = "/tmp/vfs_live_XXXXXX";
    const char *made = ::mkdtemp(path);
    return made != nullptr ? std::string(made) : std::string();
}

TEST(normalize_resolves_dots_and_repeated_slashes) {
    CHECK(normalize("/") == "/");
    CHECK(normalize("//") == "/");
    CHECK(normalize("/data//local/./tmp/") == "/data/local/tmp");
    CHECK(normalize("/data/local/../app") == "/data/app");
    CHECK(normalize("/data/..") == "/");
    CHECK(normalize("/..") == "/");  // Linux: ".." of the root is the root
    CHECK(normalize("/../data/../../x") == "/x");
    CHECK(normalize("/a/b/c/../../d") == "/a/d");
    CHECK(normalize("/...") == "/...");  // three dots are a name
    CHECK(normalize("/.hidden/..x") == "/.hidden/..x");
}

TEST(absolute_resolves_relative_paths_against_a_base) {
    CHECK(absolute("file", "/data/local/tmp") == "/data/local/tmp/file");
    CHECK(absolute("./a/../b", "/data") == "/data/b");
    CHECK(absolute("..", "/data/local") == "/data");
    CHECK(absolute("/etc/hosts", "/data") == "/etc/hosts");
    CHECK(absolute("", "/data") == "/data");
    CHECK(absolute("x", "/") == "/x");
}

TEST(a_mount_covers_its_path_and_everything_below) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data/local/tmp", "/host/tmp");
    CHECK(host_path("/data/local/tmp") == "/host/tmp");
    CHECK(host_path("/data/local/tmp/a/b") == "/host/tmp/a/b");
    CHECK(!host_path("/data/local/tmpfile"));  // only at a path component boundary
    CHECK(!host_path("/data/local"));
    CHECK(!host_path("/"));
    CHECK(!host_path("/system/lib64/libc.so"));
}

TEST(a_mount_folder_below_hands_back_an_fd_that_outlives_the_mount) {
    apkrt::vfs::reset();
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    // A directory mount strictly below /storage/emulated/0, so a_mount_folder_below(the parent) finds it.
    apkrt::vfs::mount("/storage/emulated/0/Android/data/test", dir);
    const auto below = apkrt::vfs::a_mount_folder_below("/storage/emulated/0");
    CHECK(below.has_value());
    struct statfs expected;
    CHECK(::fstatfs(*below, &expected) == 0);
    // A reset() closes the mount's own folder fd (close_folder), as an unmount's replace does. The descriptor the
    // caller holds must still name the same file system -- a dup, not a closed or reused fd (the race it guards
    // against: a concurrent unmount closes the fd, its number is reused, and fstatfs then answers for another file
    // system).
    apkrt::vfs::reset();
    const int filler = ::open("/dev/null", O_RDONLY);  // likely reuses the just-closed fd number
    struct statfs got;
    CHECK(::fstatfs(*below, &got) == 0);
    CHECK(got.f_fsid.val[0] == expected.f_fsid.val[0] && got.f_fsid.val[1] == expected.f_fsid.val[1]);
    if (filler >= 0) ::close(filler);
    ::close(*below);  // the caller owns the dup now
    ::rmdir(dir.c_str());
}

TEST(the_longest_mount_wins) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data", "/host/data");
    apkrt::vfs::mount("/data/local/tmp", "/host/tmp");
    CHECK(host_path("/data/app") == "/host/data/app");
    CHECK(host_path("/data/local") == "/host/data/local");
    CHECK(host_path("/data/local/tmp/x") == "/host/tmp/x");
}

TEST(a_later_mount_of_the_same_path_replaces_the_earlier) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/dev/random", "/dev/random");
    apkrt::vfs::mount("/dev/random", "/dev/urandom");
    CHECK(host_path("/dev/random") == "/dev/urandom");
}

TEST(a_mount_of_the_root_covers_every_path) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/", "/host/root");
    CHECK(host_path("/") == "/host/root");
    CHECK(host_path("/etc/hosts") == "/host/root/etc/hosts");
}

TEST(host_paths_map_back_to_guest_paths) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data", "/host/data");
    apkrt::vfs::mount("/data/local/tmp", "/host/tmp");
    CHECK(guest_path("/host/tmp") == "/data/local/tmp");
    CHECK(guest_path("/host/tmp/a/b") == "/data/local/tmp/a/b");
    CHECK(guest_path("/host/data/app") == "/data/app");
    CHECK(!guest_path("/host/tmpfile"));
    CHECK(!guest_path("/Users"));
}

TEST(a_paths_mount_point_is_the_deepest_mounted_folder_over_it) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data", "/host/data");
    apkrt::vfs::mount("/data/user/0/io.example", "/host/app-data");
    apkrt::vfs::mount("/data/app/~~a/io.example-b/base.apk", "/dev/null");  // a mounted file, a device here
    // The mount lies at /data/data/io.example, where the link /data/user/0 leads (mount follows it).
    CHECK(apkrt::vfs::mount_point("/data/data/io.example/files/a") == "/data/data/io.example");
    CHECK(apkrt::vfs::mount_point("/data/data/io.example") == "/data/data/io.example");
    CHECK(apkrt::vfs::mount_point("/data/user/0") == "/data");
    // A mounted file lies in the mount of its folder, as a file in a mounted folder does on Linux.
    CHECK(apkrt::vfs::mount_point("/data/app/~~a/io.example-b/base.apk") == "/data");
    CHECK(!apkrt::vfs::mount_point("/system/lib64"));
    CHECK(!apkrt::vfs::mount_point("/dev/null"));  // only the device itself is mounted there
}

// ADR-0052: a host call starts at its mounted folder, which the table holds open; a mounted file is its host path from
// the table, with nothing below it, as iOS's sandbox lets an app open /dev/urandom but not read /dev; a mount whose
// host folder is not there locates nothing.
TEST(a_path_is_located_below_its_mounts_host_folder) {
    apkrt::vfs::reset();
    char pattern[] = "/tmp/apkrt-vfs-XXXXXX";
    const std::string host = ::mkdtemp(pattern);
    CHECK(::mkdir((host + "/data").c_str(), 0755) == 0);
    CHECK(::close(::open((host + "/base.apk").c_str(), O_CREAT | O_WRONLY, 0644)) == 0);
    apkrt::vfs::mount("/data", host + "/data");
    apkrt::vfs::mount("/data/app/~~a/io.example-b/base.apk", host + "/base.apk");
    apkrt::vfs::mount("/missing", host + "/missing");
    const auto inside = apkrt::vfs::locate("/data/user/0/io.example/files");
    CHECK(inside && inside->path == "user/0/io.example/files");
    char folder[PATH_MAX];
    CHECK(inside && ::fcntl(inside->folder, F_GETPATH, folder) == 0 && std::string(folder).ends_with("/data"));
    const auto root = apkrt::vfs::locate("/data");
    CHECK(root && root->path == "." && root->folder == inside->folder);
    const auto file = apkrt::vfs::locate("/data/app/~~a/io.example-b/base.apk");
    CHECK(file && file->folder == AT_FDCWD && file->path == host + "/base.apk" && !file->below_a_file);
    const auto below = apkrt::vfs::locate("/data/app/~~a/io.example-b/base.apk/classes.dex");
    CHECK(below && below->below_a_file);
    CHECK(!apkrt::vfs::locate("/missing/x"));
    CHECK(!apkrt::vfs::locate("/system"));
    apkrt::vfs::reset();
    static_cast<void>(std::system(("rm -rf '" + host + "'").c_str()));
}

TEST(androids_links_lead_where_android_s_do) {
    // An app's mount namespace on Android 15: /data/user/0 -> /data/data (app data isolation, Zygote.cpp), and
    // /sdcard -> /storage/self/primary -> /storage/emulated/0. A link is followed where the walk meets it, so ".."
    // after it goes up from its target, as Linux's.
    apkrt::vfs::reset();
    CHECK(absolute("/data/user/0/io.example/files", "/") == "/data/data/io.example/files");
    CHECK(absolute("/sdcard/Android/data/io.example", "/") == "/storage/emulated/0/Android/data/io.example");
    CHECK(absolute("/storage/self/primary", "/") == "/storage/emulated/0");
    CHECK(absolute("/data/user/0/../x", "/") == "/data/x");
    CHECK(absolute("0/io.example", "/data/user") == "/data/data/io.example");
    CHECK(absolute("/data/user/0", "/", false) == "/data/user/0");  // the link itself, for readlink and lstat
    CHECK(absolute("/sdcard/x", "/", false) == "/storage/emulated/0/x");
    CHECK(absolute("/data/user", "/") == "/data/user");
    // A trailing "/" or "." makes the link a folder on the way, which the walk follows (LOOKUP_FOLLOW).
    CHECK(absolute("/sdcard/", "/", false) == "/storage/emulated/0");
    CHECK(absolute("/sdcard/.", "/", false) == "/storage/emulated/0");
    CHECK(absolute("/data/user/0//", "/", false) == "/data/data");
    CHECK(absolute("/data/user/0/..", "/", false) == "/data");
    CHECK(apkrt::vfs::link_target("/data/user/0") == "/data/data");
    CHECK(apkrt::vfs::link_target("/sdcard") == "/storage/self/primary");
    CHECK(apkrt::vfs::link_target("/storage/self/primary") == "/storage/emulated/0");
    // Conscrypt's CA certificates (ADR-0046 decision 4): on Android 15 a folder of the same files, here a link.
    CHECK(apkrt::vfs::link_target("/system/etc/security/cacerts") == "/apex/com.android.conscrypt/cacerts");
    CHECK(absolute("/system/etc/security/cacerts/6187b673.0", "/") == "/apex/com.android.conscrypt/cacerts/6187b673.0");
    CHECK(!apkrt::vfs::link_target("/system/etc/security"));
    CHECK(!apkrt::vfs::link_target("/data/data"));
    CHECK(!apkrt::vfs::link_target("/data/user/0/io.example"));
    // Bionic's libraries live in the runtime APEX, with links to them in /system/lib64.
    for (const char *library : {"libc.so", "libm.so", "libdl.so"}) {
        const std::string link = std::string("/system/lib64/") + library;
        const std::string target = std::string("/apex/com.android.runtime/lib64/bionic/") + library;
        CHECK(apkrt::vfs::link_target(link) == target);
        CHECK(absolute(link, "/") == target);
        CHECK(absolute(link, "/", false) == link);
    }
    CHECK(!apkrt::vfs::link_target("/system/lib64/liblog.so"));
}

// The missing-library hook's calls, and the host file it mounts at each (vfs.h set_missing_library_hook).
std::vector<std::string> offered;
std::string offered_file;

void mount_offered(std::string_view guest) {
    offered.emplace_back(guest);
    if (!offered_file.empty()) apkrt::vfs::mount(guest, offered_file);
}

TEST(a_missing_library_is_offered_to_the_hook_before_the_lookup) {
    // dl's hook mounts the ELF file of a library's container where the guest looks for the library's file; the
    // lookup then finds the mounted file, and the next lookup finds it without asking again.
    apkrt::vfs::reset();
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    const std::string system = dir + "/system", lib64 = dir + "/system/lib64";
    CHECK(::mkdir(system.c_str(), 0755) == 0 && ::mkdir(lib64.c_str(), 0755) == 0);
    offered_file = dir + "/libfoo-file";
    for (const auto &file : {offered_file, lib64 + "/libthere.so"}) {
        const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        CHECK(fd >= 0);
        if (fd >= 0) ::close(fd);
    }
    offered.clear();
    apkrt::vfs::mount("/system", system);
    apkrt::vfs::set_missing_library_hook(&mount_offered);
    CHECK(host_path("/system/lib64/libfoo.so") == offered_file);
    CHECK(offered == std::vector<std::string>{"/system/lib64/libfoo.so"});
    CHECK(host_path("/system/lib64/libfoo.so") == offered_file);
    const auto location = apkrt::vfs::locate("/system/lib64/libfoo.so");
    CHECK(location && location->folder == AT_FDCWD && location->path == offered_file);  // a mounted file
    CHECK(offered.size() == 1);
    // A library file that is there, and a file that is no library, are not offered.
    CHECK(host_path("/system/lib64/libthere.so") == lib64 + "/libthere.so");
    CHECK(apkrt::vfs::locate("/system/lib64/libthere.so").has_value());
    CHECK(host_path("/system/lib64/libfoo.txt") == lib64 + "/libfoo.txt");
    CHECK(offered.size() == 1);
    // A library under no mount is offered too (the runtime APEX's, where /apex is not mounted), and stays missing when
    // the hook mounts nothing.
    offered_file.clear();
    CHECK(!host_path("/apex/com.android.runtime/lib64/bionic/libc.so"));
    CHECK(!apkrt::vfs::locate("/apex/com.android.runtime/lib64/bionic/libc.so"));
    CHECK(offered.size() == 3 && offered.back() == "/apex/com.android.runtime/lib64/bionic/libc.so");
    // Without the hook nothing is offered.
    apkrt::vfs::set_missing_library_hook(nullptr);
    CHECK(host_path("/system/lib64/libbar.so") == lib64 + "/libbar.so");
    CHECK(offered.size() == 3);
    apkrt::vfs::reset();
    ::unlink((dir + "/libfoo-file").c_str());
    ::unlink((lib64 + "/libthere.so").c_str());
    ::rmdir(lib64.c_str());
    ::rmdir(system.c_str());
    ::rmdir(dir.c_str());
}

TEST(androids_empty_folders_are_there_where_no_host_folder_is) {
    // java.library.path's folders, /system/lib64 and /system_ext/lib64: below a mount whose host folder has no entry
    // there, nothing lies at or below them but deeper mounts, as below a mount whose host path is not there, and they
    // count as folders (is_implied_directory), /system_ext with them. A host folder that is there wins.
    apkrt::vfs::reset();
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    const std::string system = dir + "/system", lib64 = dir + "/system/lib64";
    CHECK(::mkdir(system.c_str(), 0755) == 0);
    apkrt::vfs::mount("/system", system);
    CHECK(apkrt::vfs::is_empty_folder("/system/lib64") && apkrt::vfs::is_empty_folder("/system_ext/lib64"));
    CHECK(!apkrt::vfs::is_empty_folder("/system") && !apkrt::vfs::is_empty_folder("/system/lib64/libfoo.so"));
    CHECK(!apkrt::vfs::locate("/system/lib64"));
    CHECK(!apkrt::vfs::locate("/system/lib64/libfoo.txt"));
    CHECK(apkrt::vfs::locate("/system/etc").has_value());  // the rest of the mount as before
    CHECK(apkrt::vfs::is_implied_directory("/system/lib64"));
    CHECK(!apkrt::vfs::locate("/system_ext/lib64"));
    CHECK(apkrt::vfs::is_implied_directory("/system_ext/lib64") && apkrt::vfs::is_implied_directory("/system_ext"));
    CHECK(!apkrt::vfs::is_implied_directory("/system_ext/lib64/libfoo.so"));
    CHECK(!apkrt::vfs::is_implied_directory("/system_ext/lib"));
    // A mount below the folder is found: a library file the missing-library hook mounts.
    apkrt::vfs::mount("/system/lib64/libfoo.so", "/dev/null");
    const auto file = apkrt::vfs::locate("/system/lib64/libfoo.so");
    CHECK(file && file->folder == AT_FDCWD && file->path == "/dev/null");
    CHECK(::mkdir(lib64.c_str(), 0755) == 0);
    const auto folder = apkrt::vfs::locate("/system/lib64");
    CHECK(folder && folder->folder >= 0 && folder->path == "lib64");
    CHECK(apkrt::vfs::locate("/system/lib64/libfoo.txt").has_value());
    apkrt::vfs::reset();
    ::rmdir(lib64.c_str());
    ::rmdir(system.c_str());
    ::rmdir(dir.c_str());
}

// The app makes its library folders, and so sweeps, before it sets MINATO_LOADER_LOG: the sweep keeps its counts and
// the program's start (load_program) writes its line, once, and nothing when no sweep ran. Before the next test, whose
// sweep runs in this process too.
TEST(the_sweeps_line_comes_once_at_the_programs_start_and_not_at_the_sweep) {
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    CHECK(::mkdir((dir + "/minato-libs-2147483646").c_str(), 0755) == 0);  // a gone process's
    int ends[2];
    CHECK(::pipe(ends) == 0);
    const int saved = ::dup(STDERR_FILENO);
    CHECK(saved >= 0);
    CHECK(::dup2(ends[1], STDERR_FILENO) >= 0);
    // No CHECK while stderr is the pipe: a failure message would go to the pipe, not the test's output.
    ::setenv("MINATO_LOADER_LOG", "1", 1);
    apkrt::dl::log_library_folders_sweep();  // no sweep yet: nothing
    ::unsetenv("MINATO_LOADER_LOG");
    const std::string quiet = apkrt::dl::make_library_files_folder(dir);  // as the app sweeps, the log still off
    // Two more gone processes' and launchd's, which the sweep keeps (kill answers EPERM).
    for (const char *name : {"/minato-libs-2147483645", "/minato-libs-2147483644", "/minato-libs-1"}) {
        static_cast<void>(::mkdir((dir + name).c_str(), 0755));
    }
    ::setenv("MINATO_LOADER_LOG", "1", 1);
    const std::string made = apkrt::dl::make_library_files_folder(dir);  // a sweep with the log on writes no line
    static_cast<void>(::write(STDERR_FILENO, "start\n", 6));  // the program's start
    apkrt::dl::log_library_folders_sweep();
    apkrt::dl::log_library_folders_sweep();  // once
    ::unsetenv("MINATO_LOADER_LOG");
    CHECK(::dup2(saved, STDERR_FILENO) >= 0);
    ::close(saved);
    ::close(ends[1]);
    std::string text;
    char buffer[256];
    for (ssize_t got; (got = ::read(ends[0], buffer, sizeof buffer)) > 0;) {
        text.append(buffer, static_cast<std::size_t>(got));
    }
    ::close(ends[0]);
    CHECK(!quiet.empty() && made == quiet);
    CHECK(text == "start\nI/apkrt   : lib folders swept 2 kept 1\n");  // the last sweep's counts
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

TEST(the_library_files_folder_sweeps_the_folders_of_processes_since_gone) {
    // Every run leaves its folder of library files (the runtime ends with _exit, iOS ends an app without its exit
    // handlers): the next one removes those of processes that are gone and keeps those of running ones and the
    // other kinds of folder, which their own sweeps handle.
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    const std::string gone = dir + "/minato-libs-2147483646", running = dir + "/minato-libs-1",
                      other = dir + "/minato-sys-cpu-2147483646";
    for (const auto &folder : {gone, running, other}) CHECK(::mkdir(folder.c_str(), 0755) == 0);
    CHECK(::close(::open((gone + "/0-libc.so").c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644)) == 0);
    const std::string own = dir + "/minato-libs-" + std::to_string(::getpid());
    CHECK(::mkdir(own.c_str(), 0755) == 0);  // an earlier process's of this id: neither swept nor kept, but made anew
    const auto swept = apkrt::sys_cpu::sweep_gone(dir, "minato-libs-");
    CHECK(swept.removed == 1 && swept.kept == 1);  // the gone one, launchd's
    CHECK(::close(::open((own + "/0-libc.so").c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644)) == 0);
    const std::string made = apkrt::dl::make_library_files_folder(dir);
    CHECK(::access((own + "/0-libc.so").c_str(), F_OK) != 0);
    CHECK(made == own);
    CHECK(::access(made.c_str(), W_OK) == 0);
    CHECK(::access(gone.c_str(), F_OK) != 0);
    CHECK(::access(running.c_str(), F_OK) == 0);  // launchd's: kill answers EPERM, not ESRCH
    CHECK(::access(other.c_str(), F_OK) == 0);
    CHECK(apkrt::dl::make_library_files_folder("/dev/null/nowhere").empty());
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

TEST(a_long_path_takes_one_walk) {
    // A path of 200,000 components resolves in one pass over its text, not a pass per component.
    std::string path;
    for (int index = 0; index < 100'000; ++index) path += "a/../b/";
    const auto started = std::chrono::steady_clock::now();
    const auto result = absolute(path + "sdcard", "/");
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
    CHECK(result == "/" + [] {
        std::string folders;
        for (int index = 0; index < 100'000; ++index) folders += "b/";
        return folders;
    }() + "sdcard");
}

TEST(a_mount_below_a_link_lies_at_its_target) {
    // As Linux's mount follows the links of its target: a mount of /data/user/0/<package> is one of
    // /data/data/<package>, which both names reach, and which guest_path gives back.
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data/user/0/io.example", "/host/app-data");
    apkrt::vfs::mount("/sdcard/Android/data/io.example", "/host/external");
    CHECK(host_path("/data/data/io.example/files/a") == "/host/app-data/files/a");
    CHECK(guest_path("/host/app-data/files/a") == "/data/data/io.example/files/a");
    CHECK(host_path("/storage/emulated/0/Android/data/io.example") == "/host/external");
    CHECK(guest_path("/host/external/f") == "/storage/emulated/0/Android/data/io.example/f");
    apkrt::vfs::reset();
}

TEST(the_working_directory_starts_at_the_root) {
    apkrt::vfs::reset();
    CHECK(apkrt::vfs::working_directory() == "/");
    apkrt::vfs::set_working_directory("/data/local/tmp");
    CHECK(apkrt::vfs::working_directory() == "/data/local/tmp");
    apkrt::vfs::set_working_directory("/sdcard/Download");  // getcwd names the folder after the links, as d_path does
    CHECK(apkrt::vfs::working_directory() == "/storage/emulated/0/Download");
    apkrt::vfs::reset();
    CHECK(apkrt::vfs::working_directory() == "/");
}

// ADR-0057 live mounts: a user-granted host folder mounted into the running guest. It appears below an
// existing mount (the app's storage), wins as the deepest mount, and vanishes on unmount.
TEST(a_live_mount_appears_below_a_mount_and_unmount_removes_it) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data/data/pkg", "/host/data");  // the app's storage
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    const int id = apkrt::vfs::mount_live("/data/data/pkg/grant", dir);
    CHECK(id > 0);
    CHECK(host_path("/data/data/pkg/grant") == dir);                 // deepest wins: the live mount
    CHECK(host_path("/data/data/pkg/grant/file") == dir + "/file");
    CHECK(host_path("/data/data/pkg/other") == "/host/data/other");  // outside the live mount
    CHECK(apkrt::vfs::unmount(id) == 0);
    CHECK(host_path("/data/data/pkg/grant") == "/host/data/grant");  // back to the parent mount
    CHECK(apkrt::vfs::unmount(id) == -EINVAL);                       // gone: a second unmount fails
    apkrt::vfs::reset();
    ::rmdir(dir.c_str());
}

// Structural rules: never the root, never at or above an existing mount, and only below one (the app's
// storage), so a live mount can neither shadow a mount nor reach outside the app's own paths.
TEST(a_live_mount_is_refused_over_the_root_over_a_mount_or_outside_every_mount) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data/data/pkg", "/host/data");
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    CHECK(apkrt::vfs::mount_live("/", dir) == -EINVAL);               // the root
    CHECK(apkrt::vfs::mount_live("/data/data/pkg", dir) == -EEXIST);  // equals a mount
    CHECK(apkrt::vfs::mount_live("/data/data", dir) == -EEXIST);      // above a mount
    CHECK(apkrt::vfs::mount_live("/nowhere/here", dir) == -EACCES);   // under no mount
    apkrt::vfs::reset();
    ::rmdir(dir.c_str());
}

// No symlink is followed at the host folder's last component, and the host path must be a directory, so a
// swapped-in symlink or a file cannot redirect the mount out of the user's chosen folder.
TEST(a_live_mount_follows_no_symlink_and_needs_a_directory) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data/data/pkg", "/host/data");
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    const std::string link = dir + ".link";
    CHECK(::symlink(dir.c_str(), link.c_str()) == 0);  // a symlink to the directory
    // O_NOFOLLOW refuses the symlink even though its target is a directory (without it the open would
    // follow it and succeed). Darwin reports ENOTDIR for the unfollowed symlink, Linux ELOOP.
    const int linked = apkrt::vfs::mount_live("/data/data/pkg/g", link);
    CHECK(linked == -ENOTDIR || linked == -ELOOP);
    const std::string file = dir + "/f";
    const int fd = ::open(file.c_str(), O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) ::close(fd);
    CHECK(apkrt::vfs::mount_live("/data/data/pkg/g", file) == -ENOTDIR);             // not a directory
    CHECK(apkrt::vfs::mount_live("/data/data/pkg/g", dir + "/missing") == -ENOENT);  // not there
    ::unlink(file.c_str());
    ::unlink(link.c_str());
    ::rmdir(dir.c_str());
}

// Live mount and unmount run while guest threads resolve paths: all go through the table's mutex, so this
// is race-free (run under TSan for the data-race proof; the functional invariants hold here too).
TEST(live_mount_and_unmount_do_not_race_with_path_lookups) {
    apkrt::vfs::reset();
    apkrt::vfs::mount("/data/data/pkg", "/host/data");
    const std::string dir = temp_dir();
    CHECK(!dir.empty());
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            (void)host_path("/data/data/pkg/grant/x");
            (void)apkrt::vfs::locate("/data/data/pkg/grant/x");
            (void)apkrt::vfs::mount_point("/data/data/pkg/grant/x");
        }
    });
    for (int round = 0; round < 500; ++round) {
        const int id = apkrt::vfs::mount_live("/data/data/pkg/grant", dir);
        CHECK(id > 0);
        if (id > 0) CHECK(apkrt::vfs::unmount(id) == 0);
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    apkrt::vfs::reset();
    ::rmdir(dir.c_str());
}

}  // namespace

int main() {
    return apk::testing::run_all();
}
