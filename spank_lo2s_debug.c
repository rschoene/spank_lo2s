/*
 * Diagnostics for the lo2s daemon (heartbeat, open file descriptors, kernel
 * stack, blocking syscall). Everything here is compiled only with
 * -DLO2S_DEBUG, i.e. `make debug`, so release builds stay free of the /proc
 * inspection. The daemon runs as root, which is what makes /proc/<pid>/{stack,
 * syscall, mem} of the root-owned lo2s readable at all.
 */

#ifdef LO2S_DEBUG

#include "spank_lo2s_debug.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *timestamp(char *buf, size_t len) {
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (strftime(buf, len, "%Y-%m-%dT%H:%M:%S", &tmv) == 0) {
        snprintf(buf, len, "?");
    }
    return buf;
}

/* read a NUL-terminated string from the child's address space */
static void read_string(pid_t pid, unsigned long addr, char *buf, size_t len) {
    buf[0] = '\0';
    if (addr < 0x1000 || addr > 0x7fffffffffffUL || len < 2) {
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        snprintf(buf, len, "(unreadable, errno=%d)", errno);
        return;
    }
    ssize_t n = pread(fd, buf, len - 1, (off_t)addr);
    if (n <= 0) {
        snprintf(buf, len, "(unreadable, errno=%d)", errno);
    } else {
        buf[n] = '\0';
        buf[strcspn(buf, "\n")] = '\0';
    }
    close(fd);
}

static void log_proc_state(pid_t pid) {
    char path[64];
    char line[256];
    char state[32] = "?";
    char threads[32] = "?";
    char rss[32] = "?";
    char cap_eff[32] = "?";
    char seccomp[32] = "?";
    char no_new_privs[8] = "?";

    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) {
        dprintf(STDERR_FILENO, "lo2d_daemon: heartbeat: lo2s pid %d is gone\n", (int)pid);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        sscanf(line, "State: %31[^\n]", state);
        sscanf(line, "Threads: %31[^\n]", threads);
        sscanf(line, "VmRSS: %31[^\n]", rss);
        sscanf(line, "CapEff: %31[^\n]", cap_eff);
        sscanf(line, "Seccomp: %31[^\n]", seccomp);
        sscanf(line, "NoNewPrivs: %7[^\n]", no_new_privs);
    }
    fclose(f);

    char wchan[128] = "?";
    snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
    f = fopen(path, "r");
    if (f) {
        if (!fgets(wchan, sizeof(wchan), f)) {
            snprintf(wchan, sizeof(wchan), "?");
        }
        fclose(f);
    }

    unsigned long long runtime_ns = 0, waittime_ns = 0;
    snprintf(path, sizeof(path), "/proc/%d/schedstat", (int)pid);
    f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%llu %llu", &runtime_ns, &waittime_ns) != 2) {
            runtime_ns = waittime_ns = 0;
        }
        fclose(f);
    }

    char syscall[256] = "?";
    snprintf(path, sizeof(path), "/proc/%d/syscall", (int)pid);
    f = fopen(path, "r");
    if (f) {
        if (!fgets(syscall, sizeof(syscall), f)) {
            snprintf(syscall, sizeof(syscall), "?");
        }
        fclose(f);
        syscall[strcspn(syscall, "\n")] = '\0';
    } else {
        snprintf(syscall, sizeof(syscall), "(unreadable, errno=%d)", errno);
    }

    dprintf(STDERR_FILENO,
            "lo2d_daemon: heartbeat: pid=%d state=%s threads=%s rss=%s wchan=%s cpu=%.2fs\n",
            (int)pid, state, threads, rss, wchan, (double)runtime_ns / 1e9);
    dprintf(STDERR_FILENO,
            "lo2d_daemon: heartbeat: syscall=%s capeff=%s seccomp=%s nonewprivs=%s\n",
            syscall, cap_eff, seccomp, no_new_privs);

    /* name the file of a blocking open/openat/stat */
    long nr = -1;
    unsigned long a1 = 0, a2 = 0;
    if (sscanf(syscall, "%ld %lx %lx", &nr, &a1, &a2) >= 2) {
        unsigned long path_addr = 0;
        if (nr == 257) {        /* openat(dirfd, path, flags, mode) */
            path_addr = a2;
        } else if (nr == 2) {   /* open(path, flags, mode) */
            path_addr = a1;
        } else if (nr == 262) { /* newfstatat(dirfd, path, statbuf, flags) */
            path_addr = a2;
        } else if (nr == 4) {   /* stat(path, statbuf) */
            path_addr = a1;
        }
        if (path_addr) {
            char target[512];
            read_string(pid, path_addr, target, sizeof(target));
            dprintf(STDERR_FILENO, "lo2d_daemon: heartbeat: syscall path = \"%s\"\n", target);
        }
    }
}

static void log_kernel_stack(pid_t pid) {
    char path[64];
    char line[256];
    snprintf(path, sizeof(path), "/proc/%d/stack", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) {
        dprintf(STDERR_FILENO, "lo2d_daemon: heartbeat: kernel stack unavailable (errno=%d)\n", errno);
        return;
    }
    dprintf(STDERR_FILENO, "lo2d_daemon: heartbeat: kernel stack of pid %d:\n", (int)pid);
    int lines = 0;
    while (lines < 8 && fgets(line, sizeof(line), f)) {
        dprintf(STDERR_FILENO, "  %s", line);
        lines++;
    }
    fclose(f);
}

static void log_fds(pid_t pid) {
    char dir[64];
    snprintf(dir, sizeof(dir), "/proc/%d/fd", (int)pid);
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    dprintf(STDERR_FILENO, "lo2d_daemon: open file descriptors of lo2s:\n");
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char link[4096];
        char target[4096];
        snprintf(link, sizeof(link), "%s/%s", dir, e->d_name);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n <= 0) {
            continue;
        }
        target[n] = '\0';
        dprintf(STDERR_FILENO, "  fd %s -> %s\n", e->d_name, target);
    }
    closedir(d);
}

void spank_lo2s_debug_log_start(pid_t pid, int argc, char **argv) {
    char ts[32];
    dprintf(STDERR_FILENO, "lo2d_daemon: starting lo2s at %s\n", timestamp(ts, sizeof(ts)));
    for (int i = 0; i < argc; i++) {
        dprintf(STDERR_FILENO, "argv[%d] = %s\n", i, argv[i]);
    }
    dprintf(STDERR_FILENO, "lo2d_daemon: lo2s running as pid %d\n", (int)pid);
}

void spank_lo2s_debug_log_state(pid_t pid, int waited_seconds) {
    if (waited_seconds % 30 == 0) {
        log_proc_state(pid);
    }
    if (waited_seconds == 30 || waited_seconds % 300 == 0) {
        log_kernel_stack(pid);
    }
    if (waited_seconds == 10 || waited_seconds % 300 == 0) {
        log_fds(pid);
    }
}

#endif /* LO2S_DEBUG */
