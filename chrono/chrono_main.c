#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // newlib (Cygwin 2.5) declares sigaction only with XSI
#endif
#include "chrono.h"
#include "chrono_wal.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h"
#include <psapi.h>
#else
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static void usage(const char *program)
{
    fprintf(stderr,
            "usage: %s run [--summary] [--filter START,EXIT,...] "
            "[--wal PATH] -- CMD [ARGS...]\n",
            program);
}

static int kind_from_name(const char *name, size_t len)
{
    for (uint16_t kind = 1; kind <= CHRONO_RESOURCE; kind++) {
        const char *known = chrono_kind_name(kind);
        if (strlen(known) == len && !strncmp(known, name, len))
            return kind;
    }
    return 0;
}

static bool parse_filter(const char *text, uint32_t *mask)
{
    if (!text || !*text || !mask)
        return false;
    if (!strcmp(text, "ALL")) {
        *mask = UINT32_MAX;
        return true;
    }
    uint32_t result = 0;
    const char *start = text;
    while (true) {
        const char *comma = strchr(start, ',');
        size_t len = comma ? (size_t)(comma - start) : strlen(start);
        int kind = kind_from_name(start, len);
        if (!kind)
            return false;
        result |= UINT32_C(1) << kind;
        if (!comma)
            break;
        start = comma + 1;
        if (!*start)
            return false;
    }
    *mask = result;
    return true;
}

#ifdef _WIN32
// Like time(1): Ctrl+C and Ctrl+Break reach the child (same console) while
// chrono keeps waiting, then reports. A handler, unlike SetConsoleCtrlHandler
// (NULL, TRUE), is not inherited by the child.
static BOOL WINAPI keep_waiting(DWORD event)
{
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}

// CreateProcess, not execvp: the command is searched as Windows does (the
// directory of chrono, the current one, system directories, then PATH, with
// .exe added). If it cannot start there is no child, so no events: only the
// error and the shell's 127 (not found) or 126 (not runnable).
static HANDLE start_child(char **argv, HANDLE job, DWORD *pid, int *status)
{
    DWORD error = 0;
    HANDLE process = os_create_process(argv, NULL, job, -1, -1, -1, 0, pid,
                                       &error);
    if (!process) {
        char text[256] = "";
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM |
                           FORMAT_MESSAGE_IGNORE_INSERTS,
                       NULL, error, 0, text, sizeof text, NULL);
        text[strcspn(text, "\r\n")] = 0;
        fprintf(stderr, "chrono: %s: %s\n", argv[0], text);
        *status = error == ERROR_FILE_NOT_FOUND ||
                          error == ERROR_PATH_NOT_FOUND
                      ? 127
                      : 126;
    }
    return process;
}
#else
static uint64_t timeval_ns(struct timeval time)
{
    if (time.tv_sec < 0 || time.tv_usec < 0)
        return 0;
    return (uint64_t)time.tv_sec * UINT64_C(1000000000) +
           (uint64_t)time.tv_usec * 1000u;
}

static uint64_t maxrss_bytes(long value)
{
    if (value <= 0)
        return 0;
#ifdef __APPLE__
    return (uint64_t)value;
#else
    return (uint64_t)value * 1024u;
#endif
}
#endif

int main(int argc, char **argv)
{
#ifdef _WIN32
    os_main_init(&argc, &argv);
#else
    // Started without stdin, stdout or stderr, the WAL could get their
    // number and take our output as data. Read-only: writes still fail.
    int fd;
    while ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) >= 0 && fd <= 2)
        ;
    if (fd > 2)
        close(fd);
#endif
    if (argc < 2 || !strcmp(argv[1], "--help") ||
        !strcmp(argv[1], "-h")) {
        usage(argv[0]);
        return argc < 2 ? 2 : 0;
    }
    if (strcmp(argv[1], "run")) {
        usage(argv[0]);
        return 2;
    }
    bool summary = false;
    uint32_t filter = UINT32_MAX;
    const char *wal_path = NULL;
    int command = 2;
    while (command < argc) {
        const char *arg = argv[command];
        if (!strcmp(arg, "--")) {
            command++;
            break;
        }
        if (arg[0] != '-' || !arg[1])
            break;
        if (!strcmp(arg, "--summary")) {
            summary = true;
            command++;
        } else if (!strcmp(arg, "--filter")) {
            if (command + 1 >= argc ||
                !parse_filter(argv[command + 1], &filter)) {
                usage(argv[0]);
                return 2;
            }
            command += 2;
        } else if (!strcmp(arg, "--wal")) {
            if (command + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            wal_path = argv[command + 1];
            command += 2;
        } else if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (command >= argc) {
        usage(argv[0]);
        return 2;
    }
    ChronoEvent storage[8];
    ChronoRing ring;
    if (!chrono_ring_init(&ring, storage, 8))
        return 1;
#ifdef _WIN32
    // The job collects CPU time of the child and everything it starts, as
    // RUSAGE_CHILDREN does for waited-for descendants.
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) {
        fprintf(stderr, "chrono: CreateJobObject failed (%lu)\n",
                (unsigned long)GetLastError());
        return 1;
    }
    SetConsoleCtrlHandler(keep_waiting, TRUE);
    uint64_t started = (uint64_t)time(NULL);
    uint64_t start = chrono_now_ns();
    DWORD pid = 0;
    int failed = 0;
    HANDLE process = start_child(&argv[command], job, &pid, &failed);
    if (!process) {
        CloseHandle(job);
        return failed;
    }
    if (!chrono_record(&ring, start, CHRONO_START, (uint32_t)pid, 0, 0, 0))
        return 1;
    DWORD exit_code = 0;
    if (WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(process, &exit_code)) {
        fprintf(stderr, "chrono: wait failed (%lu)\n",
                (unsigned long)GetLastError());
        return 1;
    }
    SetConsoleCtrlHandler(keep_waiting, FALSE);
    uint64_t finish = chrono_now_ns();
    // The full exit code: an NTSTATUS from a crash is not cut to 8 bits.
    uint64_t code = exit_code;
#else
    // Like time(1): a terminal ^C or ^\ stops the child; chrono still reports.
    // Ignored before fork, as system(3) does, so no signal lands in between.
    struct sigaction ignore, old_int, old_quit;
    memset(&ignore, 0, sizeof ignore);
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGINT, &ignore, &old_int);
    sigaction(SIGQUIT, &ignore, &old_quit);
    uint64_t started = (uint64_t)time(NULL);
    uint64_t start = chrono_now_ns();
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (!pid) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGQUIT, &old_quit, NULL);
        execvp(argv[command], &argv[command]);
        int error = errno;
        fprintf(stderr, "chrono: %s: %s\n", argv[command], strerror(error));
        _exit(error == ENOENT ? 127 : 126); // shell convention
    }
    if (!chrono_record(&ring, start, CHRONO_START, (uint32_t)pid, 0, 0, 0))
        return 1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR)
            continue;
        perror("waitpid");
        return 1;
    }
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGQUIT, &old_quit, NULL);
    uint64_t finish = chrono_now_ns();
    uint64_t code = 255;
    if (WIFEXITED(status))
        code = (uint64_t)WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        code = 128u + (uint64_t)WTERMSIG(status);
#endif
    uint64_t duration = finish >= start ? finish - start : 0;
    if (!chrono_record(&ring, finish, CHRONO_EXIT, (uint32_t)pid, code,
                       duration, 0))
        return 1;
#ifdef _WIN32
    // CPU times count in 100 ns units. Peak working set is the child's own:
    // the job does not track a peak resident size.
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION cpu;
    PROCESS_MEMORY_COUNTERS memory;
    memset(&cpu, 0, sizeof cpu);
    memset(&memory, 0, sizeof memory);
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                   &cpu, sizeof cpu, NULL))
        memset(&cpu, 0, sizeof cpu);
    if (!GetProcessMemoryInfo(process, &memory, sizeof memory))
        memset(&memory, 0, sizeof memory);
    CloseHandle(process);
    CloseHandle(job);
    uint64_t user_ns = (uint64_t)cpu.TotalUserTime.QuadPart * 100u;
    uint64_t sys_ns = (uint64_t)cpu.TotalKernelTime.QuadPart * 100u;
    uint64_t rss = (uint64_t)memory.PeakWorkingSetSize;
#else
    struct rusage usage;
    memset(&usage, 0, sizeof usage);
    if (getrusage(RUSAGE_CHILDREN, &usage) < 0)
        memset(&usage, 0, sizeof usage);
    uint64_t user_ns = timeval_ns(usage.ru_utime);
    uint64_t sys_ns = timeval_ns(usage.ru_stime);
    uint64_t rss = maxrss_bytes(usage.ru_maxrss);
#endif
    if (!chrono_record(&ring, finish, CHRONO_RESOURCE, (uint32_t)pid, sys_ns,
                       rss, user_ns))
        return 1;
    if (wal_path &&
        !chrono_wal_write(wal_path, &ring, (uint32_t)pid, started)) {
        fprintf(stderr, "chrono: failed to write WAL\n");
        return 1;
    }
    if (summary) {
        printf("summary events=%zu dropped=%" PRIu64 " exit=%" PRIu64
               " duration_ns=%" PRIu64 " user_ns=%" PRIu64
               " sys_ns=%" PRIu64 " maxrss_bytes=%" PRIu64 "\n",
               chrono_ring_count(&ring), ring.dropped, code, duration,
               user_ns, sys_ns, rss);
    } else {
        char line[160];
        for (size_t i = 0; i < chrono_ring_count(&ring); i++) {
            const ChronoEvent *event = chrono_ring_at(&ring, i);
            if (!event || !chrono_format_event(event, line, sizeof line))
                return 1;
            if (!(filter & (UINT32_C(1) << event->kind)))
                continue;
            puts(line);
        }
    }
    // A full disk or closed stdout must not pass for a recorded run.
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "chrono: failed to write output\n");
        return 1;
    }
    return (int)(code > 255 ? 255 : code);
}
