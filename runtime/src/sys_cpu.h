// /sys/devices/system/cpu as Android 15 shows it on a big.LITTLE phone: the folder the guest lists and reads.
#pragma once

#include <string>
#include <string_view>

namespace apkrt::sys_cpu {

/// The host folder that holds /sys/devices/system/cpu for this process: cpu0..cpuN-1 (N is the device's CPU count),
/// possible, present, online, offline, kernel_max, and cpufreq/policyN, written once, read-only, and removed when
/// this process exits through exit() (a forked child's exit leaves it).
/// The cores are numbered as Android numbers them: the efficiency cores first, the performance cores last; each
/// cluster has a cpufreq policy named for its first core, and each cpuN/cpufreq links to it. Empty if the folder
/// cannot be made.
const std::string &folder();

/// folder()'s work in `parent`: sweeps the folders that processes since gone left there, makes minato-sys-cpu-<pid>
/// and returns its path, or "" if anything fails (nothing is thrown, and nothing is left behind). A leftover it cannot
/// walk, or one that another process sweeps at the same time, never costs this process its folder.
std::string make_in(const std::string &parent);

/// What sweep_gone found: the folders it removed, and those it kept because their process may still run (kill answers
/// anything but ESRCH; on iOS, EPERM for another app's process).
struct Swept {
    int removed = 0;
    int kept = 0;
};

/// Removes the folders <folder_prefix><pid> in `parent` whose process is gone (kill answers ESRCH): every run leaves
/// its per-process folders, since the runtime ends with _exit and iOS ends an app without its exit handlers. This
/// process's own folder is neither. Throws nothing but an allocation failure; a folder it cannot walk is removed as far
/// as it can be.
Swept sweep_gone(const std::string &parent, std::string_view folder_prefix);

}  // namespace apkrt::sys_cpu
