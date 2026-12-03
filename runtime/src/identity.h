// Who the guest's process is (ADR-0039 decision 3): every app runs as one app uid, u0_a100, whose gid has the
// same number. One app runs per process and M4 has no IPC, so different uids could not show.
#pragma once

#include <cstdint>
#include <vector>

namespace apkrt {

constexpr std::uint32_t app_uid = 10100;  // u0_a100, also as its gid

// The supplementary groups Android gives an app process (ProcessList.computeGidsForProcess): the gid of a granted
// permission that platform.xml maps to a group (INTERNET's inet), the user's everybody gid, and the app's cache and
// shared gids (UserHandle.getCacheAppGid and getSharedAppGid: the app id above AID_APP_START added to their starts).
constexpr std::uint32_t inet_gid = 3003;                           // AID_INET
constexpr std::uint32_t everybody_gid = 9997;                      // AID_EVERYBODY, user 0's
constexpr std::uint32_t app_cache_gid = 20000 + app_uid - 10000;   // AID_CACHE_GID_START
constexpr std::uint32_t app_shared_gid = 50000 + app_uid - 10000;  // AID_SHARED_GID_START

/// The app's supplementary groups in the kernel's order (ascending): inet while the host grants INTERNET
/// (apkrt_set_internet), then everybody, cache and shared. getgroups and /proc/<pid>/status's Groups line give this
/// list. Defined in proc.cpp.
std::vector<std::uint32_t> app_groups();

}  // namespace apkrt
