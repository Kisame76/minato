// /proc/self/statm, which Dart's VM and Hermes read for the resident size: seven numbers in pages, lib and dt 0, the
// size and the resident pages as status gives them in kB, the resident pages growing by what the program touches;
// listed in /proc/self, a regular file of mode 0444.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// The seven numbers of /proc/self/statm; how many it held.
static int read_statm(unsigned long long values[7]) {
    FILE *file = fopen("/proc/self/statm", "r");
    if (file == NULL) {
        perror("open /proc/self/statm");
        return -1;
    }
    char extra[8] = "";
    const int count = fscanf(file, "%llu %llu %llu %llu %llu %llu %llu%7s", &values[0], &values[1], &values[2],
                            &values[3], &values[4], &values[5], &values[6], extra);
    fclose(file);
    return count;
}

// A key of /proc/self/status in kB, or 0.
static unsigned long long status_kb(const char *key) {
    FILE *file = fopen("/proc/self/status", "r");
    if (file == NULL) return 0;
    char line[256];
    unsigned long long value = 0;
    const size_t length = strlen(key);
    while (fgets(line, sizeof line, file) != NULL) {
        if (strncmp(line, key, length) == 0 && line[length] == ':') value = strtoull(line + length + 1, NULL, 10);
    }
    fclose(file);
    return value;
}

// Whether `a` and `b` differ by at most `percent` of the larger.
static int near(unsigned long long a, unsigned long long b, unsigned percent) {
    const unsigned long long larger = a > b ? a : b, difference = a > b ? a - b : b - a;
    return difference * 100 <= larger * percent;
}

static const char *yes(int value) {
    return value ? "yes" : "no";
}

int main(void) {
    const unsigned long long page = (unsigned long long)sysconf(_SC_PAGESIZE);
    unsigned long long values[7];
    const int fields = read_statm(values);
    printf("fields: %d\n", fields);
    if (fields != 7) return 1;
    const unsigned long long size = values[0], resident = values[1], shared = values[2], text = values[3];
    printf("lib and dt: %llu %llu\n", values[4], values[6]);
    printf("size >= resident >= shared: %s\n", yes(size >= resident && resident >= shared));
    printf("resident, text and data above 0: %s\n", yes(resident > 0 && text > 0 && values[5] > 0));
    printf("size as VmSize: %s\n", yes(near(size * page / 1024, status_kb("VmSize"), 2)));
    printf("resident as VmRSS: %s\n", yes(near(resident * page / 1024, status_kb("VmRSS"), 10)));
    printf("shared as RssFile: %s\n", yes(near(shared * page / 1024, status_kb("RssFile"), 10)));

    // 64 MiB touched: at least 48 MiB more resident.
    const size_t touched = 64u << 20;
    char *memory = mmap(NULL, touched, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (size_t at = 0; at < touched; at += 4096) memory[at] = 1;
    unsigned long long after[7];
    if (read_statm(after) != 7) return 1;
    printf("64 MiB touched, 48 MiB more resident: %s\n",
           yes(after[1] > resident && (after[1] - resident) * page >= (48u << 20)));
    munmap(memory, touched);

    struct stat status;
    if (stat("/proc/self/statm", &status) == 0) {
        printf("stat: %s, mode %04o\n", S_ISREG(status.st_mode) ? "regular file" : "another type",
               (unsigned)(status.st_mode & 07777));
    } else {
        perror("stat /proc/self/statm");
    }
    int listed = 0;
    DIR *directory = opendir("/proc/self");
    if (directory != NULL) {
        for (struct dirent *entry; (entry = readdir(directory)) != NULL;) listed |= strcmp(entry->d_name, "statm") == 0;
        closedir(directory);
    }
    printf("listed in /proc/self: %s\n", yes(listed));
    printf("done\n");
    return 0;
}
