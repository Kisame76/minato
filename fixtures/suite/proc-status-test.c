// /proc/self/status as Linux 6.6 writes it (fs/proc/array.c proc_pid_status), printed the same way on Android and on
// Minato (proc.cpp): every key in the kernel's order, each with its value where the value is the same for a shell
// program and an app, else what it must match (the process's own ids and groups, umask, signal masks and CPUs) or the
// shape it must have (a kB count right-aligned in 8, 16 hex digits). ART reads VmSize there, android.os.Process reads
// Uid, PPid and Tgid, Debug.getRss the Rss lines, and debugger checks TracerPid. Then the anonymous inode of an eventfd
// and an epoll: fstat's mode, link count and block size, which is the kernel's page (anon_inodefs), shown as "page"
// when it is the page size the process is told, so the line is the same on the 4 KiB AVD and the runtime's 16 KiB.
#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

static void on_usr1(int signal) {
    (void)signal;
}

/// Whether `text` is all decimal digits, at least one.
static int is_number(const char *text) {
    if (*text == '\0') return 0;
    for (; *text != '\0'; ++text) {
        if (!isdigit((unsigned char)*text)) return 0;
    }
    return 1;
}

/// Whether `text` is exactly `digits` lowercase hex digits.
static int is_hex(const char *text, size_t digits) {
    if (strlen(text) != digits) return 0;
    for (; *text != '\0'; ++text) {
        if (!isxdigit((unsigned char)*text) || isupper((unsigned char)*text)) return 0;
    }
    return 1;
}

/// A kB line's value as "%8lu kB" writes it: a number right-aligned in 8 characters, or wider without padding when it
/// has more digits, then " kB".
static int is_kilobytes(const char *text) {
    const size_t length = strlen(text);
    if (length < 11 || strcmp(text + length - 3, " kB") != 0) return 0;
    const size_t width = length - 3;
    size_t start = 0;
    while (start < width && text[start] == ' ') ++start;
    if (start == width || (width > 8 && start > 0)) return 0;
    for (size_t index = start; index < width; ++index) {
        if (!isdigit((unsigned char)text[index])) return 0;
    }
    return 1;
}

/// A signal set's 16 hex digits as a mask, bit (signal - 1) for each signal.
static unsigned long long mask_of(const char *text) {
    return strtoull(text, NULL, 16);
}

/// The process's mask as sigprocmask gives it, in the same bits.
static unsigned long long blocked_mask(void) {
    sigset_t set;
    sigprocmask(SIG_BLOCK, NULL, &set);
    unsigned long long mask = 0;
    for (int signal = 1; signal <= 64; ++signal) {
        if (sigismember(&set, signal) == 1) mask |= 1ull << (signal - 1);
    }
    return mask;
}

/// The CPUs sched_getaffinity gives, as a bit mask, and as %*pbl writes them ("0-5").
static unsigned long long affinity(char *list, size_t size) {
    cpu_set_t set;
    CPU_ZERO(&set);
    sched_getaffinity(0, sizeof set, &set);
    unsigned long long mask = 0;
    list[0] = '\0';
    for (int cpu = 0; cpu < 64; ++cpu) {
        if (!CPU_ISSET(cpu, &set)) continue;
        int last = cpu;
        while (last + 1 < 64 && CPU_ISSET(last + 1, &set)) ++last;
        for (int in_run = cpu; in_run <= last; ++in_run) mask |= 1ull << in_run;
        const size_t used = strlen(list);
        if (last == cpu) {
            snprintf(list + used, size - used, "%s%d", used ? "," : "", cpu);
        } else {
            snprintf(list + used, size - used, "%s%d-%d", used ? "," : "", cpu, last);
        }
        cpu = last;
    }
    return mask;
}

/// What a value of `key` is shown as: itself, what it matches, or its shape; "?" when it is none of those.
static const char *judge(const char *key, const char *value, char *buffer, size_t size) {
    static const char *const literal[] = {"State", "Ngid", "TracerPid", "Kthread", "CoreDumping", "THP_enabled",
                                          "untag_mask", "Mems_allowed_list", NULL};
    for (int index = 0; literal[index] != NULL; ++index) {
        if (strcmp(key, literal[index]) == 0) return value;
    }
    if (strcmp(key, "Name") == 0) {
        char name[17] = {0};
        prctl(PR_GET_NAME, name);
        return strcmp(value, name) == 0 ? "the thread's name" : "?";
    }
    if (strcmp(key, "Umask") == 0) return value;  // 027, set before the read
    if (strcmp(key, "Tgid") == 0 || strcmp(key, "Pid") == 0 || strcmp(key, "NStgid") == 0 ||
        strcmp(key, "NSpid") == 0) {
        return atoi(value) == getpid() && is_number(value) ? "the pid" : "?";
    }
    if (strcmp(key, "PPid") == 0) return atoi(value) == getppid() && is_number(value) ? "the parent's pid" : "?";
    if (strcmp(key, "NSpgid") == 0) return atoi(value) == getpgrp() && is_number(value) ? "the group" : "?";
    if (strcmp(key, "NSsid") == 0) return atoi(value) == getsid(0) && is_number(value) ? "the session" : "?";
    if (strcmp(key, "Uid") == 0 || strcmp(key, "Gid") == 0) {
        const unsigned id = strcmp(key, "Uid") == 0 ? getuid() : getgid();
        snprintf(buffer, size, "%u\t%u\t%u\t%u", id, id, id, id);
        return strcmp(value, buffer) == 0 ? "the id four times" : "?";
    }
    if (strcmp(key, "FDSize") == 0) return is_number(value) && atoi(value) >= 64 ? "a number from 64" : "?";
    if (strcmp(key, "Groups") == 0) {
        // getgroups' list, each gid followed by one space; one space alone when there is none.
        gid_t groups[64];
        const int count = getgroups(64, groups);
        if (count < 0) return "getgroups failed";
        size_t used = 0;
        snprintf(buffer, size, " ");
        for (int index = 0; index < count && used < size; ++index) {
            used += (size_t)snprintf(buffer + used, size - used, "%u ", (unsigned)groups[index]);
        }
        return strcmp(value, buffer) == 0 ? "getgroups' list with a trailing space" : "?";
    }
    if (strncmp(key, "Vm", 2) == 0 || strncmp(key, "Rss", 3) == 0 || strcmp(key, "HugetlbPages") == 0) {
        return is_kilobytes(value) ? "kB right-aligned in 8" : "?";
    }
    if (strcmp(key, "Threads") == 0 || strcmp(key, "voluntary_ctxt_switches") == 0 ||
        strcmp(key, "nonvoluntary_ctxt_switches") == 0) {
        return is_number(value) ? "a number" : "?";
    }
    if (strcmp(key, "SigQ") == 0) {
        const char *slash = strchr(value, '/');
        if (slash == NULL) return "?";
        snprintf(buffer, size, "%.*s", (int)(slash - value), value);
        return is_number(buffer) && is_number(slash + 1) ? "queued/limit" : "?";
    }
    if (strcmp(key, "SigPnd") == 0 || strcmp(key, "ShdPnd") == 0) {
        return is_hex(value, 16) && mask_of(value) == 0 ? "none" : "?";
    }
    if (strcmp(key, "SigBlk") == 0) {
        return is_hex(value, 16) && mask_of(value) == blocked_mask() ? "sigprocmask's" : "?";
    }
    if (strcmp(key, "SigIgn") == 0) {
        return is_hex(value, 16) && (mask_of(value) & (1ull << (SIGUSR2 - 1))) != 0 ? "with SIGUSR2" : "?";
    }
    if (strcmp(key, "SigCgt") == 0) {
        return is_hex(value, 16) && (mask_of(value) & (1ull << (SIGUSR1 - 1))) != 0 ? "with SIGUSR1" : "?";
    }
    if (strncmp(key, "Cap", 3) == 0) return is_hex(value, 16) ? "16 hex digits" : "?";
    if (strcmp(key, "NoNewPrivs") == 0 || strcmp(key, "Seccomp") == 0 || strcmp(key, "Seccomp_filters") == 0) {
        return is_number(value) ? "a number" : "?";
    }
    if (strcmp(key, "Speculation_Store_Bypass") == 0 || strcmp(key, "SpeculationIndirectBranch") == 0) {
        return *value != '\0' ? "a word" : "?";
    }
    if (strcmp(key, "Cpus_allowed") == 0 || strcmp(key, "Cpus_allowed_list") == 0) {
        char list[256];
        const unsigned long long cpus = affinity(list, sizeof list);
        if (strcmp(key, "Cpus_allowed_list") == 0) return strcmp(value, list) == 0 ? "sched_getaffinity's" : "?";
        return strchr(value, ',') == NULL && strtoull(value, NULL, 16) == cpus ? "sched_getaffinity's" : "?";
    }
    if (strcmp(key, "Mems_allowed") == 0) return *value != '\0' ? "a bitmap" : "?";
    return "?";
}

static void anonymous(const char *name, int fd) {
    struct stat status;
    if (fd < 0 || fstat(fd, &status) != 0) {
        printf("%s: error\n", name);
        return;
    }
    const long page = sysconf(_SC_PAGESIZE);
    printf("%s: mode=%04o type=%s nlink=%ld blksize=%s\n", name, (unsigned)(status.st_mode & 07777),
           (status.st_mode & S_IFMT) == 0 ? "none" : "some", (long)status.st_nlink,
           (long)status.st_blksize == page ? "page" : "other");
}

int main(void) {
    umask(027);
    signal(SIGUSR1, on_usr1);
    signal(SIGUSR2, SIG_IGN);
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGWINCH);
    sigprocmask(SIG_BLOCK, &block, NULL);

    FILE *file = fopen("/proc/self/status", "r");
    if (file == NULL) printf("/proc/self/status: cannot open\n");
    char line[1024], buffer[256];
    while (file != NULL && fgets(line, sizeof line, file) != NULL) {
        line[strcspn(line, "\n")] = '\0';
        char *colon = strchr(line, ':');
        if (colon == NULL || colon[1] != '\t') {
            printf("not a key line: %s\n", line);
            continue;
        }
        *colon = '\0';
        printf("%s: %s\n", line, judge(line, colon + 2, buffer, sizeof buffer));
    }
    if (file != NULL) fclose(file);

    anonymous("eventfd", eventfd(0, EFD_CLOEXEC));
    anonymous("epoll", epoll_create1(EPOLL_CLOEXEC));
    return 0;
}
