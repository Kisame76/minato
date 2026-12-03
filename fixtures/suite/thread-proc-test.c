// One thread's files under /proc/self/task/<tid> (Linux 6.6's proc_tid_base_stuff), printed the same way on Android
// and on Minato: comm, which bionic's pthread_getname_np and pthread_setname_np open for another thread, stat
// (proc_tid_stat) and status, and the comm a new thread starts with, its creator's (copy_process copies the task).
// A worker thread and the main thread take turns through two pipes; values that differ between runs (IDs, times)
// are compared, never printed.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int to_worker[2], to_main[2];
static pid_t worker_tid;
static char started_comm[32], started_prctl[32], renamed_prctl[32];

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

/// The text of `path`, its last newline removed, or the name of the errno that failed; at most size - 1 bytes.
static void read_text(const char *path, char *text, size_t size) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(text, size, "%s", errno == ENOENT ? "ENOENT" : strerror(errno));
        return;
    }
    ssize_t count = read(fd, text, size - 1);
    close(fd);
    if (count < 0) count = 0;
    text[count] = '\0';
    if (count > 0 && text[count - 1] == '\n') text[count - 1] = '\0';
}

static void task_path(char *path, size_t size, pid_t tid, const char *file) {
    snprintf(path, size, "/proc/self/task/%d/%s", tid, file);
}

static void *worker(void *argument) {
    (void)argument;
    char path[64];
    worker_tid = gettid();
    task_path(path, sizeof path, worker_tid, "comm");
    read_text(path, started_comm, sizeof started_comm);
    prctl(PR_GET_NAME, started_prctl);
    wake(to_main[1]);
    wait_for(to_worker[0]);  // the main thread names this one
    prctl(PR_GET_NAME, renamed_prctl);
    wake(to_main[1]);
    wait_for(to_worker[0]);  // this one names itself
    prctl(PR_SET_NAME, "worker-two");
    wake(to_main[1]);
    wait_for(to_worker[0]);  // asleep in read while the main thread reads its files, then the end
    return NULL;
}

/// The value of `key` in `lines`, a status text after a newline of its own, up to its line's end; "?" when it is
/// missing.
static void status_value(const char *lines, const char *key, char *value, size_t size) {
    char wanted[32];
    snprintf(wanted, sizeof wanted, "\n%s:\t", key);
    const char *at = strstr(lines, wanted);
    if (at == NULL) {
        snprintf(value, size, "?");
        return;
    }
    at += strlen(wanted);
    snprintf(value, size, "%.*s", (int)strcspn(at, "\n"), at);
}

/// stat's mode of `path` in octal, or the error.
static void mode_of(const char *path, char *text, size_t size) {
    struct stat status;
    if (stat(path, &status) != 0) {
        snprintf(text, size, "%s", strerror(errno));
        return;
    }
    snprintf(text, size, "%o", (unsigned)status.st_mode);
}

int main(void) {
    char path[64], text[4096];
    if (pipe(to_worker) != 0 || pipe(to_main) != 0) {
        perror("pipe");
        return 1;
    }
    read_text("/proc/self/comm", text, sizeof text);
    printf("/proc/self/comm: %s\n", text);

    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL) != 0) {
        printf("pthread_create failed\n");
        return 1;
    }
    wait_for(to_main[0]);
    printf("a new thread's comm: %s, PR_GET_NAME: %s\n", started_comm, started_prctl);

    int result = pthread_setname_np(thread, "worker-one");
    wake(to_worker[1]);
    wait_for(to_main[0]);
    printf("pthread_setname_np of the other thread: %s; its PR_GET_NAME: %s\n", result == 0 ? "0" : strerror(result),
           renamed_prctl);
    char name[16] = "";
    result = pthread_getname_np(thread, name, sizeof name);
    printf("pthread_getname_np of the other thread: %s %s\n", result == 0 ? "0" : strerror(result), name);

    wake(to_worker[1]);
    wait_for(to_main[0]);
    task_path(path, sizeof path, worker_tid, "comm");
    read_text(path, text, sizeof text);
    printf("the thread named itself; its task comm: %s\n", text);

    // stat: wait until the worker sleeps in its read (at most 2 s), then its fields.
    task_path(path, sizeof path, worker_tid, "stat");
    char state = '?';
    for (int tries = 0; tries < 200; ++tries) {
        read_text(path, text, sizeof text);
        const char *close_paren = strrchr(text, ')');
        state = close_paren != NULL && close_paren[1] == ' ' ? close_paren[2] : '?';
        if (state != 'R') break;
        usleep(10000);
    }
    int stat_pid = 0, threads = 0;
    char stat_comm[32] = "";
    const char *open_paren = strchr(text, '(');
    const char *close_paren = strrchr(text, ')');
    if (open_paren != NULL && close_paren != NULL && close_paren > open_paren) {
        stat_pid = atoi(text);
        snprintf(stat_comm, sizeof stat_comm, "%.*s", (int)(close_paren - open_paren - 1), open_paren + 1);
        // Field 20, num_threads: the 18th after the state (field 3).
        const char *field = close_paren + 2;
        for (int skipped = 0; skipped < 17 && field != NULL; ++skipped) {
            field = strchr(field, ' ');
            if (field != NULL) ++field;
        }
        if (field != NULL) threads = atoi(field);
    }
    printf("task stat: pid is the thread's: %s, comm (%s), state %c, threads %d\n",
           stat_pid == worker_tid ? "yes" : "no", stat_comm, state, threads);

    task_path(path, sizeof path, worker_tid, "status");
    text[0] = '\n';
    read_text(path, text + 1, sizeof text - 1);
    char status_name[32], status_state[32], tgid[32], pid[32], status_threads[32];
    status_value(text, "Name", status_name, sizeof status_name);
    status_value(text, "State", status_state, sizeof status_state);
    status_value(text, "Tgid", tgid, sizeof tgid);
    status_value(text, "Pid", pid, sizeof pid);
    status_value(text, "Threads", status_threads, sizeof status_threads);
    printf("task status: Name %s, State %s, Tgid is the process's: %s, Pid is the thread's: %s, Threads %s\n",
           status_name, status_state, atoi(tgid) == getpid() ? "yes" : "no", atoi(pid) == worker_tid ? "yes" : "no",
           status_threads);

    char comm_mode[64], stat_mode[64];
    task_path(path, sizeof path, worker_tid, "comm");
    mode_of(path, comm_mode, sizeof comm_mode);
    const int comm_access = access(path, W_OK);
    task_path(path, sizeof path, worker_tid, "stat");
    mode_of(path, stat_mode, sizeof stat_mode);
    printf("modes: comm %s, stat %s; comm writable: %s\n", comm_mode, stat_mode, comm_access == 0 ? "yes" : "no");

    task_path(path, sizeof path, getpid(), "comm");
    read_text(path, text, sizeof text);
    printf("the main thread's task comm: %s\n", text);
    task_path(path, sizeof path, 999999999, "comm");
    read_text(path, text, sizeof text);
    printf("a thread that does not exist: %s\n", text);

    wake(to_worker[1]);
    pthread_join(thread, NULL);
    printf("done\n");
    return 0;
}
