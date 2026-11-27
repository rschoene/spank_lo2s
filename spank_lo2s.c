/*
 * spank_lo2s.c — Slurm SPANK plugin that starts and manages the lo2s profiler.
 *
 * Copyright (C) 2026  Robert Schoene
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE

#include <slurm/spank.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <pwd.h>
#include <grp.h>
#include <dirent.h>
#include <fcntl.h>
#include <time.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <stdbool.h>

#include "lo2s_args.h"

// RLIMIT
#ifdef GDB
 #include <sys/resource.h>
#endif


// Name and version of the plugin
SPANK_PLUGIN(lo2s, 1);

// TODO: read these from config /etc/slurm/lo2s.conf
#ifndef LO2S_BINARY_PATH
static char _lo2s_cfg_path[] = "/usr/bin/lo2s";
#else
  #define STRINGIFY(x) #x
  #define TOSTRING(x) STRINGIFY(x)
  static char _lo2s_cfg_path[] = TOSTRING(LO2S_BINARY_PATH);
#endif

// fix this for if LO2S_BINARY_PATH is defined externally. Then it is not a string literal and we cannot use it in a static char array. We will have to use a macro to convert it to a string literal.


#ifndef CGROUP_FOLDER
#define CGROUP_FOLDER "/sys/fs/cgroup"
#endif
static char _lo2s_cfg_cgroup_folder[2048] = CGROUP_FOLDER;


static char _lo2s_cfg_comm_path_template[2048] = "/tmp/spank_lo2s_%d";
static char _lo2s_cfg_pid_path_template[2048] = "/tmp/spank_lo2s_%d_pid";
static char _lo2s_cfg_output_path_template[2048] = "/tmp/spank_lo2s_%d_path";
// stdout/stderr of the lo2s process itself (it runs with -q), one file per job
#ifndef LO2S_STDOUT_LOG_PATH
#define LO2S_STDOUT_LOG_PATH "/tmp/spank_lo2s_lo2s_%d.log"
#endif

#ifndef LO2S_SHUTDOWN_TIMEOUT_MS
#define LO2S_SHUTDOWN_TIMEOUT_MS 60000
#endif
static int _lo2s_cfg_shutdown_timeout_ms = LO2S_SHUTDOWN_TIMEOUT_MS;

#ifdef LO2S_DEBUG

#ifndef LO2D_DEBUG_PATH
#define LO2D_DEBUG_PATH "/tmp/slurm_spank_lo2s_daemon_%d.%d-%d.log"
#pragma message "LO2D_DEBUG_PATH is not defined, using default: " LO2D_DEBUG_PATH
#endif

#ifndef LO2S_PROLOG_DEBUG_PATH
#define LO2S_PROLOG_DEBUG_PATH "/tmp/slurm_spank_lo2s_prolog_%d.%d-%d.log"
#pragma message "LO2S_PROLOG_DEBUG_PATH is not defined, using default: " LO2S_PROLOG_DEBUG_PATH
#endif

#ifndef LO2S_INIT_DEBUG_PATH
#define LO2S_INIT_DEBUG_PATH "/tmp/slurm_spank_lo2s_init_%d.%d-%d.log"
#pragma message "LO2S_INIT_DEBUG_PATH is not defined, using default: " LO2S_INIT_DEBUG_PATH
#endif

#ifndef LO2S_EPILOG_DEBUG_PATH
#define LO2S_EPILOG_DEBUG_PATH "/tmp/slurm_spank_lo2s_epilog_%d.%d-%d.log"
#pragma message "LO2S_EPILOG_DEBUG_PATH is not defined, using default: " LO2S_EPILOG_DEBUG_PATH
#endif

#ifndef LO2S_INIT_POST_OPT_DEBUG_PATH
#define LO2S_INIT_POST_OPT_DEBUG_PATH "/tmp/slurm_spank_lo2s_init_post_opt_%d.%d-%d.log"
#pragma message "LO2S_INIT_POST_OPT_DEBUG_PATH is not defined, using default: " LO2S_INIT_POST_OPT_DEBUG_PATH
#endif

#define OPEN_LOG(PATH, JOB, STEP, CONTEXT, RET_ERROR) \
    FILE *log_file = NULL; \
    char buffer_rnsorgvnproopn[1024]; \
    snprintf(buffer_rnsorgvnproopn, sizeof(buffer_rnsorgvnproopn), PATH, JOB, STEP, CONTEXT); \
    log_file = fopen(buffer_rnsorgvnproopn, "w"); \
    if (log_file) { \
        /* unfiltered by umask: the logs are meant to be readable/writable by all */ \
        if (fchmod(fileno(log_file), 0666) != 0) { /* best effort */ } \
    } \
    if (!log_file) { \
        return RET_ERROR; \
    }
#define LOG(fmt, ...) \
    if (log_file) { \
        fprintf(log_file, fmt, ##__VA_ARGS__); \
        fflush(log_file); \
    }
#define CLOSE_LOG() \
    if (log_file) { \
        fclose(log_file); \
        log_file = NULL; \
    }
#else

// mark log_file as unused to avoid compiler warnings
#define OPEN_LOG(PATH, JOB, STEP, CONTEXT, RET_ERROR) \
    (void)JOB; \
    (void)STEP; \
    (void)CONTEXT; \
    FILE *log_file = NULL; \
    (void)log_file;

#define LOG(fmt, ...) {}
#define CLOSE_LOG() {}

#endif

// Open a FIFO for writing without blocking. A blocking open() of a FIFO for
// writing waits until a reader opens the other end, which would hang the job's
// init path forever if the lo2s daemon already exited (timeout/crash) or was
// never started (fork failure). Opening with O_WRONLY|O_NONBLOCK returns
// immediately with ENXIO when no reader is present, so we can detect that and
// skip instead of hanging.
static FILE *open_fifo_for_write(const char *path) {
    int fd = open(path, O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        return NULL; // no reader (ENXIO) or other error
    }
    // A reader is present; drop O_NONBLOCK so subsequent writes block normally
    // if the pipe buffer is momentarily full (safe: a reader is guaranteed).
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags != -1) {
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    }
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
    }
    return f;
}


static int check_access(uid_t uid, gid_t gid, const char *path, FILE* log_file);
static int recursive_chown(uid_t uid, gid_t gid, char* path, FILE* log_file, int recursive);


// callback executed when the lo2s option is set

static char _lo2s_trace_path[2048] = "";
static int _lo2s_path_cb(int val, const char *optarg, int remote) {
    if (snprintf(_lo2s_trace_path, sizeof(_lo2s_trace_path), "%s", optarg) < 0) {
        return -1;
    }
    // strip trailing slashes, otherwise the lo2s argument gets "//<jid>"
    size_t len = strlen(_lo2s_trace_path);
    while (len > 1 && _lo2s_trace_path[len - 1] == '/') {
        _lo2s_trace_path[--len] = '\0';
    }
    return 0;
}

// callback executed when the lo2s-event option is set
static char _lo2s_event[2048] = "cpu-cycles";
static int _lo2s_event_cb(int val, const char *optarg, int remote) {
    if (snprintf(_lo2s_event, sizeof(_lo2s_event), "%s", optarg) < 0) {
        return -1;
    }
    return 0;
}

// callback executed when the lo2s-event option is set
static int _lo2s_event_rate = 0;
static int _lo2s_event_rate_cb(int val, const char *optarg, int remote) {
    _lo2s_event_rate = atoi(optarg);
    return 0;
}

// callback executed when the lo2s-event option is set
static char _lo2s_metrics[512] = "";
static int _lo2s_metrics_cb(int val, const char *optarg, int remote) {
    if (snprintf(_lo2s_metrics, sizeof(_lo2s_metrics), "%s", optarg) < 0) {
        return -1;
    }
    return 0;
}

// callback executed when the lo2s-event option is set
static int _lo2s_metrics_frequency = 0;
static int _lo2s_metrics_frequency_cb(int val, const char *optarg, int remote) {
    _lo2s_metrics_frequency = atoi(optarg);
    return 0;
}

// callback executed when the lo2s-event option is set
static int _lo2s_standard_metrics = 0;
static int _lo2s_standard_metrics_cb(int val, const char *optarg, int remote) {
    _lo2s_standard_metrics = 1;
    return 0;
}

// callback executed when the lo2s-event option is set
static int _lo2s_io = 0;
static int _lo2s_io_cb(int val, const char *optarg, int remote) {
    _lo2s_io = 1;
    return 0;
}

struct spank_option all_spank_options[] = {
    {
        // sets the arguments for the lo2s daemon, which will be passed to the lo2s process
        "lo2s", 
        "PATH",
        "pass the path for the output of the lo2s monitoring process, the path has to exist and be writable by the user. If not given, no monitoring.",
        1, 0, _lo2s_path_cb
    },
    {
        // set the event of lo2s
        "lo2s-event",
        "EVENT",
        "set the event for the lo2s monitoring process, use lo2s --list-events to see available events",
        1, 0, _lo2s_event_cb
    },
    {
        // set the event rate of lo2s
        "lo2s-event-rate",
        "RATE",
        "set the event rate for the lo2s monitoring process, use lo2s --list-events to see available events",
        1, 0, _lo2s_event_rate_cb
    },
    {
        // set lo2s metrics
        "lo2s-metrics",
        "METRICS",
        "set the metrics for the lo2s monitoring process, use lo2s --list-metrics to see available metrics",
        1, 0, _lo2s_metrics_cb
    },
    {
        // set lo2s metrics
        "lo2s-metrics-frequency",
        "FREQUENCY_IN_HZ",
        "set the frequency of the metrics for the lo2s monitoring process, use lo2s --list-metrics to see available metrics",
        1, 0, _lo2s_metrics_frequency_cb
    },
    {
        // set lo2s metrics
        "lo2s-standard-metrics",
        NULL,
        "enables standard metrics for the lo2s monitoring process",
        0, 0, _lo2s_standard_metrics_cb
    },
    {
        // set lo2s metrics
        "lo2s-io",
        NULL,
        "enables IO-monitoring for the lo2s monitoring process",
        0, 0, _lo2s_io_cb
    },
    SPANK_OPTIONS_TABLE_END
};

// pid of the lo2s child, only touched by the daemon and its signal handler
static volatile sig_atomic_t _lo2s_child_pid = 0;

// forward termination signals to lo2s, so the daemon can stay its parent and
// report how it exited
static void _lo2s_forward_signal(int sig) {
    pid_t pid = (pid_t)_lo2s_child_pid;
    if (pid > 0) {
        int saved_errno = errno;
        kill(pid, sig);
        errno = saved_errno;
    }
}

static const char *_lo2s_timestamp(char *buf, size_t len) {
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (strftime(buf, len, "%Y-%m-%dT%H:%M:%S", &tmv) == 0) {
        snprintf(buf, len, "?");
    }
    return buf;
}

// read a NUL-terminated string from the child's address space; the daemon runs
// as root, so /proc/<pid>/mem is accessible even though the job user cannot
// read it
static void _lo2s_read_string(pid_t pid, unsigned long addr, char *buf, size_t len) {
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

// diagnostic heartbeat: what is lo2s doing while we wait for it?
static void _lo2s_log_proc_state(pid_t pid) {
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

    // name the file of a blocking open/openat/stat, so a hung filesystem can be
    // identified without root on the node
    long nr = -1;
    unsigned long a1 = 0, a2 = 0;
    if (sscanf(syscall, "%ld %lx %lx", &nr, &a1, &a2) >= 2) {
        unsigned long path_addr = 0;
        if (nr == 257) {        // openat(dirfd, path, flags, mode)
            path_addr = a2;
        } else if (nr == 2) {   // open(path, flags, mode)
            path_addr = a1;
        } else if (nr == 262) { // newfstatat(dirfd, path, statbuf, flags)
            path_addr = a2;
        } else if (nr == 4) {   // stat(path, statbuf)
            path_addr = a1;
        }
        if (path_addr) {
            char target[512];
            _lo2s_read_string(pid, path_addr, target, sizeof(target));
            dprintf(STDERR_FILENO, "lo2d_daemon: heartbeat: syscall path = \"%s\"\n", target);
        }
    }
}

// kernel stack of the main thread; only readable as root, which the daemon is
static void _lo2s_log_kernel_stack(pid_t pid) {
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

static void _lo2s_log_fds(pid_t pid) {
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

static int lo2d_daemon(int job_id, char pipe_path_read[1024]) {

    OPEN_LOG(LO2D_DEBUG_PATH, job_id, 0, 0, -1);

    // tokenize the arguments and store them in an array
    char buffer[1024];
    // read exactly one line from the pipe file, which should contain the arguments for lo2s
    // initially there might not be anyone who writes to the file, so we will have to wait for an event.
    ssize_t total_bytes_read=0;
    int max_iterations=1000; // wait for 10 seconds max
    int iterations=0;
    ssize_t bytes_read=0;

    int pipe_fd=open(pipe_path_read, O_RDONLY);
    // read from the pipe file, which should contain the arguments for lo2s until we read "\n"
    do {
        bytes_read = read(pipe_fd, &buffer[total_bytes_read], sizeof(buffer) - 1-total_bytes_read);
        LOG("lo2d_daemon: Read bytes: %zd\n", bytes_read);
        if (bytes_read <= 0) {
                struct timespec ts;
                ts.tv_sec = 0;           // Seconds
                ts.tv_nsec = 100000000;  // Nanoseconds (100ms)

                int x=0;
                // Sleep for the specified time
                while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
                    // If interrupted by a signal, continue sleeping for the remaining time
                    if ( (x++)%200 == 0)
                        LOG("Sleep interrupted\n");
                }
        }
        iterations++;
        if (iterations >= max_iterations) {
            LOG("lo2d_daemon: Timeout while reading from pipe file\n");
            char pid_file_cleanup[1024];
            snprintf(pid_file_cleanup, sizeof(pid_file_cleanup), _lo2s_cfg_pid_path_template, job_id);
            unlink(pid_file_cleanup);
            LOG("lo2d_daemon: Cleaning up PID file\n");
            CLOSE_LOG();
            exit(1);
        }
        if (bytes_read > 0) {
            total_bytes_read += bytes_read;
        }
        LOG("lo2d_daemon: Total bytes read: %zd, current: %s\n", total_bytes_read, buffer);
    } while (total_bytes_read == 0 || buffer[total_bytes_read - 1] != '\n');

    LOG("lo2d_daemon: Finished reading from pipe file, total bytes read: %zd\n", total_bytes_read);

    if (total_bytes_read <= 0) {
        LOG("lo2d_daemon: Failed to read from pipe file\n");
        CLOSE_LOG();
        exit(1);
    }
    strchr(buffer, '\n')[0] = '\0'; // replace newline with null terminator
 
    buffer[total_bytes_read] = '\0';

    if (strcmp(buffer, "CANCEL") == 0) {
        LOG("lo2d_daemon: CANCELLING lo2s\n");
        // Clean up the PID file
        LOG("lo2d_daemon: Cleaning up PID file\n");
        char pid_file_cleanup[1024];
        snprintf(pid_file_cleanup, sizeof(pid_file_cleanup), _lo2s_cfg_pid_path_template, job_id);
        unlink(pid_file_cleanup);
        CLOSE_LOG();
        exit(0);
    }

    // we do not need the pipe any longer
    close(pipe_fd);

    // unlink the pipe file, so that the lo2s daemon will exit when the job ends
    if (unlink(pipe_path_read) != 0) {
        LOG("lo2d_daemon: failed to unlink pipe file %s\n", pipe_path_read);
        CLOSE_LOG();
        exit(1);
    }
    
    char *argv[1024];
    int argc = 0;
    // if GDB is defined, we will use GDB to write the reason for a crash to the log file, so that we can debug it later. We will use the --args option to pass the arguments to lo2s, so that GDB can start lo2s with the correct arguments.
    // GDB should always return 0, so that the job does not fail if GDB is not installed. We will use the --batch option to run GDB in batch mode, so that it does not wait for user input. We will use the --ex option to run a command after starting GDB, which will be "run" to start lo2s. We will use the --ex option again to run a command after lo2s exits, which will be "bt" to print the backtrace of the crash. We will use the --ex option again to run a command after printing the backtrace, which will be "quit" to exit GDB.

    argv[argc++] = _lo2s_cfg_path;
    char *token = strtok(buffer, " ");
    while (token != NULL) {
        argv[argc++] = token;
        token = strtok(NULL, " ");
    }
    argv[argc] = NULL;

    LOG("lo2d_daemon: Finished tokenizing arguments\n");

    // Validate arguments against the expected schema. The FIFO is owned by
    // the job user, who could write arbitrary content between prolog and
    // init_post_opt. We only accept the exact set of flags that
    // init_post_opt constructs.
    (void)lo2s_args_error_str; // referenced only from LOG() in debug builds
    lo2s_args_error_t arg_err;
    if (lo2s_args_validate((const char *const *)(argv + 1), argc - 1, &arg_err) != 0) {
        LOG("lo2d_daemon: Argument validation failed: %s\n", lo2s_args_error_str(arg_err));
        for (int i = 0; i < argc; i++) {
            LOG("lo2d_daemon:   argv[%d] = %s\n", i, argv[i]);
        }
        CLOSE_LOG();
        exit(1);
    }

    LOG("lo2d_daemon: Arguments validated, starting lo2s daemon:\n");
    for (int i = 0; i < argc; i++) {
        LOG("lo2d_daemon: argv[%d] = %s\n", i, argv[i]);
    }

    // Put the lo2s log next to the trace: node-local /tmp does not survive the
    // job (private tmpfs or cleanup), which made the log vanish exactly when it
    // was needed. Fall back to /tmp if the trace directory is not writable.
    char lo2s_log_path[4096] = {0};
    for (int i = 0; i + 1 < argc; i++) {
        if (strcmp(argv[i], "-o") == 0) {
            if (snprintf(lo2s_log_path, sizeof(lo2s_log_path), "%s/lo2s.log", argv[i + 1]) >=
                (int)sizeof(lo2s_log_path)) {
                lo2s_log_path[0] = '\0';
            }
            break;
        }
    }
    if (lo2s_log_path[0] == '\0') {
        snprintf(lo2s_log_path, sizeof(lo2s_log_path), LO2S_STDOUT_LOG_PATH, job_id);
    }
    int lo2s_out = open(lo2s_log_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0666);
    if (lo2s_out != -1) {
        // unfiltered by umask: the log is meant to be readable/writable by all
        if (fchmod(lo2s_out, 0666) != 0) { /* best effort */ }
        char trace_dir[4096];
        snprintf(trace_dir, sizeof(trace_dir), "%s", lo2s_log_path);
        char *slash = strrchr(trace_dir, '/');
        if (slash) {
            *slash = '\0';
            struct stat st;
            if (stat(trace_dir, &st) == 0) {
                int chown_rc = chown(lo2s_log_path, st.st_uid, st.st_gid);
                (void)chown_rc;
            }
        }
    } else {
        lo2s_out = open("/dev/null", O_WRONLY);
    }
    if (lo2s_out != -1) {
        dup2(lo2s_out, STDOUT_FILENO);
        dup2(lo2s_out, STDERR_FILENO);
        if (lo2s_out > 2) close(lo2s_out);
    }
    LOG("lo2d_daemon: lo2s log is %s\n", lo2s_log_path);

    // Find the job cgroup and create a lo2s_daemon sub-cgroup inside it.
    // This way lo2s shares the job's resource allocation (cpuset, memory)
    // and is killed when the job ends. The SPANK epilog sends SIGINT for
    // graceful shutdown before the cgroup is removed.
    LOG("lo2d_daemon: Trying to find cgroup for job %d\n", job_id);

    char cgroup_path[3072] = {0};
    char cmd[4096];
    snprintf(cmd, sizeof(cmd), "/usr/bin/find %s -name 'job_%d' | head -n 1", _lo2s_cfg_cgroup_folder, job_id);
    FILE *fp = popen(cmd, "r");
    if (fp) {
        if (fgets(cgroup_path, sizeof(cgroup_path), fp) != NULL) {
            cgroup_path[strcspn(cgroup_path, "\n")] = 0;
            LOG("lo2d_daemon: Found cgroup path: %s\n", cgroup_path);
        } else {
            LOG("lo2d_daemon: Failed to find cgroup for job %d\n", job_id);
            CLOSE_LOG();
            exit(1);
        }
        pclose(fp);
    } else {
        LOG("lo2d_daemon: Failed to execute command to find cgroup for job %d\n", job_id);
        CLOSE_LOG();
        return -1;
    }

    // Create a sub-cgroup inside the job cgroup so lo2s shares the job's
    // resource allocation and is killed when the job ends.
    // e.g. /sys/fs/cgroup/system.slice/slurmstepd.scope/job_12345/lo2s_daemon
    char lo2s_cgroup_path[3072 + 16];
    snprintf(lo2s_cgroup_path, sizeof(lo2s_cgroup_path), "%s/lo2s_daemon", cgroup_path);
    if (mkdir(lo2s_cgroup_path, 0755) != 0) {
        LOG("lo2d_daemon: Failed to create cgroup %s (errno=%d)\n", lo2s_cgroup_path, errno);
        CLOSE_LOG();
        return -1;
    }
    LOG("lo2d_daemon: Created cgroup %s\n", lo2s_cgroup_path);

    // Move the daemon into the cgroup
    char cgroup_procs_path[3072 + 32];
    snprintf(cgroup_procs_path, sizeof(cgroup_procs_path), "%s/cgroup.procs", lo2s_cgroup_path);
    FILE *cgroup_procs_file = fopen(cgroup_procs_path, "w");
    if (!cgroup_procs_file) {
        LOG("lo2d_daemon: Failed to open cgroup.procs file %s\n", cgroup_procs_path);
        CLOSE_LOG();
        return -1;
    }
    fprintf(cgroup_procs_file, "%d\n", getpid());
    fclose(cgroup_procs_file);
    LOG("lo2d_daemon: Moved daemon into sibling cgroup %s\n", lo2s_cgroup_path);

    // distinguish the supervisor from slurmd in ps
    prctl(PR_SET_NAME, "spank_lo2s", 0, 0, 0);
    // process group leader, so that a signal to -pid reaches lo2s as well
    if (setpgid(0, 0) != 0) {
        LOG("lo2d_daemon: setpgid failed (errno=%d)\n", errno);
    }


#ifdef GDB
    // stdout/stderr already go to LO2S_STDOUT_LOG_PATH (see slurm_spank_job_prolog)
    // core dump in /tmp, so that we can debug it later
    chdir("/tmp");
    // no gdb needed, set RLIMIT_CORE to unlimited, so that we can get a core dump if lo2s crashes
    struct rlimit core_limit;
    core_limit.rlim_cur = RLIM_INFINITY;
    core_limit.rlim_max = RLIM_INFINITY;
    if (setrlimit(RLIMIT_CORE, &core_limit) != 0) {
        LOG("lo2d_daemon: Failed to set RLIMIT_CORE to unlimited\n");
        CLOSE_LOG();
        return -1;
    }
#endif // ifdef GDB

    // record the exact invocation in the lo2s log before handing over
    char ts_start[32];
    dprintf(STDERR_FILENO, "lo2d_daemon: starting lo2s at %s\n",
            _lo2s_timestamp(ts_start, sizeof(ts_start)));
    for (int i = 0; i < argc; i++) {
        dprintf(STDERR_FILENO, "argv[%d] = %s\n", i, argv[i]);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = _lo2s_forward_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    // Stay the parent of lo2s instead of exec'ing it: we then know whether it
    // exited, crashed or is still alive, and can report that in its log. The
    // daemon stays in the lo2s_daemon cgroup, so the epilog still finds us.
    pid_t lo2s_child = fork();
    if (lo2s_child == 0) {
        execv(_lo2s_cfg_path, argv);
        dprintf(STDERR_FILENO, "lo2d_daemon: execv(%s) failed: %s\n", _lo2s_cfg_path, strerror(errno));
        _exit(127);
    }
    if (lo2s_child < 0) {
        dprintf(STDERR_FILENO, "lo2d_daemon: fork failed: %s\n", strerror(errno));
        LOG("lo2d_daemon: fork failed (errno=%d)\n", errno);
        CLOSE_LOG();
        return -1;
    }
    _lo2s_child_pid = (sig_atomic_t)lo2s_child;
    dprintf(STDERR_FILENO, "lo2d_daemon: lo2s running as pid %d\n", (int)lo2s_child);

    // Do not wait blindly: report what lo2s is doing while it runs, so a stuck
    // or silent lo2s can be diagnosed from its log.
    int status = 0;
    pid_t waiter;
    int waited = 0;
    for (;;) {
        waiter = waitpid(lo2s_child, &status, WNOHANG);
        if (waiter != 0) {
            if (waiter < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        usleep(1000 * 1000);
        waited++;
        if (waited % 30 == 0) {
            _lo2s_log_proc_state(lo2s_child);
        }
        if (waited == 30 || waited % 300 == 0) {
            _lo2s_log_kernel_stack(lo2s_child);
        }
        if (waited == 10 || waited % 300 == 0) {
            _lo2s_log_fds(lo2s_child);
        }
    }

    char ts[32];
    if (waiter < 0) {
        dprintf(STDERR_FILENO, "lo2d_daemon: waitpid failed: %s\n", strerror(errno));
    } else if (WIFEXITED(status)) {
        dprintf(STDERR_FILENO, "lo2d_daemon: lo2s exited with status %d at %s\n",
                WEXITSTATUS(status), _lo2s_timestamp(ts, sizeof(ts)));
    } else if (WIFSIGNALED(status)) {
        dprintf(STDERR_FILENO, "lo2d_daemon: lo2s terminated by signal %d (%s) at %s\n",
                WTERMSIG(status), strsignal(WTERMSIG(status)), _lo2s_timestamp(ts, sizeof(ts)));
    }
    fflush(NULL);
    _lo2s_child_pid = 0;

    LOG("lo2d_daemon: lo2s finished, status=%d\n", status);
    CLOSE_LOG();
    return 0;
}

// create all missing directories of path (like mkdir -p)
static int mkdir_p(const char *path, mode_t mode) {
    char tmp[4096];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
            return -1;
        }
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int slurm_spank_init(spank_t sp, int ac, char **av) {
    struct spank_option* o = &all_spank_options[0];
    while (o->name) {
        spank_option_register(sp, o);
        o++;
    }
    return ESPANK_SUCCESS;
}



int slurm_spank_job_prolog(spank_t sp, int ac, char **av) {
    char hostname[1024];
    gethostname(hostname,sizeof(hostname));
    
    int jid, uid, gid, stepid;
    spank_get_item(sp, S_JOB_UID, &uid);
    spank_get_item(sp, S_JOB_GID, &gid);
    spank_get_item(sp, S_JOB_ID, &jid);
    spank_get_item(sp, S_JOB_STEPID, &stepid);

    int context = spank_context();

    OPEN_LOG(LO2S_PROLOG_DEBUG_PATH, jid, stepid, 0, ESPANK_SUCCESS);
    
    LOG( "SPANK init: job %d.%d (user: %d, group: %d) in context %d, pid/ppid=%d/%d\n", jid, stepid, uid, gid, context, getpid(), getppid());
    LOG("SPANK init: lo2s path: %s\n", _lo2s_trace_path);

    // check if _lo2s_path exists, if not log and return
    if (access(_lo2s_cfg_path, F_OK) != 0) {
        LOG("SPANK plugin lo2s: lo2s binary %s does not exist, skipping\n", _lo2s_cfg_path);
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing if lo2s binary does not exist
    }

    if (context == S_CTX_LOCAL) {
        LOG("SPANK init: In local context, skipping pid/ppid: %d/%d\n", getpid(), getppid());
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing in local context
    }
    if (context != S_CTX_JOB_SCRIPT) {
        LOG("SPANK init: Not in remote context, but in context %d, skipping\n", context);
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing in remote context
    }

    LOG("SPANK job prolog: Starting lo2s daemon for job %d.%d (user: %d, group: %d), pid/ppid: %d/%d\n", jid, stepid, uid, gid, getpid(), getppid());

    // if it does not exist, create a file in /tmp/spank_lo2s_<jobid> and /tmp/spank_lo2s_<jobid>_ret for later pipe communication with the lo2s daemon
    // the lo2s daemon will read the arguments from the file /tmp/spank_lo2s_<jobid> and write the return value to /tmp/spank_lo2s_<jobid>_ret
    char pipe_path_read[1024];
    snprintf(pipe_path_read, sizeof(pipe_path_read), _lo2s_cfg_comm_path_template, jid);
    if (access(pipe_path_read, F_OK) != 0) {
        // this will be a FIFO pipe, so we will use mkfifo to create it
        // 0600 owned by the job user: init_post_opt (S_CTX_REMOTE) runs as
        // the job user and needs write access. The daemon runs as root and
        // bypasses permission checks. Other local users cannot write to it,
        // preventing CANCEL injection or malicious argument injection.
        int fifo_ok = mkfifo(pipe_path_read, 0600);
        if (fifo_ok == -1) {
            LOG("SPANK job prolog: failed to create pipe file %s\n", pipe_path_read);
            CLOSE_LOG();
            return ESPANK_SUCCESS;
        }
        if (chown(pipe_path_read, uid, gid) != 0) {
            LOG("SPANK job prolog: failed to chown pipe file %s to %d:%d\n", pipe_path_read, uid, gid);
            unlink(pipe_path_read);
            CLOSE_LOG();
            return ESPANK_SUCCESS;
        }
        LOG( "SPANK job prolog: created pipe file %s (uid=%d gid=%d)\n", pipe_path_read, uid, gid);
    } else {
        // FIFO already exists. This is a rare edge case: slurm_spank_job_prolog
        // is called exactly once per job, so a pre-existing FIFO can only mean
        // that Slurm recycled this job ID and the previous job's epilog failed
        // to clean up (e.g. node crash, OOM kill of slurmstepd, or the daemon
        // was still in its 10s read-timeout when the node went down).
        // We do NOT start a fresh daemon here — the job will simply run without
        // lo2s monitoring. The epilog will clean up the stale artifacts.
        LOG( "SPANK job prolog: pipe file %s already exists (stale state from previous job?), skipping daemon start\n", pipe_path_read);
        CLOSE_LOG();
        return ESPANK_SUCCESS;
    }
    CLOSE_LOG();
    // now that we have the pipe file, we can start the lo2s daemon in the background and pass the pipe file path to it
    int intermediate_child = fork();
    if (intermediate_child == 0) {
        // Redirect stdin/stdout/stderr to /dev/null otherwise this will hang.
        // The lo2s log is opened later by the daemon, once the output path from
        // the job options is known (see lo2d_daemon()).
        int devnull = open("/dev/null", O_RDWR);
        if (devnull != -1) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        int max_fd = sysconf(_SC_OPEN_MAX);
        for (int fd = 3; fd < max_fd; fd++)
            close(fd);

        // we will use setsid() to create a new session and detach from the controlling terminal
        setsid();
        int grandchild_pid = fork();
        if (grandchild_pid < 0) {
            exit(1);
        } else if (grandchild_pid > 0) {

            // Write our PID to a well-known file IMMEDIATELY, before blocking on the FIFO.
            // This allows the epilog to find and kill us even if we never receive a message.
            char pid_file[1024];
            snprintf(pid_file, sizeof(pid_file), _lo2s_cfg_pid_path_template, jid);
            FILE *pf = fopen(pid_file, "w");
            if (pf) {
                fprintf(pf, "%d\n", grandchild_pid);
                fclose(pf);
            }
            // intermediate child: exit, so that the grandchild is adopted by init and becomes a daemon
            exit(0);
        }
        // child process: start lo2s waiter
        //execl("/usr/bin/sleep", "sleep", "5", NULL);
        lo2d_daemon(jid, pipe_path_read);
        exit(0);
    } else if (intermediate_child > 0) {
        int status;
        // wait until child has created the pid file
        waitpid(intermediate_child, &status, 0); 
        // parent process: continue
//        LOG("SPANK job prolog: started lo2s daemon with PID %d\n", daemon_pid);
    } else {
        // fork failed: remove the FIFO we just created so we don't leave
        // an orphan FIFO with no reader (which would cause init_post_opt
        // to skip via ENXIO, but it's cleaner to not have it at all).
        LOG("SPANK job prolog: failed to fork lo2s daemon, removing pipe file\n");
        unlink(pipe_path_read);
    }
//    LOG( "prolog success\n");

    slurm_error("slurm_spank_prolog: Done");
    return ESPANK_SUCCESS;
}

int slurm_spank_init_post_opt(spank_t sp, int ac, char **av) {


    int uid, gid, jid, stepid;
    spank_get_item(sp, S_JOB_UID, &uid);
    spank_get_item(sp, S_JOB_GID, &gid);
    spank_get_item(sp, S_JOB_ID, &jid);
    spank_get_item(sp, S_JOB_STEPID, &stepid);
    int context = spank_context();

    OPEN_LOG(LO2S_INIT_POST_OPT_DEBUG_PATH, jid, stepid, context, ESPANK_SUCCESS);

    // Check the SPANK context
    if (context != S_CTX_REMOTE) {
        LOG("SPANK init post opt: Not in remote context, but in context %d, skipping\n", context);
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing in remote context
    }

    if (stepid != 0) {
        LOG("SPANK init post opt: Step ID %d, skipping\n", stepid);
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing in step context
    }

    // check if _lo2s_path exists, if not log and return
    if (access(_lo2s_cfg_path, F_OK) != 0) {
        LOG("SPANK plugin lo2s: lo2s binary %s does not exist, skipping\n", _lo2s_cfg_path);
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing if lo2s binary does not exist
    }

    // open the pipe to the daemon and write the lo2s options to it
    char pipe_path_write[1024];
    snprintf(pipe_path_write, sizeof(pipe_path_write), _lo2s_cfg_comm_path_template, jid);
    // if file does not exist, log and return
    if (access(pipe_path_write, F_OK) != 0) {
        LOG("SPANK plugin lo2s: Pipe file %s does not exist, skipping\n", pipe_path_write);
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing if pipe file does not exist
    }


    // check if uid is the uid of this process, if not, we are in a different context and should not start the daemon
/*    if (uid != getuid()) {
        LOG("SPANK plugin lo2s: User of job %d is not the owner of the current process %d", uid, getuid());
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing in other contexts
    }*/
    slurm_error("slurm_spank_init_post_opt: In remote context, starting lo2s daemon for job %d.%d (user: %d, group: %d), pid/ppid: %d/%d\n", jid, stepid, uid, gid, getpid(), getppid());

    
    LOG( "SPANK init_post_opt: lo2s path: %s\n", _lo2s_trace_path);
    LOG( "SPANK plugin lo2s: Is User %d allowed to write to lo2s output path %s?", uid, _lo2s_trace_path);

    // if lo2s is not activated, we will send a CANCEL message to the daemon to stop it from writing to disk
    if (strlen(_lo2s_trace_path) == 0) {
        LOG("SPANK plugin lo2s: No output path set, sending CANCEL to daemon\n");
        FILE *pipe_file = open_fifo_for_write(pipe_path_write);
        if (!pipe_file) {
            LOG("SPANK plugin lo2s: No reader on pipe file %s (daemon gone), skipping CANCEL\n", pipe_path_write);
            CLOSE_LOG();
            return ESPANK_SUCCESS; // Do nothing if no path is set
        }
        fprintf(pipe_file, "CANCEL\n");
        fclose(pipe_file);
        return ESPANK_SUCCESS; // Do nothing if no path is set
    }


    // check if user is allowed to write to _lo2s_path, if not send an empty line to lo2s daemon to disable writing to disk
    if (strlen(_lo2s_trace_path) > 0) {
        // check whether uid is allowed to write to _lo2s_path, if not, disable writing to disk. Taht is not getuid() but the uid of the job, which is passed to us by spank_get_item
        // We need to check the permissions of the directory, not the file itself
        int access_result = check_access(uid, gid, _lo2s_trace_path, log_file);
        if (access_result != 1) {
            if (access_result == -1) {
                LOG("SPANK plugin lo2s: Output path %s does not exist, disabling writing to disk", _lo2s_trace_path);
                slurm_error("SPANK plugin lo2s: Output path %s does not exist, disabling writing to disk", _lo2s_trace_path);
            } else {
                LOG("SPANK plugin lo2s: User %d is not allowed to write to lo2s output path %s, disabling writing to disk", uid, _lo2s_trace_path);
                slurm_error("SPANK plugin lo2s: User %d is not allowed to write to lo2s output path %s, disabling writing to disk", uid, _lo2s_trace_path);
            }
            _lo2s_trace_path[0] = '\0';
        }
    }

    LOG("Access check done, writing to path %s\n", _lo2s_trace_path);
    if (strlen(_lo2s_trace_path) == 0) {
        // Path was cleared due to access denial — send CANCEL so the daemon
        // exits immediately instead of waiting out its 10s read timeout.
        LOG("SPANK plugin lo2s: Output path cleared (access denied), sending CANCEL to daemon\n");
        FILE *pipe_file = open_fifo_for_write(pipe_path_write);
        if (!pipe_file) {
            LOG("SPANK plugin lo2s: No reader on pipe file %s (daemon gone), skipping CANCEL\n", pipe_path_write);
            CLOSE_LOG();
            return ESPANK_SUCCESS;
        }
        fprintf(pipe_file, "CANCEL\n");
        fclose(pipe_file);
        CLOSE_LOG();
        return ESPANK_SUCCESS;
    }

    LOG("Next steps\n");

    LOG("SPANK plugin lo2s:Correct output path used");
    LOG("SPANK plugin lo2s:SPANK init post opt in remote context\n");
    LOG("SPANK plugin lo2s:SPANK init post opt PID/PPID: %d/%d\n", getpid(), getppid());
    LOG("SPANK plugin lo2s:SPANK init post opt job info: uid=%d, gid=%d, jid=%d, stepid=%d\n", uid, gid, jid, stepid);

    // this is a FIFO file, we want to write to it. it is already created in the job prolog, so we can just open it for writing.
    // Use a non-blocking open so we do not hang if the daemon already exited (no reader).
    FILE *pipe_file = open_fifo_for_write(pipe_path_write);
    if (!pipe_file) {
        LOG("SPANK plugin lo2s: No reader on pipe file %s (daemon gone), skipping\n", pipe_path_write);
        CLOSE_LOG();
        return ESPANK_SUCCESS;
    }

    LOG( "And further on\n");

    char cgroup_path[3072] = {0};
    char cmd[4096];
    snprintf(cmd, sizeof(cmd), "/usr/bin/find %s -name 'job_%d' | head -n 1", _lo2s_cfg_cgroup_folder, jid);
    FILE *fp = popen(cmd, "r");
    if (fp) {
        if (fgets(cgroup_path, sizeof(cgroup_path), fp) != NULL) {
            cgroup_path[strcspn(cgroup_path, "\n")] = 0;
        }
        pclose(fp);
    }
    if (!cgroup_path[0]) {
        LOG("SPANK plugin lo2s: failed to find cgroup for job %d\n", jid);
        fclose(pipe_file);
        CLOSE_LOG();
        return ESPANK_SUCCESS;
    }

    LOG( "cgroup path: %s\n", cgroup_path);


    char hostname[1024];
    char buffer[8192];
    gethostname(hostname, sizeof(hostname));

    LOG( "hostname: %s\n", hostname);

    // OTF2 only creates the final archive directory itself, not the per-job
    // output tree, so create "$path/$jid/$hostname" here (we run as root) and
    // hand it to the job user.
    char job_dir[4096];
    char out_dir[4096];
    int n = snprintf(job_dir, sizeof(job_dir), "%s/%d", _lo2s_trace_path, jid);
    if (n < 0 || n >= (int)sizeof(job_dir) ||
        (n = snprintf(out_dir, sizeof(out_dir), "%s/%s", job_dir, hostname)) < 0 ||
        n >= (int)sizeof(out_dir)) {
        LOG("SPANK plugin lo2s: output path for job %d is too long\n", jid);
        slurm_error("spank_lo2s: output path for job %d is too long, disabling lo2s", jid);
        fprintf(pipe_file, "CANCEL\n");
        fclose(pipe_file);
        CLOSE_LOG();
        return ESPANK_SUCCESS;
    }
    if (mkdir_p(out_dir, 0755) != 0) {
        LOG("SPANK plugin lo2s: cannot create output dir %s (errno=%d)\n", out_dir, errno);
        slurm_error("spank_lo2s: cannot create lo2s output dir %s (%s), disabling lo2s", out_dir, strerror(errno));
        fprintf(pipe_file, "CANCEL\n");
        fclose(pipe_file);
        CLOSE_LOG();
        return ESPANK_SUCCESS;
    }
    if (chown(job_dir, uid, gid) != 0) {
        LOG("SPANK plugin lo2s: chown of %s to %d:%d failed (errno=%d)\n", job_dir, uid, gid, errno);
    }
    if (chown(out_dir, uid, gid) != 0) {
        LOG("SPANK plugin lo2s: chown of %s to %d:%d failed (errno=%d)\n", out_dir, uid, gid, errno);
    }

    // Parent process: Write the lo2s options to the pipe
    // we will write "--verbose -A --cgroup %s -o $_lo2s_path/$jid/$hostname" to the pipe and ignore _lo2s_args
    // no -q: lo2s output goes to LO2S_STDOUT_LOG_PATH, and its info messages
    // ("Using trace directory: ...") are exactly what is needed to debug a
    // missing trace
    snprintf(buffer, sizeof(buffer), "-A --dwarf full --cgroup %s -o %s/%d/%s", cgroup_path, _lo2s_trace_path, jid, hostname);

    if (strlen(_lo2s_event) > 0) {
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), " -e %s", _lo2s_event);
    } else {
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), " -e %s", "cpu-cycles");
    }
    if (_lo2s_event_rate > 0) {
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), " -c %d", _lo2s_event_rate);
    }
    // maybe we have multiple metrics comma separated, so we will add each of them with -E to the command line, so that lo2s can parse them correctly
    if (strlen(_lo2s_metrics) > 0) {
        // Split the metrics by comma and add each one with -E
        char *token = strtok(_lo2s_metrics, ",");
        while (token != NULL) {
            snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), " -E %s", token);
            token = strtok(NULL, ",");
        }
    }
    if (_lo2s_metrics_frequency > 0) {
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), " --metric-frequency %d", _lo2s_metrics_frequency);
    }
    if (_lo2s_standard_metrics > 0) {
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), " --standard-metrics");
    }
    if (_lo2s_io > 0) {
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), " --posix-io");
    }

    fprintf(pipe_file, "%s\n", buffer);

    LOG( "sent options: %s (%zu bytes)\n", buffer, strlen(buffer));

    fclose(pipe_file);

    // write trac output path to _lo2s_cfg_output_path_template
    snprintf(buffer, sizeof(buffer), _lo2s_cfg_output_path_template, jid);
    FILE *output_path_file = fopen(buffer, "w");
    if (!output_path_file) {
        LOG("SPANK plugin lo2s: Failed to open output path file %s", buffer);
        CLOSE_LOG();
        return ESPANK_SUCCESS;
    }
    fprintf(output_path_file, "%s/%d\n", _lo2s_trace_path, jid);
    fclose(output_path_file);

    slurm_error("slurm_spank_init_post_opt: Done");

    CLOSE_LOG();
    return ESPANK_SUCCESS;
}

int cleanup(spank_t sp, char * exit_function) {
    char hostname[1024];
    gethostname(hostname,sizeof(hostname));
    
    int jid, uid, gid, stepid;
    spank_get_item(sp, S_JOB_UID, &uid);
    spank_get_item(sp, S_JOB_GID, &gid);
    spank_get_item(sp, S_JOB_ID, &jid);
    spank_get_item(sp, S_JOB_STEPID, &stepid);
    int context = spank_context();

    OPEN_LOG(LO2S_EPILOG_DEBUG_PATH, jid, stepid, context, ESPANK_SUCCESS);

    // check if _lo2s_path exists, if not log and return
    if (access(_lo2s_cfg_path, F_OK) != 0) {
        LOG("%s: SPANK plugin lo2s: lo2s binary %s does not exist, skipping\n", exit_function, _lo2s_cfg_path);
        CLOSE_LOG();
        return ESPANK_SUCCESS; // Do nothing if lo2s binary does not exist
    }
    LOG("%s: lo2s path: %s\n", exit_function, _lo2s_trace_path);

    // Try to find the daemon PID: first from the cgroup, then from the PID file
    pid_t lo2s_pid = 0;
    char pid_file[3072];
    snprintf(pid_file, sizeof(pid_file), _lo2s_cfg_pid_path_template, jid);
    FILE *pf = fopen(pid_file, "r");
    if (pf) {
        char pid_str[16];
        if (fgets(pid_str, sizeof(pid_str), pf) != NULL) {
            lo2s_pid = (pid_t)strtol(pid_str, NULL, 10);
            if (lo2s_pid > 0) {
                LOG("%s: Found lo2s daemon PID %d in PID file %s\n", exit_function, lo2s_pid, pid_file);
            }
        }
        fclose(pf);
    }

    // unlink the pipe file, so that the lo2s daemon will exit
    char pipe_path_write[3072];
    snprintf(pipe_path_write, sizeof(pipe_path_write), _lo2s_cfg_comm_path_template, jid);
    // if the file exists, unlink it, otherwise log and continue
    if (access(pipe_path_write, F_OK) == 0) {     
        if (unlink(pipe_path_write) != 0) {
            LOG("%s: failed to unlink pipe file %s\n", exit_function, pipe_path_write);
        } else {
            LOG("%s: unlinked pipe file %s\n", exit_function, pipe_path_write);
        }
    } else {
        LOG("%s: pipe file %s does not exist\n", exit_function, pipe_path_write);
    }



    // got rid of files, now we will try to kill the daemon, if it exists.
    if (lo2s_pid > 0) {
        LOG("%s: Sending SIGINT to lo2s daemon PID %d\n", exit_function, lo2s_pid);
        // kill the lo2s daemon with SIGINT, so that it can clean up and exit gracefully
        if (kill(lo2s_pid, SIGINT) != 0) {
            LOG("%s: SIGINT to lo2s daemon PID %d failed (%d)\n", exit_function, lo2s_pid, errno);
        }

        // wait for the lo2s daemon to exit gracefully (building calling context
        // trees can take a while); timeout is configurable via LO2S_SHUTDOWN_TIMEOUT_MS
        int wait_time = 0;
        int max_wait_time = _lo2s_cfg_shutdown_timeout_ms / 100; // 100ms per iteration
        while (wait_time < max_wait_time) {
            if (kill(lo2s_pid, 0) != 0) {
                LOG("%s: lo2s daemon PID %d exited gracefully or we cannot signal it (%d)\n", exit_function, lo2s_pid, errno);
                break;
            }
            usleep(100*1000); // sleep for 100ms
            wait_time++;
        }
        if (wait_time >= max_wait_time) {
            LOG("%s: lo2s daemon PID %d did not exit gracefully, sending SIGKILL\n", exit_function, lo2s_pid);
            slurm_error("spank_lo2s: lo2s daemon (PID %d) did not exit within %d ms, sending SIGKILL. "
                        "Increase LO2S_SHUTDOWN_TIMEOUT_MS if lo2s is still writing trace data.",
                        lo2s_pid, _lo2s_cfg_shutdown_timeout_ms);
            if (kill(lo2s_pid, SIGKILL) != 0) {
                LOG("%s: failed to send SIGKILL to lo2s daemon PID %d\n", exit_function, lo2s_pid);
            }
            // the daemon is the process group leader, so this also takes down
            // a lo2s that ignored the forwarded SIGINT
            if (kill(-lo2s_pid, SIGKILL) != 0) {
                LOG("%s: failed to send SIGKILL to process group %d (errno=%d)\n",
                    exit_function, lo2s_pid, errno);
            }
        }
    } else {
        LOG("%s: No lo2s daemon PID found, skipping kill\n", exit_function);
    }


    LOG("%s: Cleaning up PID file %s\n", exit_function, pid_file);
    unlink(pid_file);

    // get the output path from the output path file
    char output_path_file[3072];
    snprintf(output_path_file, sizeof(output_path_file), _lo2s_cfg_output_path_template, jid);
    if (access(output_path_file, F_OK) == 0) {
        FILE *opf = fopen(output_path_file, "r");
        if (opf) {
            char output_path[3072];
            if (fgets(output_path, sizeof(output_path), opf) != NULL) {
                output_path[strcspn(output_path, "\n")] = 0;
                char buffer[4096];
                snprintf(buffer, sizeof(buffer), "%s/%s", output_path, hostname);
                LOG("%s: Changing ownership of lo2s output path %s to uid %d and gid %d\n", exit_function, output_path, uid, gid);
                // per host: recursive
                recursive_chown(uid, gid, buffer, log_file, 1);
                // overall not recursive (already done multiple times)
                recursive_chown(uid, gid, output_path, log_file, 0);

                // count the size of the output path, including all sub files and print size to LOG
                char du_cmd[4096];
                snprintf(du_cmd, sizeof(du_cmd), "du -sh %s", output_path);
                FILE *du_fp = popen(du_cmd, "r");
                if (du_fp) {
                    char du_output[1024];
                    if (fgets(du_output, sizeof(du_output), du_fp) != NULL) {
                        LOG("%s: Size of output path %s is %s", exit_function, output_path, du_output);
                    }
                    pclose(du_fp);
                }
            }
            fclose(opf);
        }
        // cleanup path file
        if (unlink(output_path_file) != 0) {
            LOG("%s: failed to unlink output path file %s\n", exit_function, output_path_file);
        } else {
            LOG("%s: unlinked output path file %s\n", exit_function, output_path_file);
        }
    } else {
        LOG("%s: output path file %s does not exist\n", exit_function, output_path_file);
    }


    // Clean up the lo2s_daemon sub-cgroup. Slurm's own rmdir of job_<id> fails
    // with EBUSY while this child exists, so the (now empty) job cgroup is
    // dropped below as well; otherwise empty job_<id> directories accumulate.
    char cgroup_path[3072] = {0};
    char cmd[4096];
    snprintf(cmd, sizeof(cmd), "/usr/bin/find %s -name 'job_%d' | head -n 1", _lo2s_cfg_cgroup_folder, jid);
    FILE *fp = popen(cmd, "r");
    if (fp) {
        if (fgets(cgroup_path, sizeof(cgroup_path), fp) != NULL) {
            cgroup_path[strcspn(cgroup_path, "\n")] = 0;
        }
        pclose(fp);
    }
    if (cgroup_path[0]) {
        char lo2s_cgroup_path[3072 + 16];
        snprintf(lo2s_cgroup_path, sizeof(lo2s_cgroup_path), "%s/lo2s_daemon", cgroup_path);

        // lo2s may still be exiting after SIGINT/SIGKILL, retry briefly
        int rc = -1;
        for (int i = 0; i < 20; i++) {
            rc = rmdir(lo2s_cgroup_path);
            if (rc == 0 || errno != EBUSY) {
                break;
            }
            usleep(100 * 1000);
        }
        if (rc == 0) {
            LOG("%s: Removed cgroup %s\n", exit_function, lo2s_cgroup_path);
        } else {
            LOG("%s: Cgroup %s not present or not empty (errno=%d)\n", exit_function, lo2s_cgroup_path, errno);
        }

        // Fails harmlessly if Slurm still owns/uses the cgroup or removed it
        // already; succeeds at the extern step exit, i.e. after Slurm gave up.
        if (rmdir(cgroup_path) == 0) {
            LOG("%s: Removed empty job cgroup %s\n", exit_function, cgroup_path);
        } else {
            LOG("%s: Job cgroup %s not removed (errno=%d)\n", exit_function, cgroup_path, errno);
        }
    } else {
        LOG("%s: cgroup for job %d not found, skipping cgroup cleanup\n", exit_function, jid);
    }
    CLOSE_LOG();
    return ESPANK_SUCCESS;

}

// we need this at the end of task exit for the extern task, which should be the last to end
int slurm_spank_exit(spank_t sp, int ac, char **av) {
#ifdef SLURM_EXTERN_CONT
    int jid, stepid;
    spank_get_item(sp, S_JOB_ID, &jid);
    spank_get_item(sp, S_JOB_STEPID, &stepid);
    if (stepid != SLURM_EXTERN_CONT) {
        return ESPANK_SUCCESS; // Do nothing in step context
    }

    return cleanup(sp, "slurm_spank_exit extern step");
#else
    // SLURM_EXTERN_CONT is not defined on this Slurm version; the job epilog
    // (slurm_spank_job_epilog) performs the cleanup instead.
    #pragma message "SLURM_EXTERN_CONT is not defined by this Slurm version; cleanup at extern step exit will be skipped (the job epilog performs cleanup instead)."
    (void)sp; (void)ac; (void)av;
    return ESPANK_SUCCESS;
#endif
}

int slurm_spank_job_epilog(spank_t sp, int ac, char **av) {
    
    return cleanup(sp, "slurm_spank_job_epilog");
}




static int check_access(uid_t uid, gid_t gid, const char *path, FILE* log_file) {
    struct stat st;

    LOG("Get stat\n");
    // Get the directory's metadata
    if (stat(path, &st) != 0) {
        perror("stat failed");
        return -1;
    }

    LOG("Check UID\n");
    // Check ownership — we need write+execute on the directory to create files in it
    if (st.st_uid == uid) {
        // Owner permissions
        if (st.st_mode & S_IWUSR && st.st_mode & S_IXUSR) {
            return 1; // Write and execute access
        }
    } else if (st.st_gid == gid) {
        // Group permissions
        if (st.st_mode & S_IWGRP && st.st_mode & S_IXGRP) {
            return 1; // Write and execute access
        }
    } else {
        // Other permissions
        if (st.st_mode & S_IWOTH && st.st_mode & S_IXOTH) {
            return 1; // Write and execute access
        }
    }
    LOG("No access\n");

    return 0; // No access
}


/**
 * changes ownership of a path with all its subdirectories and files recursively to the given uid and gid
 */
static int recursive_chown(uid_t uid, gid_t gid, char* path, FILE* log_file, int recursive){
    struct stat st;
    if (lstat(path, &st) != 0) {
        LOG("lstat failed on %s", path);
        return -1;
    }

    // Change ownership of the current path
    if (chown(path, uid, gid) != 0) {
        LOG("chown failed on %s", path);
        return -1;
    }

    // If it's a directory, recurse into it
    if (S_ISDIR(st.st_mode) && recursive) {
        LOG("Recursively changing ownership of %s\n", path);
        DIR *dir = opendir(path);
        if (!dir) {
            LOG("opendir failed on %s", path);
            return -1;
        }

        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            // Skip "." and ".."
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }

            // Construct the full path for the entry
            char full_path[4096];
            snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);

            // Recurse into the entry
            if (recursive_chown(uid, gid, full_path, log_file, recursive) != 0) {
                closedir(dir);
                return -1; // Propagate error
            }
        }
        closedir(dir);
    }
    return 0; // Success
}
