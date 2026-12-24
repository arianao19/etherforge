// Win32 and Winsock behind the POSIX calls in os.h. Built everywhere so the
// Makefiles need no platform switch; empty outside Windows.
#define OS_IMPL // declarations only: no macros over the names used below
#include "os.h"

#ifdef _WIN32
#include <aclapi.h>
#include <bcrypt.h>
#include <io.h>
#include <limits.h>
#include <mstcpip.h>
#include <sddl.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h>

#include "monotime.h"

#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX 0x80000023
#endif
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif
#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#ifndef S_IFIFO
#define S_IFIFO 0010000
#endif

// FileDispositionInfoEx (Windows 10 1607+), spelled out: older headers lack it.
enum {
    DISPOSITION_EX = 21,
    DISPOSITION_DELETE = 0x1,
    DISPOSITION_POSIX = 0x2, // the name goes at once, open handles keep the data
    DISPOSITION_IGNORE_READONLY = 0x10
};
typedef struct {
    ULONG flags;
} DispositionEx;

// One byte far past any real data: other lockers are excluded, reads and
// writes through other handles are not (Windows range locks are mandatory).
#define LOCK_OFFSET UINT64_C(0x4000000000000000)

enum { WPATH = 4096, SOCKETS_MAX = 256, CHILDREN_MAX = 64 };

static int fail_errno(int error)
{
    errno = error;
    return -1;
}

static int win_errno(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_INVALID_NAME:
        return ENOENT;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return EEXIST;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_PRIVILEGE_NOT_HELD:
    case ERROR_CANT_ACCESS_FILE:
    case ERROR_WRITE_PROTECT:
        return EACCES;
    case ERROR_LOCK_VIOLATION:
        return EAGAIN;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return ENOSPC;
    case ERROR_FILE_TOO_LARGE:
        return EFBIG;
    case ERROR_INVALID_HANDLE:
        return EBADF;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return ENOMEM;
    case ERROR_DIRECTORY:
        return ENOTDIR;
    case ERROR_DIR_NOT_EMPTY:
        return ENOTEMPTY;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
        return EPIPE;
    case ERROR_TOO_MANY_OPEN_FILES:
        return EMFILE;
    case ERROR_FILENAME_EXCED_RANGE:
        return ENAMETOOLONG;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_FUNCTION:
    case ERROR_NOT_SUPPORTED:
        return EINVAL;
    default:
        return EIO;
    }
}

static int fail_win(void)
{
    return fail_errno(win_errno(GetLastError()));
}

static int wsa_errno(int error)
{
    switch (error) {
    case WSAEWOULDBLOCK:
        return EAGAIN;
    case WSAEINTR:
        return EINTR;
    case WSAEINPROGRESS:
        return EINPROGRESS;
    case WSAEALREADY:
        return EALREADY;
    case WSAENOTCONN:
        return ENOTCONN;
    case WSAEISCONN:
        return EISCONN;
    case WSAECONNREFUSED:
        return ECONNREFUSED;
    case WSAECONNRESET:
        return ECONNRESET;
    case WSAECONNABORTED:
        return ECONNABORTED;
    case WSAESHUTDOWN:
        return EPIPE;
    case WSAEADDRINUSE:
        return EADDRINUSE;
    case WSAEADDRNOTAVAIL:
        return EADDRNOTAVAIL;
    case WSAEAFNOSUPPORT:
    case WSAEPFNOSUPPORT:
        return EAFNOSUPPORT;
    case WSAEMSGSIZE:
        return EMSGSIZE;
    case WSAENOTSOCK:
        return ENOTSOCK;
    case WSAENOBUFS:
        return ENOBUFS;
    case WSAEMFILE:
        return EMFILE;
    case WSAEACCES:
        return EACCES;
    case WSAENETUNREACH:
    case WSAENETDOWN:
        return ENETUNREACH;
    case WSAEHOSTUNREACH:
        return EHOSTUNREACH;
    case WSAETIMEDOUT:
        return ETIMEDOUT;
    case WSAEINVAL:
    case WSAEFAULT:
        return EINVAL;
    default:
        return EIO;
    }
}

static int fail_wsa(void)
{
    return fail_errno(wsa_errno(WSAGetLastError()));
}

static HANDLE handle_of(int fd)
{
    if (fd >= 0 && fd <= 2)
        return GetStdHandle(fd == 0   ? STD_INPUT_HANDLE
                            : fd == 1 ? STD_OUTPUT_HANDLE
                                      : STD_ERROR_HANDLE);
    return (HANDLE)(intptr_t)fd;
}

// Handles are multiples of 4 well below 2^31; anything else is refused.
static int fd_of(HANDLE handle)
{
    intptr_t value = (intptr_t)handle;
    if (value <= 2 || value > INT_MAX) {
        CloseHandle(handle);
        return fail_errno(EMFILE);
    }
    return (int)value;
}

// Sockets and file handles share one number space; this tells them apart
// for close, read, write and poll.
static SOCKET sockets[SOCKETS_MAX];
static unsigned socket_count;

static bool is_socket(int fd)
{
    for (unsigned i = 0; i < socket_count; i++)
        if (sockets[i] == (SOCKET)(intptr_t)fd)
            return true;
    return false;
}

static int socket_add(SOCKET s)
{
    if (s > (SOCKET)INT_MAX || socket_count == SOCKETS_MAX) {
        closesocket(s);
        return fail_errno(EMFILE);
    }
    // Spawned processes get only the handles named for them.
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    sockets[socket_count++] = s;
    return (int)s;
}

static void socket_remove(int fd)
{
    for (unsigned i = 0; i < socket_count; i++)
        if (sockets[i] == (SOCKET)(intptr_t)fd) {
            sockets[i] = sockets[--socket_count];
            return;
        }
}

// UTF-8 to UTF-16. Long paths get the \\?\ prefix, which also needs a full
// path; short ones stay as given so relative and drive-relative paths work.
static bool wpath(const char *path, wchar_t *out)
{
    if (!path || !*path) {
        errno = ENOENT;
        return false;
    }
    if (!strcmp(path, "/dev/null"))
        path = "NUL";
    wchar_t given[WPATH];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, given,
                            WPATH) <= 0) {
        errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG
                                                            : EINVAL;
        return false;
    }
    if (wcslen(given) < MAX_PATH - 12) {
        wcscpy(out, given);
        return true;
    }
    DWORD len = GetFullPathNameW(given, WPATH - 8, out + 4, NULL);
    if (!len || len >= WPATH - 8) {
        errno = ENAMETOOLONG;
        return false;
    }
    if (out[4] == L'\\' && out[5] == L'\\') { // \\server\share -> \\?\UNC\...
        memmove(out + 8, out + 6, (len - 1) * sizeof(wchar_t));
        memcpy(out, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t));
    } else {
        memcpy(out, L"\\\\?\\", 4 * sizeof(wchar_t));
    }
    return true;
}

// The current user's SID as text, for the owner-only DACL.
static const char *user_sid(void)
{
    static char text[256];
    if (text[0])
        return text;
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return NULL;
    union {
        TOKEN_USER user;
        uint8_t bytes[256];
    } info;
    DWORD size = 0;
    char *sid = NULL;
    bool ok = GetTokenInformation(token, TokenUser, &info, sizeof info, &size) &&
              ConvertSidToStringSidA(info.user.User.Sid, &sid) &&
              strlen(sid) < sizeof text;
    CloseHandle(token);
    if (ok)
        strcpy(text, sid);
    if (sid)
        LocalFree(sid);
    return ok ? text : NULL;
}

// mode & 077 == 0: a protected DACL for the user, SYSTEM and Administrators,
// which is what 0600 means here (SYSTEM and Administrators can read any file,
// as root can). Otherwise Everyone also gets the read/write it names.
// LocalFree the result; NULL on failure.
static PSECURITY_DESCRIPTOR mode_sd(unsigned mode)
{
    const char *sid = user_sid();
    if (!sid)
        return NULL;
    char sddl[512];
    const char *others = (mode & 022)   ? "(A;;FRFW;;;WD)"
                         : (mode & 044) ? "(A;;FR;;;WD)"
                                        : "";
    snprintf(sddl, sizeof sddl, "D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;%s)%s",
             sid, others);
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(
            sddl, SDDL_REVISION_1, &sd, NULL))
        return NULL;
    return sd;
}

static bool same_as_user(PSID sid)
{
    const char *text = user_sid();
    PSID user = NULL;
    bool same = text && ConvertStringSidToSidA(text, &user) &&
                EqualSid(sid, user);
    if (user)
        LocalFree(user);
    return same;
}

// Group/other bits from the DACL: set when an allow ACE gives read or write
// to anyone but the owner, the current user, SYSTEM or Administrators.
static unsigned mode_bits(HANDLE h)
{
    PSID owner = NULL;
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetSecurityInfo(h, SE_FILE_OBJECT,
                        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, NULL, &dacl, NULL, &sd) != ERROR_SUCCESS)
        return 0666; // unknown: assume others have access (fails closed)
    unsigned bits = 0600;
    if (!dacl)
        bits = 0666; // a NULL DACL grants everyone everything
    for (DWORD i = 0; dacl && i < dacl->AceCount; i++) {
        ACE_HEADER *ace = NULL;
        if (!GetAce(dacl, i, (void **)&ace)) {
            bits = 0666;
            break;
        }
        if (ace->AceType == ACCESS_DENIED_ACE_TYPE ||
            (ace->AceFlags & INHERIT_ONLY_ACE))
            continue;
        if (ace->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            bits = 0666; // conditional or object ACE: may grant access
            break;
        }
        ACCESS_ALLOWED_ACE *allow = (ACCESS_ALLOWED_ACE *)ace;
        PSID sid = (PSID)&allow->SidStart;
        if ((owner && EqualSid(sid, owner)) ||
            IsWellKnownSid(sid, WinLocalSystemSid) ||
            IsWellKnownSid(sid, WinBuiltinAdministratorsSid) ||
            IsWellKnownSid(sid, WinCreatorOwnerRightsSid) || same_as_user(sid))
            continue;
        if (allow->Mask & (FILE_READ_DATA | GENERIC_READ | GENERIC_ALL))
            bits |= 044;
        if (allow->Mask & (FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_WRITE |
                           GENERIC_ALL))
            bits |= 022;
    }
    LocalFree(sd);
    return bits;
}

static int stat_handle(HANDLE h, struct os_stat *st)
{
    memset(st, 0, sizeof *st);
    DWORD type = GetFileType(h);
    if (type != FILE_TYPE_DISK) {
        st->st_mode = (type == FILE_TYPE_PIPE ? S_IFIFO : 0) | 0600;
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info))
        return fail_win();
    st->st_dev = info.dwVolumeSerialNumber;
    st->st_ino = (uint64_t)info.nFileIndexHigh << 32 | info.nFileIndexLow;
    // ReFS ids are 128 bits; fold them so different files stay different.
    FILE_ID_INFO id;
    if (GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id)) {
        uint64_t lo, hi;
        memcpy(&lo, id.FileId.Identifier, 8);
        memcpy(&hi, id.FileId.Identifier + 8, 8);
        st->st_dev = id.VolumeSerialNumber;
        st->st_ino = lo ^ hi;
    }
    st->st_size = (int64_t)((uint64_t)info.nFileSizeHigh << 32 |
                            info.nFileSizeLow);
    unsigned kind = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                        ? S_IFDIR
                        : S_IFREG;
    FILE_ATTRIBUTE_TAG_INFO tag;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag,
                                     sizeof tag) &&
        tag.ReparseTag == IO_REPARSE_TAG_AF_UNIX)
        kind = S_IFSOCK;
    st->st_mode = kind | mode_bits(h);
    if (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
        st->st_mode &= ~0222u;
    return 0;
}

static HANDLE open_meta(const char *path, DWORD access, bool follow)
{
    wchar_t w[WPATH];
    if (!wpath(path, w))
        return INVALID_HANDLE_VALUE;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS; // directories too
    HANDLE h = CreateFileW(w, access, share, NULL, OPEN_EXISTING,
                           flags | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT),
                           NULL);
    // An AF_UNIX socket is a reparse point nothing can follow: use it as is.
    if (h == INVALID_HANDLE_VALUE && follow &&
        GetLastError() == ERROR_CANT_ACCESS_FILE)
        h = CreateFileW(w, access, share, NULL, OPEN_EXISTING,
                        flags | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE)
        fail_win();
    return h;
}

static int stat_path(const char *path, struct os_stat *st, bool follow)
{
    HANDLE h = open_meta(path, FILE_READ_ATTRIBUTES | READ_CONTROL, follow);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    int result = stat_handle(h, st);
    CloseHandle(h);
    return result;
}

int os_stat(const char *path, struct os_stat *st)
{
    return stat_path(path, st, true);
}

int os_lstat(const char *path, struct os_stat *st)
{
    return stat_path(path, st, false);
}

int os_fstat(int fd, struct os_stat *st)
{
    if (is_socket(fd)) {
        memset(st, 0, sizeof *st);
        st->st_mode = S_IFSOCK | 0600;
        return 0;
    }
    return stat_handle(handle_of(fd), st);
}

int os_open(const char *path, int flags, ...)
{
    unsigned mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = (unsigned)va_arg(args, int); // mode_t is promoted
        va_end(args);
    }
    wchar_t w[WPATH];
    if (!wpath(path, w))
        return -1;
    int rw = flags & (O_RDONLY | O_WRONLY | O_RDWR);
    DWORD access = READ_CONTROL | FILE_READ_ATTRIBUTES;
    if (rw != O_WRONLY)
        access |= GENERIC_READ;
    if (rw != O_RDONLY)
        access |= (flags & O_APPEND) ? FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES |
                                           SYNCHRONIZE
                                     : GENERIC_WRITE;
    DWORD disposition = OPEN_EXISTING;
    if ((flags & O_CREAT) && (flags & O_EXCL))
        disposition = CREATE_NEW;
    else if ((flags & O_CREAT) && (flags & O_TRUNC))
        disposition = CREATE_ALWAYS;
    else if (flags & O_CREAT)
        disposition = OPEN_ALWAYS;
    else if (flags & O_TRUNC)
        disposition = TRUNCATE_EXISTING;
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, FALSE};
    if ((flags & O_CREAT) && !(sa.lpSecurityDescriptor = mode_sd(mode)))
        return fail_win();
    // Share delete so a held file can be renamed over or unlinked, as on POSIX.
    // Only read-only opens reach directories, as open(dir, O_RDONLY) does.
    HANDLE h = CreateFileW(w, access,
                           FILE_SHARE_READ | FILE_SHARE_WRITE |
                               FILE_SHARE_DELETE,
                           &sa, disposition,
                           FILE_ATTRIBUTE_NORMAL |
                               (rw == O_RDONLY ? FILE_FLAG_BACKUP_SEMANTICS : 0),
                           NULL);
    DWORD error = GetLastError();
    if (sa.lpSecurityDescriptor)
        LocalFree(sa.lpSecurityDescriptor);
    if (h == INVALID_HANDLE_VALUE)
        return fail_errno(win_errno(error));
    return fd_of(h);
}

int os_close(int fd)
{
    if (is_socket(fd)) {
        socket_remove(fd);
        return closesocket((SOCKET)(intptr_t)fd) == 0 ? 0 : fail_wsa();
    }
    return CloseHandle(handle_of(fd)) ? 0 : fail_errno(EBADF);
}

// setrlimit(RLIMIT_FSIZE) has no Windows counterpart; the limit is applied
// here, so writes past it fail with EFBIG as the kernel would make them.
static uint64_t file_limit = UINT64_MAX;

static bool position(HANDLE h, uint64_t *pos)
{
    LARGE_INTEGER zero, at;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, &at, FILE_CURRENT))
        return false;
    *pos = (uint64_t)at.QuadPart;
    return true;
}

// Bytes of len that fit below the limit at pos; 0 sets EFBIG.
static size_t below_limit(uint64_t pos, size_t len)
{
    if (pos >= file_limit) {
        errno = EFBIG;
        return 0;
    }
    return file_limit - pos < len ? (size_t)(file_limit - pos) : len;
}

ssize_t os_read(int fd, void *buf, size_t len)
{
    if (is_socket(fd))
        return os_recv(fd, buf, len, 0);
    DWORD got = 0;
    if (len > MAXDWORD)
        len = MAXDWORD;
    if (!ReadFile(handle_of(fd), buf, (DWORD)len, &got, NULL)) {
        DWORD error = GetLastError();
        // A pipe whose writers are gone reads as end of file, as on POSIX;
        // an empty PIPE_NOWAIT pipe (O_NONBLOCK) says ERROR_NO_DATA.
        if (error == ERROR_NO_DATA)
            return fail_errno(EAGAIN);
        return error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF
                   ? 0
                   : fail_errno(win_errno(error));
    }
    return (ssize_t)got;
}

ssize_t os_write(int fd, const void *buf, size_t len)
{
    if (is_socket(fd))
        return os_send(fd, buf, len, 0);
    HANDLE h = handle_of(fd);
    uint64_t pos;
    if (file_limit != UINT64_MAX && GetFileType(h) == FILE_TYPE_DISK) {
        if (!position(h, &pos))
            return fail_win();
        if (len && !(len = below_limit(pos, len)))
            return -1;
    }
    DWORD put = 0;
    if (len > MAXDWORD)
        len = MAXDWORD;
    if (!WriteFile(h, buf, (DWORD)len, &put, NULL))
        return fail_win();
    return (ssize_t)put;
}

// One WriteFile per record, as writev is one syscall: a record is never
// split into separate writes unless it is larger than this buffer.
static uint8_t gather[256 * 1024];

ssize_t os_writev(int fd, const struct iovec *iov, int count)
{
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        if (iov[i].iov_len > SIZE_MAX - total)
            return fail_errno(EINVAL);
        total += iov[i].iov_len;
    }
    if (total <= sizeof gather) {
        size_t used = 0;
        for (int i = 0; i < count; i++) {
            memcpy(gather + used, iov[i].iov_base, iov[i].iov_len);
            used += iov[i].iov_len;
        }
        return os_write(fd, gather, total);
    }
    ssize_t done = 0;
    for (int i = 0; i < count; i++) {
        ssize_t n = os_write(fd, iov[i].iov_base, iov[i].iov_len);
        if (n < 0)
            return done ? done : -1;
        done += n;
        if ((size_t)n < iov[i].iov_len)
            break;
    }
    return done;
}

// ReadFile/WriteFile at an offset move the file pointer, pread/pwrite do
// not: put it back, since appends rely on it.
static ssize_t at_offset(int fd, void *buf, size_t len, off_t offset,
                         bool writing)
{
    if (offset < 0)
        return fail_errno(EINVAL);
    HANDLE h = handle_of(fd);
    uint64_t saved;
    if (!position(h, &saved))
        return fail_win();
    if (writing && file_limit != UINT64_MAX && len &&
        !(len = below_limit((uint64_t)offset, len)))
        return -1;
    if (len > MAXDWORD)
        len = MAXDWORD;
    OVERLAPPED at;
    memset(&at, 0, sizeof at);
    at.Offset = (DWORD)(uint64_t)offset;
    at.OffsetHigh = (DWORD)((uint64_t)offset >> 32);
    DWORD done = 0;
    BOOL ok = writing ? WriteFile(h, buf, (DWORD)len, &done, &at)
                      : ReadFile(h, buf, (DWORD)len, &done, &at);
    DWORD error = ok ? 0 : GetLastError();
    LARGE_INTEGER back;
    back.QuadPart = (LONGLONG)saved;
    if (!SetFilePointerEx(h, back, NULL, FILE_BEGIN))
        return fail_win();
    if (!ok)
        return !writing && error == ERROR_HANDLE_EOF
                   ? 0
                   : fail_errno(win_errno(error));
    return (ssize_t)done;
}

ssize_t os_pread(int fd, void *buf, size_t len, off_t offset)
{
    return at_offset(fd, buf, len, offset, false);
}

ssize_t os_pwrite(int fd, const void *buf, size_t len, off_t offset)
{
    return at_offset(fd, (void *)buf, len, offset, true);
}

off_t os_lseek(int fd, off_t offset, int whence)
{
    LARGE_INTEGER move, at;
    move.QuadPart = offset;
    DWORD method = whence == SEEK_SET   ? FILE_BEGIN
                   : whence == SEEK_CUR ? FILE_CURRENT
                   : whence == SEEK_END ? FILE_END
                                        : MAXDWORD;
    if (method == MAXDWORD)
        return fail_errno(EINVAL);
    if (!SetFilePointerEx(handle_of(fd), move, &at, method))
        return fail_win();
    return (off_t)at.QuadPart;
}

int os_ftruncate(int fd, off_t len)
{
    if (len < 0)
        return fail_errno(EINVAL);
    FILE_END_OF_FILE_INFO end;
    end.EndOfFile.QuadPart = len;
    return SetFileInformationByHandle(handle_of(fd), FileEndOfFileInfo, &end,
                                      sizeof end)
               ? 0
               : fail_win();
}

int os_truncate(const char *path, off_t len)
{
    int fd = os_open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    int result = os_ftruncate(fd, len);
    int error = errno;
    CloseHandle(handle_of(fd));
    errno = error;
    return result;
}

// FlushFileBuffers writes the file's data and metadata and flushes the
// drive's volatile cache, like F_FULLFSYNC on Darwin.
// As on POSIX, only files can be synced: a pipe or device fails with
// EINVAL (FlushFileBuffers on a pipe would wait for the reader instead).
int os_fsync(int fd)
{
    HANDLE h = handle_of(fd);
    if (is_socket(fd) || GetFileType(h) != FILE_TYPE_DISK)
        return fail_errno(EINVAL);
    return FlushFileBuffers(h) ? 0 : fail_win();
}

int os_fcntl(int fd, int cmd, ...)
{
    va_list args;
    va_start(args, cmd);
    int result = -1;
    if (cmd == F_GETFL) {
        result = 0;
    } else if (cmd == F_SETFD) {
        // Nothing here is inheritable: children get only the handles that
        // os_create_process lists.
        result = 0;
    } else if (cmd == F_SETFL) {
        u_long on = (va_arg(args, int) & O_NONBLOCK) != 0;
        if (is_socket(fd))
            result = ioctlsocket((SOCKET)(intptr_t)fd, FIONBIO, &on) == 0
                         ? 0
                         : fail_wsa();
        else if (GetFileType(handle_of(fd)) == FILE_TYPE_PIPE)
            result = SetNamedPipeHandleState(handle_of(fd),
                                             &(DWORD){on ? PIPE_NOWAIT
                                                         : PIPE_WAIT},
                                             NULL, NULL)
                         ? 0
                         : fail_win();
        else
            result = on ? fail_errno(EINVAL) : 0;
    } else if (cmd == F_SETLK) {
        const struct flock *lock = va_arg(args, const struct flock *);
        OVERLAPPED at;
        memset(&at, 0, sizeof at);
        at.Offset = (DWORD)LOCK_OFFSET;
        at.OffsetHigh = (DWORD)(LOCK_OFFSET >> 32);
        HANDLE h = handle_of(fd);
        // Only whole-file locks are used; they become the lock byte.
        if (!lock || lock->l_start || lock->l_len || lock->l_whence != SEEK_SET)
            result = fail_errno(EINVAL);
        else if (lock->l_type == F_UNLCK)
            result = UnlockFileEx(h, 0, 1, 0, &at) ? 0 : fail_win();
        else
            result = LockFileEx(h,
                                LOCKFILE_FAIL_IMMEDIATELY |
                                    LOCKFILE_EXCLUSIVE_LOCK,
                                0, 1, 0, &at)
                         ? 0
                         : fail_win();
    } else {
        result = fail_errno(EINVAL);
    }
    va_end(args);
    return result;
}

// POSIX semantics where the volume has them (NTFS, Windows 10 1607+): the
// name goes at once, even while the file is open; else delete on close.
int os_unlink(const char *path)
{
    HANDLE h = open_meta(path, DELETE | FILE_READ_ATTRIBUTES, false);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileInformationByHandle(h, &info) &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(h);
        return fail_errno(EISDIR);
    }
    DispositionEx ex = {DISPOSITION_DELETE | DISPOSITION_POSIX |
                        DISPOSITION_IGNORE_READONLY};
    BOOL ok = SetFileInformationByHandle(
        h, (FILE_INFO_BY_HANDLE_CLASS)DISPOSITION_EX, &ex, sizeof ex);
    if (!ok) {
        FILE_DISPOSITION_INFO plain = {TRUE};
        ok = SetFileInformationByHandle(h, FileDispositionInfo, &plain,
                                        sizeof plain);
    }
    DWORD error = GetLastError();
    CloseHandle(h);
    return ok ? 0 : fail_errno(win_errno(error));
}

// Write-through: the rename is on disk when this returns, which on POSIX
// takes an fsync of the directory.
int os_rename(const char *from, const char *to)
{
    wchar_t a[WPATH], b[WPATH];
    if (!wpath(from, a) || !wpath(to, b))
        return -1;
    return MoveFileExW(a, b,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
               ? 0
               : fail_win();
}

int os_mkdir(const char *path, unsigned mode)
{
    wchar_t w[WPATH];
    if (!wpath(path, w))
        return -1;
    SECURITY_ATTRIBUTES sa = {sizeof sa, mode_sd(mode), FALSE};
    if (!sa.lpSecurityDescriptor)
        return fail_win();
    BOOL ok = CreateDirectoryW(w, &sa);
    DWORD error = GetLastError();
    LocalFree(sa.lpSecurityDescriptor);
    return ok ? 0 : fail_errno(win_errno(error));
}

int os_rmdir(const char *path)
{
    wchar_t w[WPATH];
    if (!wpath(path, w))
        return -1;
    return RemoveDirectoryW(w) ? 0 : fail_win();
}

int os_access(const char *path, int mode)
{
    (void)mode; // existence only: permissions are the DACL's, checked on open
    wchar_t w[WPATH];
    if (!wpath(path, w))
        return -1;
    return GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES ? 0 : fail_win();
}

int os_chmod(const char *path, unsigned mode)
{
    HANDLE h = open_meta(path, READ_CONTROL | WRITE_DAC, true);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    PSECURITY_DESCRIPTOR sd = mode_sd(mode);
    PACL dacl = NULL;
    BOOL present = FALSE, defaulted = FALSE;
    DWORD error = ERROR_SUCCESS;
    if (!sd || !GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted))
        error = GetLastError();
    else
        error = SetSecurityInfo(h, SE_FILE_OBJECT,
                                DACL_SECURITY_INFORMATION |
                                    PROTECTED_DACL_SECURITY_INFORMATION,
                                NULL, NULL, dacl, NULL);
    if (sd)
        LocalFree(sd);
    CloseHandle(h);
    return error == ERROR_SUCCESS ? 0 : fail_errno(win_errno(error));
}

bool os_random(void *buf, size_t len)
{
    return len <= ULONG_MAX &&
           BCRYPT_SUCCESS(BCryptGenRandom(NULL, buf, (ULONG)len,
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

bool os_phys_mem(uint64_t *bytes)
{
    MEMORYSTATUSEX status;
    status.dwLength = sizeof status;
    if (!bytes || !GlobalMemoryStatusEx(&status))
        return false;
    *bytes = status.ullTotalPhys;
    return true;
}

int os_mkstemp(char *template)
{
    static const char letters[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    size_t len = template ? strlen(template) : 0;
    if (len < 6 || strcmp(template + len - 6, "XXXXXX"))
        return fail_errno(EINVAL);
    for (unsigned attempt = 0; attempt < 100; attempt++) {
        uint8_t noise[6];
        if (!os_random(noise, sizeof noise))
            return fail_errno(EIO);
        for (unsigned i = 0; i < 6; i++)
            template[len - 6 + i] = letters[noise[i] % (sizeof letters - 1)];
        int fd = os_open(template, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST)
            return fd;
    }
    return fail_errno(EEXIST);
}

int os_pipe(int fds[2])
{
    HANDLE r, w;
    if (!CreatePipe(&r, &w, NULL, 65536))
        return fail_win();
    if ((fds[0] = fd_of(r)) < 0) {
        CloseHandle(w);
        return -1;
    }
    if ((fds[1] = fd_of(w)) < 0) {
        CloseHandle(r);
        return -1;
    }
    return 0;
}

pid_t os_getpid(void)
{
    return (pid_t)GetCurrentProcessId();
}

int os_clock_gettime(int clock, struct timespec *ts)
{
    uint64_t ns;
    if (clock == CLOCK_MONOTONIC) {
        ns = sf_monotonic_ns();
    } else if (clock == CLOCK_REALTIME) {
        FILETIME now; // 100 ns units since 1601
        GetSystemTimePreciseAsFileTime(&now);
        uint64_t ticks = (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime;
        ns = (ticks - UINT64_C(116444736000000000)) * 100u;
    } else {
        return fail_errno(EINVAL);
    }
    ts->tv_sec = (time_t)(ns / 1000000000u);
    ts->tv_nsec = (long)(ns % 1000000000u);
    return 0;
}

// Never returns early: Sleep may wake up to a timer tick before the time,
// so a high-resolution timer waits and the clock confirms.
int os_nanosleep(const struct timespec *want, struct timespec *left)
{
    if (!want || want->tv_sec < 0 || want->tv_nsec < 0 ||
        want->tv_nsec >= 1000000000L)
        return fail_errno(EINVAL);
    uint64_t span = (uint64_t)want->tv_sec * UINT64_C(1000000000) +
                    (uint64_t)want->tv_nsec;
    uint64_t start = sf_monotonic_ns();
    HANDLE timer = CreateWaitableTimerExW(
        NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
        uint64_t spent = sf_monotonic_ns() - start;
        if (spent >= span)
            break;
        uint64_t rest = span - spent;
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)((rest + 99) / 100); // relative, 100 ns
        if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
            WaitForSingleObject(timer, INFINITE);
        else
            Sleep((DWORD)(rest / 1000000u + 1));
    }
    if (timer)
        CloseHandle(timer);
    if (left) {
        left->tv_sec = 0;
        left->tv_nsec = 0;
    }
    return 0;
}

int os_getrlimit(int which, struct rlimit *limit)
{
    if (which != RLIMIT_FSIZE || !limit)
        return fail_errno(EINVAL);
    limit->rlim_cur = file_limit;
    limit->rlim_max = RLIM_INFINITY;
    return 0;
}

int os_setrlimit(int which, const struct rlimit *limit)
{
    if (which != RLIMIT_FSIZE || !limit || limit->rlim_cur > limit->rlim_max)
        return fail_errno(EINVAL);
    file_limit = limit->rlim_cur;
    return 0;
}

// Processes started by os_spawn: kill and waitpid need their handles.
static struct {
    DWORD pid;
    HANDLE process;
    int signal; // set when kill terminated it
} children[CHILDREN_MAX];
static unsigned child_count;

static int child_find(pid_t pid)
{
    for (unsigned i = 0; i < child_count; i++)
        if (children[i].pid == (DWORD)pid)
            return (int)i;
    return -1;
}

static bool suspend_threads(DWORD pid, bool suspend)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    THREADENTRY32 entry;
    entry.dwSize = sizeof entry;
    bool any = false, ok = true;
    for (BOOL more = Thread32First(snap, &entry); more;
         more = Thread32Next(snap, &entry)) {
        if (entry.th32OwnerProcessID != pid)
            continue;
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE,
                                   entry.th32ThreadID);
        if (!thread) {
            ok = false;
            continue;
        }
        any = true;
        if ((suspend ? SuspendThread(thread) : ResumeThread(thread)) ==
            (DWORD)-1)
            ok = false;
        CloseHandle(thread);
    }
    CloseHandle(snap);
    return any && ok;
}

// SIGTERM and SIGINT arrive as CTRL_BREAK (CTRL_C is off in a new process
// group), SIGKILL terminates, SIGSTOP and SIGCONT suspend and resume every
// thread. Only os_spawn's children take console events: they lead a group.
int os_kill(pid_t pid, int sig)
{
    int i = child_find(pid);
    if (sig == SIGTERM || sig == SIGINT) {
        if (i < 0)
            return fail_errno(EPERM);
        return GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, (DWORD)pid)
                   ? 0
                   : fail_win();
    }
    if (sig == SIGSTOP || sig == SIGCONT)
        return suspend_threads((DWORD)pid, sig == SIGSTOP) ? 0
                                                           : fail_errno(ESRCH);
    if (sig != SIGKILL && sig != 0)
        return fail_errno(EINVAL);
    HANDLE process = i >= 0 ? children[i].process
                            : OpenProcess(PROCESS_TERMINATE |
                                              PROCESS_QUERY_LIMITED_INFORMATION,
                                          FALSE, (DWORD)pid);
    if (!process)
        return fail_errno(ESRCH);
    BOOL ok = TRUE;
    if (sig == SIGKILL) {
        ok = TerminateProcess(process, 128 + SIGKILL);
        if (ok && i >= 0)
            children[i].signal = SIGKILL;
    }
    if (i < 0)
        CloseHandle(process);
    return ok ? 0 : fail_win();
}

pid_t os_waitpid(pid_t pid, int *status, int options)
{
    int i = child_find(pid);
    if (i < 0)
        return fail_errno(ECHILD);
    DWORD waited = WaitForSingleObject(children[i].process,
                                       (options & WNOHANG) ? 0 : INFINITE);
    if (waited == WAIT_TIMEOUT)
        return 0;
    DWORD code = 0;
    if (waited != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(children[i].process, &code))
        return fail_win();
    if (status)
        *status = children[i].signal ? children[i].signal
                  : code <= 255      ? (int)code << 8
                                     : 0x7f;
    CloseHandle(children[i].process);
    children[i] = children[--child_count];
    return pid;
}

// Appends one argument, quoted as CommandLineToArgvW and the CRT parse it.
static bool quote_arg(char *line, size_t cap, size_t *len, const char *arg,
                      bool program)
{
    char *out = line + *len;
    size_t room = cap - *len, n = 0;
#define PUT(c)                                                                 \
    do {                                                                       \
        if (n + 2 > room)                                                      \
            return false;                                                      \
        out[n++] = (c);                                                        \
    } while (0)
    if (*len)
        PUT(' ');
    bool plain = *arg && !strpbrk(arg, " \t\n\v\"");
    if (program) { // the program name ends at a quote; it has no escapes
        if (strchr(arg, '"'))
            return false;
        if (!plain)
            PUT('"');
        for (const char *p = arg; *p; p++)
            PUT(*p == '/' ? '\\' : *p);
        if (!plain)
            PUT('"');
    } else if (plain) {
        for (const char *p = arg; *p; p++)
            PUT(*p);
    } else {
        PUT('"');
        for (const char *p = arg;; p++) {
            size_t slashes = 0;
            while (*p == '\\') {
                slashes++;
                p++;
            }
            if (!*p) {
                for (size_t k = 0; k < 2 * slashes; k++)
                    PUT('\\');
                break;
            }
            for (size_t k = 0; k < (*p == '"' ? 2 * slashes + 1 : slashes);
                 k++)
                PUT('\\');
            PUT(*p);
        }
        PUT('"');
    }
#undef PUT
    out[n] = 0;
    *len += n;
    return true;
}

static HANDLE std_handle(int fd, DWORD which)
{
    HANDLE h = fd < 0 ? GetStdHandle(which) : handle_of(fd);
    return h == INVALID_HANDLE_VALUE ? NULL : h;
}

HANDLE os_create_process(char *const argv[], const char *path, HANDLE job,
                         int in, int out, int err, DWORD flags, DWORD *pid,
                         DWORD *error)
{
    // The longest command line Windows takes is 32767 UTF-16 units.
    static char line[3 * 32768];
    static wchar_t wline[32768];
    size_t len = 0;
    line[0] = 0;
    bool ok = argv && argv[0] &&
              quote_arg(line, sizeof line, &len, path ? path : argv[0], true);
    for (size_t i = 1; ok && argv[i]; i++)
        ok = quote_arg(line, sizeof line, &len, argv[i], false);
    if (!ok || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1,
                                   wline, 32768) <= 0) {
        *error = ERROR_FILENAME_EXCED_RANGE;
        return NULL;
    }
    // Inherit exactly the three standard handles, not every inheritable one.
    HANDLE own[3] = {std_handle(in, STD_INPUT_HANDLE),
                     std_handle(out, STD_OUTPUT_HANDLE),
                     std_handle(err, STD_ERROR_HANDLE)};
    HANDLE dup[3] = {NULL, NULL, NULL}, list[3];
    DWORD count = 0;
    for (unsigned i = 0; i < 3; i++)
        if (own[i] && DuplicateHandle(GetCurrentProcess(), own[i],
                                      GetCurrentProcess(), &dup[i], 0, TRUE,
                                      DUPLICATE_SAME_ACCESS))
            list[count++] = dup[i];
    static uint64_t space[64]; // aligned room for a one-attribute list
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)space;
    SIZE_T size = sizeof space;
    bool listed = count &&
                  InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
                  UpdateProcThreadAttribute(attrs, 0,
                                            PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                            list, count * sizeof(HANDLE), NULL,
                                            NULL);
    STARTUPINFOEXW info;
    memset(&info, 0, sizeof info);
    info.StartupInfo.cb = sizeof info;
    info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    info.StartupInfo.hStdInput = dup[0];
    info.StartupInfo.hStdOutput = dup[1];
    info.StartupInfo.hStdError = dup[2];
    info.lpAttributeList = listed ? attrs : NULL;
    PROCESS_INFORMATION child;
    memset(&child, 0, sizeof child);
    BOOL created = (!count || listed) &&
                   CreateProcessW(NULL, wline, NULL, NULL, listed,
                                  flags |
                                      (listed ? EXTENDED_STARTUPINFO_PRESENT
                                              : 0) |
                                      (job ? CREATE_SUSPENDED : 0),
                                  NULL, NULL, &info.StartupInfo, &child);
    *error = created ? 0 : GetLastError();
    if (listed)
        DeleteProcThreadAttributeList(attrs);
    for (unsigned i = 0; i < 3; i++)
        if (dup[i])
            CloseHandle(dup[i]);
    if (!created)
        return NULL;
    if (job && (!AssignProcessToJobObject(job, child.hProcess) ||
                ResumeThread(child.hThread) == (DWORD)-1)) {
        *error = GetLastError();
        TerminateProcess(child.hProcess, 1);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        return NULL;
    }
    CloseHandle(child.hThread);
    *pid = child.dwProcessId;
    return child.hProcess;
}

pid_t os_spawn(const char *path, char *const argv[], int in, int out, int err)
{
    // Children die with this process, as alarm() ends them on POSIX when a
    // test aborts.
    static HANDLE job;
    if (!job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit;
        memset(&limit, 0, sizeof limit);
        limit.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        job = CreateJobObjectW(NULL, NULL);
        if (!job || !SetInformationJobObject(job,
                                             JobObjectExtendedLimitInformation,
                                             &limit, sizeof limit)) {
            int error = win_errno(GetLastError());
            if (job)
                CloseHandle(job);
            job = NULL;
            return fail_errno(error);
        }
    }
    if (child_count == CHILDREN_MAX)
        return fail_errno(EAGAIN);
    DWORD pid = 0, error = 0;
    HANDLE process = os_create_process(argv, path, job, in, out, err,
                                       CREATE_NEW_PROCESS_GROUP, &pid, &error);
    if (!process)
        return fail_errno(win_errno(error));
    children[child_count].pid = pid;
    children[child_count].process = process;
    children[child_count].signal = 0;
    child_count++;
    return (pid_t)pid;
}

const char *os_self(void)
{
    static char path[3 * WPATH];
    wchar_t w[WPATH];
    DWORD len = GetModuleFileNameW(NULL, w, WPATH);
    if (!len || len >= WPATH ||
        WideCharToMultiByte(CP_UTF8, 0, w, -1, path, sizeof path, NULL,
                            NULL) <= 0)
        return NULL;
    return path;
}

void os_main_init(int *argc, char ***argv)
{
    // msvcrt.dll buffers stderr when it is a file; POSIX and UCRT do not.
    setvbuf(stderr, NULL, _IONBF, 0);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    int count = 0;
    wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide || count < 1)
        return; // keep the CRT's arguments
    size_t bytes = 0;
    for (int i = 0; i < count; i++) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL,
                                    NULL);
        if (n <= 0) {
            LocalFree(wide);
            return;
        }
        bytes += (size_t)n;
    }
    // Lives as long as the process, like the CRT's own argv.
    char **list = malloc(((size_t)count + 1) * sizeof *list + bytes);
    if (!list) {
        LocalFree(wide);
        return;
    }
    char *text = (char *)(list + count + 1);
    for (int i = 0; i < count; i++) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, text, (int)bytes,
                                    NULL, NULL);
        list[i] = text;
        text += n;
        bytes -= (size_t)n;
    }
    list[count] = NULL;
    LocalFree(wide);
    *argc = count;
    *argv = list;
}

static bool wsa_ready(void)
{
    static bool ready;
    WSADATA data;
    if (!ready && WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        errno = ENETDOWN;
        return false;
    }
    ready = true;
    return true;
}

int os_socket(int family, int type, int protocol)
{
    if (!wsa_ready())
        return -1;
    SOCKET s = WSASocketW(family, type, protocol, NULL, 0,
                          WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET)
        return fail_wsa();
    if (type == SOCK_DGRAM) {
        // An ICMP port unreachable would fail the next recvfrom with
        // WSAECONNRESET; POSIX reports it to connected sockets only.
        BOOL off = FALSE;
        DWORD unused = 0;
        if (WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &unused,
                     NULL, NULL) != 0) {
            int error = WSAGetLastError();
            closesocket(s);
            return fail_errno(wsa_errno(error));
        }
    }
    return socket_add(s);
}

int os_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    return bind((SOCKET)(intptr_t)fd, addr, len) == 0 ? 0 : fail_wsa();
}

int os_listen(int fd, int backlog)
{
    return listen((SOCKET)(intptr_t)fd, backlog) == 0 ? 0 : fail_wsa();
}

int os_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
    SOCKET s = accept((SOCKET)(intptr_t)fd, addr, len);
    return s == INVALID_SOCKET ? fail_wsa() : socket_add(s);
}

// A nonblocking connect in progress is WSAEWOULDBLOCK on Windows.
int os_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    if (connect((SOCKET)(intptr_t)fd, addr, len) == 0)
        return 0;
    int error = WSAGetLastError();
    return fail_errno(error == WSAEWOULDBLOCK ? EINPROGRESS : wsa_errno(error));
}

ssize_t os_send(int fd, const void *buf, size_t len, int flags)
{
    int n = send((SOCKET)(intptr_t)fd, buf, len > INT_MAX ? INT_MAX : (int)len,
                 flags);
    return n == SOCKET_ERROR ? fail_wsa() : n;
}

// POSIX cuts a datagram longer than the buffer and returns the length read;
// Winsock fills the buffer and fails with WSAEMSGSIZE.
static ssize_t recv_result(int n, size_t len)
{
    if (n != SOCKET_ERROR)
        return n;
    return WSAGetLastError() == WSAEMSGSIZE ? (ssize_t)len : fail_wsa();
}

ssize_t os_recv(int fd, void *buf, size_t len, int flags)
{
    int n = recv((SOCKET)(intptr_t)fd, buf, len > INT_MAX ? INT_MAX : (int)len,
                 flags);
    return recv_result(n, len);
}

ssize_t os_sendto(int fd, const void *buf, size_t len, int flags,
                  const struct sockaddr *addr, socklen_t addr_len)
{
    int n = sendto((SOCKET)(intptr_t)fd, buf,
                   len > INT_MAX ? INT_MAX : (int)len, flags, addr, addr_len);
    return n == SOCKET_ERROR ? fail_wsa() : n;
}

ssize_t os_recvfrom(int fd, void *buf, size_t len, int flags,
                    struct sockaddr *addr, socklen_t *addr_len)
{
    int n = recvfrom((SOCKET)(intptr_t)fd, buf,
                     len > INT_MAX ? INT_MAX : (int)len, flags, addr, addr_len);
    return recv_result(n, len);
}

int os_setsockopt(int fd, int level, int name, const void *value,
                  socklen_t len)
{
    // Windows rebinds a port held only by TIME_WAIT without it, and there
    // SO_REUSEADDR would let a second socket take a port in use.
    if (level == SOL_SOCKET && name == SO_REUSEADDR)
        return 0;
    return setsockopt((SOCKET)(intptr_t)fd, level, name, value, len) == 0
               ? 0
               : fail_wsa();
}

// SO_ERROR holds a WSA code; callers compare it with errno values.
int os_getsockopt(int fd, int level, int name, void *value, socklen_t *len)
{
    if (getsockopt((SOCKET)(intptr_t)fd, level, name, value, len) != 0)
        return fail_wsa();
    if (level == SOL_SOCKET && name == SO_ERROR && *len == sizeof(int) &&
        *(int *)value) {
        int error = *(int *)value;
        *(int *)value = error == WSAEWOULDBLOCK ? EINPROGRESS : wsa_errno(error);
    }
    return 0;
}

int os_getaddrinfo(const char *host, const char *service,
                   const struct addrinfo *hints, struct addrinfo **out)
{
    if (!wsa_ready())
        return EAI_FAIL;
    return getaddrinfo(host, service, hints, out);
}

// Pipes or files in the set: check them by hand, 1 ms apart (tests only).
static int poll_mixed(struct pollfd *fds, nfds_t count, int timeout)
{
    uint64_t start = sf_monotonic_ns();
    for (;;) {
        int ready = 0;
        for (nfds_t i = 0; i < count; i++) {
            int fd = (int)(intptr_t)fds[i].fd;
            short revents = 0;
            if (fd < 0) {
                fds[i].revents = 0;
                continue;
            }
            if (is_socket(fd)) {
                WSAPOLLFD one;
                one.fd = fds[i].fd;
                one.events = (short)((fds[i].events & POLLIN ? POLLRDNORM : 0) |
                                     (fds[i].events & POLLOUT ? POLLWRNORM
                                                              : 0));
                one.revents = 0;
                if (WSAPoll(&one, 1, 0) == SOCKET_ERROR)
                    return fail_wsa();
                revents = one.revents;
            } else {
                HANDLE h = handle_of(fd);
                DWORD avail = 0;
                if (GetFileType(h) == FILE_TYPE_PIPE) {
                    if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL))
                        revents = GetLastError() == ERROR_BROKEN_PIPE
                                      ? POLLHUP
                                      : POLLERR;
                    else if (avail)
                        revents = fds[i].events & POLLIN;
                    revents |= fds[i].events & POLLOUT;
                } else {
                    revents = fds[i].events & (POLLIN | POLLOUT);
                }
            }
            fds[i].revents = revents;
            ready += revents != 0;
        }
        if (ready ||
            (timeout >= 0 &&
             sf_monotonic_ns() - start >= (uint64_t)timeout * 1000000u))
            return ready;
        Sleep(1);
    }
}

// WSAPoll rejects POLLRDBAND and POLLPRI on some providers: ask for the
// normal-data events only (POLLIN covers POLLRDNORM in revents).
int os_poll(struct pollfd *fds, nfds_t count, int timeout)
{
    if (!count) {
        if (timeout > 0)
            Sleep((DWORD)timeout);
        return 0;
    }
    enum { STACK = 64 };
    short saved[STACK];
    if (count > STACK)
        return fail_errno(EINVAL);
    for (nfds_t i = 0; i < count; i++)
        if (!is_socket((int)(intptr_t)fds[i].fd))
            return poll_mixed(fds, count, timeout);
    for (nfds_t i = 0; i < count; i++) {
        saved[i] = fds[i].events;
        fds[i].events = (short)((saved[i] & POLLIN ? POLLRDNORM : 0) |
                                (saved[i] & POLLOUT ? POLLWRNORM : 0));
    }
    int ready = WSAPoll(fds, count, timeout);
    int error = WSAGetLastError();
    for (nfds_t i = 0; i < count; i++)
        fds[i].events = saved[i];
    return ready == SOCKET_ERROR ? fail_errno(wsa_errno(error)) : ready;
}

#else
typedef int os_win_unused; // ISO C forbids an empty translation unit
#endif
