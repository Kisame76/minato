// prctl's dumpable flag and who owns the process's /proc entries by it (Linux 6.6's task_dump_owner), printed the
// same way on Android and on Minato. Dumpable, the entries are the process's; not dumpable, as zygote leaves an app
// that is neither debuggable nor profileable from the shell, they are root's, except the folders of mode 0555
// (/proc/<pid>, task, task/<tid>), which stay the process's. The link /proc/self is root's always. Of the comm files,
// /proc/self/comm follows the owner bits (root's 0644: no writing for the process), while task/<tid>/comm stays
// readable and writable for the own threads (proc_tid_comm_permission), which bionic's pthread_setname_np and
// pthread_getname_np of another thread open. The flag is set to 1 and then to 0 here, so the start's value (1 for
// adb shell's process, 0 for an app on Minato) is never printed. Owners are printed as whose they are, never as
// numbers.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int to_worker[2], to_main[2];
static pid_t worker_tid;

static void wait_for(int fd) {
    char byte;
    while (read(fd, &byte, 1) < 0 && errno == EINTR) {
    }
}

static void wake(int fd) {
    const char byte = 'x';
    while (write(fd, &byte, 1) < 0 && errno == EINTR) {
    }
}

static const char *error_name(int error) {
    switch (error) {
        case 0: return "0";
        case EACCES: return "EACCES";
        case EINVAL: return "EINVAL";
        case ENOENT: return "ENOENT";
        case EPERM: return "EPERM";
        case ESRCH: return "ESRCH";
        default: return "another errno";
    }
}

static const char *whose(uid_t id) {
    if (id == 0) return "root's";
    return id == geteuid() ? "mine" : "another's";
}

/// lstat's (or stat's) owner of `path`, with its group when that differs, or the errno.
static void print_owner(const char *label, const char *path, int follow) {
    struct stat status;
    if ((follow ? stat(path, &status) : lstat(path, &status)) != 0) {
        printf("  %s: %s\n", label, error_name(errno));
        return;
    }
    if (strcmp(whose(status.st_uid), whose(status.st_gid)) == 0) {
        printf("  %s: %s %04o\n", label, whose(status.st_uid), status.st_mode & 07777);
    } else {
        printf("  %s: %s, group %s %04o\n", label, whose(status.st_uid), whose(status.st_gid),
               status.st_mode & 07777);
    }
}

static const char *opened(const char *path, int flags) {
    const int fd = open(path, flags | O_CLOEXEC);
    if (fd < 0) return error_name(errno);
    close(fd);
    return "ok";
}

static const char *accessed(const char *path, int mode) {
    return access(path, mode) == 0 ? "ok" : error_name(errno);
}

static void *worker(void *argument) {
    (void)argument;
    worker_tid = gettid();
    wake(to_main[1]);
    wait_for(to_worker[0]);  // the main thread is done with this one
    return NULL;
}

/// What the process sees of its entries with its dumpable flag as it is.
static void entries(pthread_t thread, int round) {
    char main_task[64], main_comm[80], worker_comm[80], name[16], held[64];
    snprintf(main_task, sizeof main_task, "/proc/self/task/%d", gettid());
    snprintf(main_comm, sizeof main_comm, "%s/comm", main_task);
    snprintf(worker_comm, sizeof worker_comm, "/proc/self/task/%d/comm", worker_tid);
    const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    snprintf(held, sizeof held, "/proc/self/fd/%d", fd);

    print_owner("/proc/self by lstat", "/proc/self", 0);
    print_owner("/proc/self by stat", "/proc/self", 1);
    print_owner("/proc/self/task", "/proc/self/task", 0);
    print_owner("/proc/self/task/<tid>", main_task, 0);
    print_owner("/proc/self/status", "/proc/self/status", 0);
    print_owner("/proc/self/comm", "/proc/self/comm", 0);
    print_owner("/proc/self/task/<tid>/comm", main_comm, 0);
    print_owner("/proc/self/exe", "/proc/self/exe", 0);
    print_owner("/proc/self/fd/<n>", held, 0);
    print_owner("/proc/self/environ", "/proc/self/environ", 0);
    close(fd);

    printf("  /proc/self/status: access R %s; opened for reading %s\n", accessed("/proc/self/status", R_OK),
           opened("/proc/self/status", O_RDONLY));
    printf("  /proc/self/comm: access W %s; opened for writing %s\n", accessed("/proc/self/comm", W_OK),
           opened("/proc/self/comm", O_WRONLY));
    printf("  the other thread's task comm: access W %s; opened for writing %s\n", accessed(worker_comm, W_OK),
           opened(worker_comm, O_WRONLY));
    printf("  /proc/self/environ: access R %s; opened for reading %s\n", accessed("/proc/self/environ", R_OK),
           opened("/proc/self/environ", O_RDONLY));

    // bionic: prctl(PR_SET_NAME) for the calling thread, task/<tid>/comm for another one.
    char given[16];
    snprintf(given, sizeof given, "worker-%d", round);
    const int set = pthread_setname_np(thread, given);
    name[0] = '\0';
    const int got = pthread_getname_np(thread, name, sizeof name);
    printf("  pthread_setname_np of the other thread: %s; pthread_getname_np: %s %s\n", error_name(set),
           error_name(got), strcmp(name, given) == 0 ? "(the name given)" : name);
}

int main(void) {
    if (pipe(to_worker) != 0 || pipe(to_main) != 0) return 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL) != 0) return 1;
    wait_for(to_main[0]);

    for (int dumpable = 1; dumpable >= 0; --dumpable) {
        const int set = prctl(PR_SET_DUMPABLE, dumpable, 0, 0, 0);
        const int error = set == 0 ? 0 : errno;
        printf("PR_SET_DUMPABLE(%d): %s, PR_GET_DUMPABLE %d\n", dumpable, error_name(error),
               prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));
        entries(thread, dumpable);
    }
    const int two = prctl(PR_SET_DUMPABLE, 2, 0, 0, 0);
    printf("PR_SET_DUMPABLE(2): %s\n", two == 0 ? "0" : error_name(errno));
    const int back = prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
    printf("PR_SET_DUMPABLE(1) again: %s, PR_GET_DUMPABLE %d\n", back == 0 ? "0" : error_name(errno),
           prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));

    wake(to_worker[1]);
    pthread_join(thread, NULL);
    printf("done\n");
    return 0;
}
