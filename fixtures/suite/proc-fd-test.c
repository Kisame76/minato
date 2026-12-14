// /proc/self/fd and /proc/self/fdinfo as Linux 6.6 serves them (fs/proc/fd.c), printed the same way on Android and on
// Minato. readdir lists "." and "..", then each open number in order, a link in fd and a file in fdinfo; it walks the
// table at the read, so the folder's own number is there and one closed between opendir and readdir is not, and a
// rewind lists the same again. stat gives fd 0500 with the open count as its size, fdinfo 0555 and a file of it 0444,
// owned by the process or by root as the dumpable flag says (task_dump_owner), which is set to 1 and then 0 here. A
// file of fdinfo shows the position, the status flags (F_GETFL's, with O_CLOEXEC when the number has it), the mount
// and the inode, for a pipe's end and a file. The process's folder lists task, fd, map_files and fdinfo in the
// kernel's order. What differs between systems (mount ids, inodes, descriptor numbers) is printed as what it matches.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define FILE_NAME "proc-fd-test.file"

static const char *error_name(int error) {
    switch (error) {
        case 0: return "0";
        case EACCES: return "EACCES";
        case EINVAL: return "EINVAL";
        case EISDIR: return "EISDIR";
        case ENOENT: return "ENOENT";
        case ENOTDIR: return "ENOTDIR";
        case EPERM: return "EPERM";
        default: return strerror(error);
    }
}

static const char *whose(uid_t uid) {
    return uid == getuid() ? "mine" : uid == 0 ? "root's" : "another uid's";
}

static const char *yes(int condition) {
    return condition ? "yes" : "no";
}

/// The numbers open now, by F_GETFD, ascending; their count.
static int open_numbers(int *numbers, int capacity) {
    int count = 0;
    for (int fd = 0; fd < 1024; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0 && count < capacity) numbers[count++] = fd;
    }
    return count;
}

static void show_status(const char *label, const char *path) {
    struct stat status;
    if (lstat(path, &status) != 0) {
        printf("  %s: %s\n", label, error_name(errno));
        return;
    }
    const char *type = S_ISDIR(status.st_mode)   ? "dir"
                       : S_ISLNK(status.st_mode) ? "link"
                       : S_ISREG(status.st_mode) ? "file"
                                                 : "other";
    printf("  %s: %s %04o %s, %u links\n", label, type, status.st_mode & 07777, whose(status.st_uid),
           (unsigned)status.st_nlink);
}

static const char *access_of(const char *path, int mode) {
    return access(path, mode) == 0 ? "ok" : error_name(errno);
}

static const char *open_of(const char *path, int flags) {
    const int fd = open(path, flags | O_CLOEXEC);
    if (fd < 0) return error_name(errno);
    close(fd);
    return "ok";
}

/// readdir of `folder` (fd or fdinfo under /proc/self), with a number opened after opendir and closed before the first
/// readdir; what it lists against the open numbers.
static void list(const char *folder, unsigned char type) {
    char path[64];
    snprintf(path, sizeof path, "/proc/self/%s", folder);
    DIR *directory = opendir(path);
    if (directory == NULL) {
        printf("%s: opendir %s\n", folder, error_name(errno));
        return;
    }
    const int gone = open(FILE_NAME, O_RDONLY | O_CLOEXEC);
    close(gone);
    int listed[1024], count = 0, first_count = -1, dots = 1, typed = 1, ordered = 1, same = 1;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) rewinddir(directory);
        int seen = 0, index = 0;
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL) {
            if (index < 2) {
                dots = dots && strcmp(entry->d_name, index == 0 ? "." : "..") == 0 && entry->d_type == DT_DIR;
            } else {
                typed = typed && entry->d_type == type;
                const int number = atoi(entry->d_name);
                if (pass == 0 && seen < 1024) {
                    ordered = ordered && (seen == 0 || number > listed[seen - 1]);
                    listed[seen] = number;
                } else if (pass == 1) {
                    same = same && seen < count && listed[seen] == number;
                }
                ++seen;
            }
            ++index;
        }
        if (pass == 0) {
            count = seen;
            first_count = index;
        } else {
            same = same && seen == count && index == first_count;
        }
    }
    const int own = dirfd(directory);
    int own_listed = 0, gone_listed = 0;
    for (int i = 0; i < count; ++i) {
        own_listed = own_listed || listed[i] == own;
        gone_listed = gone_listed || listed[i] == gone;
    }
    int numbers[1024];
    const int open_count = open_numbers(numbers, 1024);
    int all = open_count == count;
    for (int i = 0; all && i < count; ++i) all = numbers[i] == listed[i];
    printf("%s: . and .. first: %s; each a %s: %s; in order: %s\n", folder, yes(dots), type == DT_LNK ? "link" : "file",
           yes(typed), yes(ordered));
    printf("%s: its own number listed: %s; one closed before the read listed: %s\n", folder, yes(own_listed),
           yes(gone_listed));
    printf("%s: the open numbers, all and no more: %s\n", folder, yes(all));
    printf("%s: after rewinddir the same entries: %s\n", folder, yes(same));
    closedir(directory);
}

/// The file of fdinfo for `fd`, line by line: position and flags as they are, the mount as a number, the inode against
/// fstat's, and how many lines follow.
static void show_fdinfo(const char *label, int fd) {
    char path[64], text[4096];
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
    const int file = open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0) {
        printf("%s: open %s\n", label, error_name(errno));
        return;
    }
    ssize_t size = 0, got;
    while (size < (ssize_t)sizeof text - 1 && (got = read(file, text + size, sizeof text - 1 - (size_t)size)) > 0) {
        size += got;
    }
    close(file);
    text[size < 0 ? 0 : size] = '\0';
    struct stat status;
    fstat(fd, &status);
    int line_number = 0, others = 0;
    char *rest = NULL;
    for (char *line = strtok_r(text, "\n", &rest); line != NULL; line = strtok_r(NULL, "\n", &rest), ++line_number) {
        if (line_number < 2) {
            printf("%s: %s\n", label, line);  // pos and flags, tab and all
        } else if (line_number == 2) {
            char *end = NULL;
            const long mount = strncmp(line, "mnt_id:\t", 8) == 0 ? strtol(line + 8, &end, 10) : -1;
            printf("%s: mnt_id: %s\n", label, mount > 0 && end != NULL && *end == '\0' ? "a number" : line);
        } else if (line_number == 3) {
            char expected[64];
            snprintf(expected, sizeof expected, "ino:\t%llu", (unsigned long long)status.st_ino);
            printf("%s: ino: %s\n", label, strcmp(line, expected) == 0 ? "fstat's" : line);
        } else {
            ++others;
        }
    }
    printf("%s: lines after ino: %d\n", label, others);
}

/// The names of /proc/self among the fd folders' neighbours, in readdir's order.
static void process_folder_order(void) {
    static const char *const names[] = {"task", "fd", "map_files", "fdinfo", "environ", "auxv", "status", "comm",
                                        "cmdline", "stat", "maps", "cwd", "root", "exe", "smaps"};
    DIR *directory = opendir("/proc/self");
    if (directory == NULL) {
        printf("/proc/self: opendir %s\n", error_name(errno));
        return;
    }
    printf("/proc/self in readdir's order:");
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
            if (strcmp(entry->d_name, names[i]) == 0) printf(" %s", names[i]);
        }
    }
    printf("\n");
    closedir(directory);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("PR_SET_DUMPABLE(1): %d\n", prctl(PR_SET_DUMPABLE, 1, 0, 0, 0));
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) {
        printf("pipe2: %s\n", error_name(errno));
        return 1;
    }
    const int file = open(FILE_NAME, O_CREAT | O_RDWR | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
    if (file < 0 || write(file, "01234", 5) != 5) {
        printf("the file: %s\n", error_name(errno));
        return 1;
    }
    printf("F_GETFL of the file: 0%o, of the pipe's write end: 0%o\n", fcntl(file, F_GETFL), fcntl(ends[1], F_GETFL));

    char fdinfo_file[64];
    snprintf(fdinfo_file, sizeof fdinfo_file, "/proc/self/fdinfo/%d", file);
    int numbers[1024];
    struct stat status;
    const int count = open_numbers(numbers, 1024);
    printf("stat of /proc/self/fd: %s; its size the open count: %s\n",
           stat("/proc/self/fd", &status) == 0 ? "ok" : error_name(errno), yes(status.st_size == count));
    for (int dumpable = 1; dumpable >= 0; --dumpable) {
        if (dumpable == 0) printf("PR_SET_DUMPABLE(0): %d\n", prctl(PR_SET_DUMPABLE, 0, 0, 0, 0));
        show_status("/proc/self/fd", "/proc/self/fd");
        show_status("/proc/self/fdinfo", "/proc/self/fdinfo");
        show_status("/proc/self/fdinfo/<n>", fdinfo_file);
        printf("  /proc/self/fd: access R|X %s; opened %s\n", access_of("/proc/self/fd", R_OK | X_OK),
               open_of("/proc/self/fd", O_RDONLY | O_DIRECTORY));
        printf("  /proc/self/fdinfo: access R|X %s; opened %s\n", access_of("/proc/self/fdinfo", R_OK | X_OK),
               open_of("/proc/self/fdinfo", O_RDONLY | O_DIRECTORY));
        printf("  /proc/self/fdinfo/<n>: access R %s, W %s; opened for reading %s, for writing %s\n",
               access_of(fdinfo_file, R_OK), access_of(fdinfo_file, W_OK), open_of(fdinfo_file, O_RDONLY),
               open_of(fdinfo_file, O_WRONLY));
    }
    printf("PR_SET_DUMPABLE(1): %d\n", prctl(PR_SET_DUMPABLE, 1, 0, 0, 0));

    list("fd", DT_LNK);
    list("fdinfo", DT_REG);
    show_fdinfo("the pipe's write end", ends[1]);
    show_fdinfo("the file", file);

    char path[64];
    printf("fdinfo of a number not open: %s\n", open_of("/proc/self/fdinfo/999", O_RDONLY));
    snprintf(path, sizeof path, "/proc/self/fdinfo/0%d", file);
    printf("fdinfo/0<n>: %s\n", open_of(path, O_RDONLY));
    printf("/proc/self/fd opened for writing: %s; without O_DIRECTORY: %s\n", open_of("/proc/self/fd", O_WRONLY),
           open_of("/proc/self/fd", O_RDONLY));
    const int folder = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char byte;
    printf("read of /proc/self/fd: %s\n", read(folder, &byte, 1) < 0 ? error_name(errno) : "data");
    close(folder);
    process_folder_order();

    close(ends[0]);
    close(ends[1]);
    close(file);
    unlink(FILE_NAME);
    printf("done\n");
    return 0;
}
