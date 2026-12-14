// The logd socket test (logdw-test): what an app finds at logd's write socket, /dev/socket/logdw, where bionic's
// async-safe log (async_safe_log.cpp) and liblog's logd writer (logd_writer.cpp) send their messages, and what a
// message sent there becomes. Android 15 serves the socket: a datagram socket connects to it, and a packet in logd's
// format (android_log_header_t: the log id, the thread, the real time, then the priority, the tag and the message,
// each with its zero) is a line of the log, which logcat shows under this test's tag. Lines, in order:
//   1. the socket's answer to socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK) and to the connect;
//   2. the name getpeername gives;
//   3. what a writev of one packet answers: its length or the errno;
//   4. what stat answers for the socket's path: the file type, the mode bits and the owners by role;
//   5. what a full datagram queue answers a sender that does not wait (a socketpair's, filled to its end);
//   6. where the process's stderr goes.
// The packet's own line ("packet through logdw") reaches the log only through the socket. Answers and forms only,
// never a number that differs between runs.
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define TAG "logdw-test"
#define SOCKET_PATH "/dev/socket/logdw"

static char lines[2048];
static size_t used;

static void say(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    const int length = vsnprintf(lines + used, sizeof lines - used, format, arguments);
    va_end(arguments);
    if (length > 0) used += (size_t)length < sizeof lines - used ? (size_t)length : sizeof lines - used - 1;
}

// "ok", or the errno a call answered, by name where the test expects it.
static const char *answer(int error) {
    static char other[16];
    switch (error) {
        case 0: return "ok";
        case EACCES: return "EACCES";
        case EAGAIN: return "EAGAIN";
        case ECONNREFUSED: return "ECONNREFUSED";
        case ENOBUFS: return "ENOBUFS";
        case ENOENT: return "ENOENT";
        case EPERM: return "EPERM";
        default: snprintf(other, sizeof other, "e%d", error); return other;
    }
}

// An owner or a group by its role: root, logd (AID_LOGD), the app's own, else another.
static const char *role(unsigned id, unsigned own) {
    return id == 0 ? "root" : id == 1036 ? "logd" : id == own ? "app" : "another";
}

// logd's packet header (android_log_header_t): packed, 11 bytes.
struct __attribute__((packed)) header {
    uint8_t id;
    uint16_t tid;
    uint32_t seconds;
    uint32_t nanoseconds;
};

static void logd_socket(void) {
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        say("socket %s\n", answer(errno));
        return;
    }
    struct sockaddr_un address;
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    strncpy(address.sun_path, SOCKET_PATH, sizeof address.sun_path - 1);
    const int connected = connect(fd, (const struct sockaddr *)&address, sizeof address) == 0 ? 0 : errno;
    say("socket ok connect %s\n", answer(connected));

    struct sockaddr_un peer;
    memset(&peer, 0, sizeof peer);
    socklen_t peer_length = sizeof peer;
    if (getpeername(fd, (struct sockaddr *)&peer, &peer_length) != 0) {
        say("getpeername %s\n", answer(errno));
    } else {
        say("getpeername %s\n", strcmp(peer.sun_path, SOCKET_PATH) == 0 ? "logdw" : "another name");
    }

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct header header = {0, (uint16_t)gettid(), (uint32_t)now.tv_sec, (uint32_t)now.tv_nsec};
    char priority = 4;  // ANDROID_LOG_INFO
    char tag[] = TAG, message[] = "packet through logdw";
    struct iovec vector[4] = {
        {&header, sizeof header}, {&priority, 1}, {tag, sizeof tag}, {message, sizeof message},
    };
    const size_t length = sizeof header + 1 + sizeof tag + sizeof message;
    const ssize_t written = writev(fd, vector, 4);
    if (written < 0) {
        say("writev %s\n", answer(errno));
    } else {
        say("writev %s\n", (size_t)written == length ? "the whole packet" : "part of the packet");
    }
    close(fd);
}

static void socket_path(void) {
    struct stat status;
    if (stat(SOCKET_PATH, &status) != 0) {
        say("stat %s\n", answer(errno));
        return;
    }
    say("stat %s %04o %s:%s\n", S_ISSOCK(status.st_mode) ? "socket" : "not a socket",
        (unsigned)(status.st_mode & 07777), role((unsigned)status.st_uid, (unsigned)getuid()),
        role((unsigned)status.st_gid, (unsigned)getgid()));
}

static void full_queue(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair) != 0) {
        say("full queue: socketpair %s\n", answer(errno));
        return;
    }
    static char datagram[1000];
    int error = 0, sent = 0;
    for (; sent < 100000; ++sent) {
        if (send(pair[0], datagram, sizeof datagram, MSG_DONTWAIT) < 0) {
            error = errno;
            break;
        }
    }
    say("full queue: %s%s\n", answer(error), sent > 0 ? " after some" : " at once");
    close(pair[0]);
    close(pair[1]);
}

static void standard_error(void) {
    char target[256];
    const ssize_t length = readlink("/proc/self/fd/2", target, sizeof target - 1);
    if (length < 0) {
        say("stderr %s\n", answer(errno));
        return;
    }
    target[length] = '\0';
    say("stderr %s\n", strcmp(target, "/dev/null") == 0 ? "/dev/null"
                       : strncmp(target, "pipe:", 5) == 0 ? "a pipe"
                       : strncmp(target, "socket:", 7) == 0 ? "a socket"
                       : "a file");
}

JNIEXPORT jstring JNICALL Java_io_github_kisame76_minato_test_logdw_LogdwApplication_walk(JNIEnv *env, jclass type) {
    (void)type;
    used = 0;
    lines[0] = '\0';
    logd_socket();
    socket_path();
    full_queue();
    standard_error();
    return (*env)->NewStringUTF(env, lines);
}
