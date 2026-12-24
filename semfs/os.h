#ifndef SF_OS_H
#define SF_OS_H

// Native Windows (mingw-w64): the POSIX calls the modules make, mapped to
// Win32 and Winsock in os_win.c. Include it last, after every system header:
// it renames POSIX functions with macros, as git's compat/mingw.h does.
// POSIX builds never include it.
//
// A descriptor is the low 32 bits of a kernel HANDLE or SOCKET: Windows keeps
// handles within 32 bits so 32- and 64-bit processes can share them, and they
// are never negative. 0, 1 and 2 stand for the standard handles.
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#error "needs _WIN32_WINNT >= 0x0A00 (Windows 10): WSAPoll, AF_UNIX"
#endif

typedef uint64_t os_dev_t, os_ino_t;
#ifndef OS_IMPL
#define dev_t os_dev_t // the CRT's ino_t is 16 bits: too small for file ids
#define ino_t os_ino_t
#endif

#ifndef S_IFMT
#define S_IFMT 0170000
#endif
#ifndef S_IFDIR
#define S_IFDIR 0040000
#endif
#ifndef S_IFREG
#define S_IFREG 0100000
#endif
#ifndef S_IFSOCK
#define S_IFSOCK 0140000 // the CRT has none
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif

// st_dev/st_ino: volume serial number and file id. Permission bits come from
// the DACL: group/other bits are set when an ACE grants access to anyone but
// the owner, SYSTEM or Administrators.
struct os_stat {
    os_dev_t st_dev;
    os_ino_t st_ino;
    unsigned st_mode;
    int64_t st_size;
};
#ifndef OS_IMPL
#undef stat
#undef fstat
#undef lstat
#define stat os_stat
#define fstat(...) os_fstat(__VA_ARGS__)
#define lstat(...) os_lstat(__VA_ARGS__)
#endif
int os_stat(const char *path, struct os_stat *st);
int os_fstat(int fd, struct os_stat *st);
int os_lstat(const char *path, struct os_stat *st);

#ifndef O_NONBLOCK
#define O_NONBLOCK 0x100000 // sockets only, through fcntl
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0 // os_open never lets a child inherit
#endif
#ifndef F_OK
#define F_OK 0
#endif
#ifndef SEEK_SET
#define SEEK_SET 0
#endif
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

enum { F_SETFD = 2, F_GETFL = 3, F_SETFL = 4, F_SETLK = 6 };
#define FD_CLOEXEC 1
enum { F_UNLCK = 2, F_WRLCK = 3 };
struct flock {
    short l_type, l_whence;
    off_t l_start, l_len;
    pid_t l_pid;
};

struct iovec {
    void *iov_base;
    size_t iov_len;
};

typedef ULONG nfds_t;

#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif

enum { RLIMIT_FSIZE = 1 };
typedef uint64_t rlim_t;
#define RLIM_INFINITY UINT64_MAX
struct rlimit {
    rlim_t rlim_cur, rlim_max;
};

#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef SIGCONT
#define SIGCONT 18
#endif
#ifndef SIGSTOP
#define SIGSTOP 19
#endif
// Exit codes 0..255 read as a normal exit; kill(SIGKILL) and larger codes
// (an NTSTATUS such as an access violation) read as killed, the latter as
// signal 127.
#define WNOHANG 1
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSIGNALED(s) (((s) & 0x7f) != 0)
#define WTERMSIG(s) ((s) & 0x7f)

#ifndef OS_IMPL
#define open(...) os_open(__VA_ARGS__)
#define close(...) os_close(__VA_ARGS__)
#define read(...) os_read(__VA_ARGS__)
#define write(...) os_write(__VA_ARGS__)
#define writev(...) os_writev(__VA_ARGS__)
#define pread(...) os_pread(__VA_ARGS__)
#define pwrite(...) os_pwrite(__VA_ARGS__)
#undef lseek // mingw's io.h maps it to lseek64 under _FILE_OFFSET_BITS=64
#define lseek(...) os_lseek(__VA_ARGS__)
#define ftruncate(...) os_ftruncate(__VA_ARGS__)
#define truncate(...) os_truncate(__VA_ARGS__)
#define fsync(...) os_fsync(__VA_ARGS__)
#define fcntl(...) os_fcntl(__VA_ARGS__)
#define unlink(...) os_unlink(__VA_ARGS__)
#define rename(...) os_rename(__VA_ARGS__)
#define mkdir(...) os_mkdir(__VA_ARGS__)
#define rmdir(...) os_rmdir(__VA_ARGS__)
#define access(...) os_access(__VA_ARGS__)
#define chmod(...) os_chmod(__VA_ARGS__)
#define mkstemp(...) os_mkstemp(__VA_ARGS__)
#define pipe(...) os_pipe(__VA_ARGS__)
#define getpid() os_getpid()
#define nanosleep(...) os_nanosleep(__VA_ARGS__)
#define getrlimit(...) os_getrlimit(__VA_ARGS__)
#define setrlimit(...) os_setrlimit(__VA_ARGS__)
#define kill(...) os_kill(__VA_ARGS__)
#define waitpid(...) os_waitpid(__VA_ARGS__)
#undef clock_gettime
#define clock_gettime(...) os_clock_gettime(__VA_ARGS__)
// No uid on Windows: the NFS server reports this owner for every file.
#define getuid() OS_NOBODY
#define getgid() OS_NOBODY
#endif
// 4294967294 (-2): the default anonymous uid and gid of the Windows NFS client.
#define OS_NOBODY 0xfffffffeu

int os_open(const char *path, int flags, ...);
int os_close(int fd);
ssize_t os_read(int fd, void *buf, size_t len);
ssize_t os_write(int fd, const void *buf, size_t len);
ssize_t os_writev(int fd, const struct iovec *iov, int count);
ssize_t os_pread(int fd, void *buf, size_t len, off_t offset);
ssize_t os_pwrite(int fd, const void *buf, size_t len, off_t offset);
off_t os_lseek(int fd, off_t offset, int whence);
int os_ftruncate(int fd, off_t len);
int os_truncate(const char *path, off_t len);
int os_fsync(int fd);
int os_fcntl(int fd, int cmd, ...);
int os_unlink(const char *path);
int os_rename(const char *from, const char *to);
int os_mkdir(const char *path, unsigned mode);
int os_rmdir(const char *path);
int os_access(const char *path, int mode);
int os_chmod(const char *path, unsigned mode);
int os_mkstemp(char *template);
int os_pipe(int fds[2]);
pid_t os_getpid(void);
int os_nanosleep(const struct timespec *want, struct timespec *left);
int os_getrlimit(int which, struct rlimit *limit);
int os_setrlimit(int which, const struct rlimit *limit);
int os_kill(pid_t pid, int sig);
pid_t os_waitpid(pid_t pid, int *status, int options);
// CLOCK_MONOTONIC (QueryPerformanceCounter) and CLOCK_REALTIME only.
int os_clock_gettime(int clock, struct timespec *ts);

// Winsock reports errors through WSAGetLastError; these set errno instead.
#ifndef OS_IMPL
#undef getaddrinfo
#define socket(...) os_socket(__VA_ARGS__)
#define bind(...) os_bind(__VA_ARGS__)
#define listen(...) os_listen(__VA_ARGS__)
#define accept(...) os_accept(__VA_ARGS__)
#define connect(...) os_connect(__VA_ARGS__)
#define send(...) os_send(__VA_ARGS__)
#define recv(...) os_recv(__VA_ARGS__)
#define sendto(...) os_sendto(__VA_ARGS__)
#define recvfrom(...) os_recvfrom(__VA_ARGS__)
#define setsockopt(...) os_setsockopt(__VA_ARGS__)
#define getsockopt(...) os_getsockopt(__VA_ARGS__)
#define getaddrinfo(...) os_getaddrinfo(__VA_ARGS__)
#define poll(...) os_poll(__VA_ARGS__)
#endif

int os_socket(int family, int type, int protocol);
int os_bind(int fd, const struct sockaddr *addr, socklen_t len);
int os_listen(int fd, int backlog);
int os_accept(int fd, struct sockaddr *addr, socklen_t *len);
int os_connect(int fd, const struct sockaddr *addr, socklen_t len);
ssize_t os_send(int fd, const void *buf, size_t len, int flags);
ssize_t os_recv(int fd, void *buf, size_t len, int flags);
ssize_t os_sendto(int fd, const void *buf, size_t len, int flags,
                  const struct sockaddr *addr, socklen_t addr_len);
ssize_t os_recvfrom(int fd, void *buf, size_t len, int flags,
                    struct sockaddr *addr, socklen_t *addr_len);
int os_setsockopt(int fd, int level, int name, const void *value,
                  socklen_t len);
int os_getsockopt(int fd, int level, int name, void *value, socklen_t *len);
int os_getaddrinfo(const char *host, const char *service,
                   const struct addrinfo *hints, struct addrinfo **out);
int os_poll(struct pollfd *fds, nfds_t count, int timeout);

// Windows only, no POSIX name.
// Fills buf from the system CSPRNG (BCryptGenRandom).
bool os_random(void *buf, size_t len);
// Total physical memory in bytes; false if the system cannot say.
bool os_phys_mem(uint64_t *bytes);
// argv as UTF-8 (the CRT passes the ANSI code page), stdout and stderr in
// binary mode so lines end in \n as on POSIX. Call first in main.
void os_main_init(int *argc, char ***argv);
// Starts path with argv[1..] in a new process group (so kill can send it
// CTRL_BREAK) inside a job that dies with this process; in, out, err are
// its standard handles, -1 for this process's own. Returns the pid or -1.
pid_t os_spawn(const char *path, char *const argv[], int in, int out,
               int err);
// Path of the running executable, UTF-8.
const char *os_self(void);
// Process creation under os_spawn: argv[0] is searched as CreateProcess
// does; the child gets this process's standard handles and starts suspended
// in job when job is not NULL. Returns the process handle, or NULL with the
// Win32 error in *error.
HANDLE os_create_process(char *const argv[], const char *path, HANDLE job,
                         int in, int out, int err, DWORD flags, DWORD *pid,
                         DWORD *error);

#endif
#endif
