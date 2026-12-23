#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // mkstemp
#include "p9_client.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// A forked child serves sf_p9_handle over a socketpair and can break one
// reply (or request) on purpose; semfsd itself is spawned for the real socket.
// Windows has neither fork nor socketpair: this program runs again as the
// child and connects to a socket the parent listens on.
enum {
    M_NONE,
    M_DIE, // close without a reply
    M_HANG, // never reply
    M_HALF, // half a reply, then close
    M_SIZE_SMALL, // size field below the header
    M_SIZE_BIG, // size field above msize
    M_TRAILING, // one extra byte inside the frame
    M_SHORT, // frame one byte shorter than its body
    M_TAG,
    M_TYPE,
    M_ERROR_LEN, // Rerror whose string runs past the frame
    M_COUNT, // Rread/Rwrite count one above the request
    M_HALF_WRITE, // server stores only half of a Twrite, says so in Rwrite
    M_NAME_SLASH, // directory entry name with '/'
    M_STAT_SIZE, // stat entry size off by one
    M_VERSION, // Rversion names another protocol
    M_MSIZE, // Rversion msize below the minimum
    M_CLUNK_ERROR, // Rerror for a Tclunk
    M_OVERSIZE, // well-formed Rstat larger than msize
    M_VERSION_LONG, // Rversion "9P2000.u": same prefix, other protocol
    M_ZERO_WRITE, // Rwrite count 0
    M_FLIP, // flip one bit of the reply
    M_STAT_TRAILING, // Rstat entry one byte longer, every size agrees
    M_QID_TYPE, // Rattach root qid of type 0x01, not a directory
    M_TRICKLE, // the reply one byte per 100 ms
    M_WRITE_ERROR // Rerror without applying the Twrite
};

typedef struct {
    uint8_t type; // request type to act on
    int nth; // which one of that type (0 = first)
    int mode;
    uint32_t msize; // cap on the negotiated msize; 0: none
    unsigned seed; // M_FLIP
} Script;

static SfP9Client client;
static SfWal child_wal;
static SfIndex child_index;
static SfP9Session child_session;
static uint8_t request[SF_P9_MAX_MSG], response[SF_P9_MAX_MSG];

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static bool io_all(int fd, uint8_t *p, size_t len, bool out)
{
    while (len) {
        ssize_t n = out ? write(fd, p, len) : read(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static void corrupt(const Script *s, size_t *len)
{
    uint32_t size = (uint32_t)*len;
    switch (s->mode) {
    case M_SIZE_SMALL:
        wr32(response, 6);
        break;
    case M_SIZE_BIG:
        wr32(response, SF_P9_MAX_MSG + 1);
        break;
    case M_TRAILING:
        response[size] = 0;
        wr32(response, size + 1);
        *len = size + 1;
        break;
    case M_SHORT:
        wr32(response, size - 1);
        *len = size - 1;
        break;
    case M_TAG:
        response[5] ^= 1;
        break;
    case M_TYPE:
        response[4] = response[4] == SF_P9_RREAD ? SF_P9_RSTAT : SF_P9_RREAD;
        break;
    case M_ERROR_LEN:
        response[4] = SF_P9_RERROR;
        response[7] = 0xff;
        response[8] = 0x00;
        wr32(response, 9);
        *len = 9;
        break;
    case M_COUNT: // Tread and Twrite both carry count at offset 19
        wr32(response + 7, rd32(request + 19) + 1);
        if (response[4] == SF_P9_RREAD) { // a whole frame, one byte too many
            response[size] = 'x';
            wr32(response, size + 1);
            *len = size + 1;
        }
        break;
    case M_NAME_SLASH:
        response[54] = '/'; // first entry: 11 header + 2 size + 39 + 2 len
        break;
    case M_STAT_SIZE: // Rstat: after nstat; Rread: after count
        response[response[4] == SF_P9_RSTAT ? 9 : 11]++;
        break;
    case M_VERSION:
        response[response[4] == SF_P9_RVERSION ? 18 : 4] = 'X';
        break;
    case M_MSIZE:
        wr32(response + 7, 100);
        break;
    case M_CLUNK_ERROR:
        response[4] = SF_P9_RERROR;
        response[7] = 3;
        response[8] = 0;
        memcpy(response + 9, "bad", 3);
        wr32(response, 12);
        *len = 12;
        break;
    case M_OVERSIZE: { // name "f" becomes 300 bytes; every size agrees
        size_t grow = 299;
        memmove(response + 53 + grow, response + 53, size - 53);
        memset(response + 52, 'a', grow + 1);
        response[50] = (uint8_t)(300 & 0xff);
        response[51] = (uint8_t)(300 >> 8);
        uint16_t stat = (uint16_t)(response[9] | response[10] << 8);
        stat = (uint16_t)(stat + grow);
        response[7] = (uint8_t)(stat + 2);
        response[8] = (uint8_t)((stat + 2) >> 8);
        response[9] = (uint8_t)stat;
        response[10] = (uint8_t)(stat >> 8);
        wr32(response, (uint32_t)(size + grow));
        *len = size + grow;
        break;
    }
    case M_VERSION_LONG:
        memcpy(response + 13, "9P2000.u", 8);
        response[11] = 8;
        wr32(response, 21);
        *len = 21;
        break;
    case M_ZERO_WRITE:
        wr32(response + 7, 0);
        break;
    case M_FLIP: {
        unsigned r = s->seed * 2654435761u;
        response[(r >> 3) % size] ^= (uint8_t)(1u << (r & 7));
        break;
    }
    case M_STAT_TRAILING:
        response[size] = 0;
        response[7]++; // nstat and stat size: both small, low bytes suffice
        response[9]++;
        wr32(response, size + 1);
        *len = size + 1;
        break;
    case M_QID_TYPE:
        response[7] = 0x01;
        break;
    }
}

// Named by the parent: a child killed before it unlinks its WAL would
// otherwise leave the file in /tmp.
static char child_path[32];

static void serve(int fd, const Script *s)
{
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
    alarm(30); // an aborted test leaves no orphan
#endif
    assert(sf_wal_open(&child_wal, child_path, true, true));
    assert(unlink(child_path) == 0); // the open fd is all the WAL needs
    assert(sf_index_load(&child_index, &child_wal));
    assert(sf_p9_init(&child_session, &child_wal, &child_index));
    int seen = 0, last_tag = -1;
    for (;;) {
        if (!io_all(fd, request, 4, false))
            _exit(0);
        uint32_t size = rd32(request);
        if (size < 7 || size > sizeof request ||
            !io_all(fd, request + 4, size - 4, false))
            _exit(1);
        // Tversion carries NOTAG (version(5)); other tags change per request
        // so a late reply cannot pass for the next one.
        uint16_t tag = (uint16_t)(request[5] | request[6] << 8);
        if (request[4] == SF_P9_TVERSION) {
            assert(tag == SF_P9_NOTAG);
        } else {
            assert(tag != SF_P9_NOTAG && tag != last_tag);
            last_tag = tag;
        }
        // Twstat: n[2] counts the stat, whose own size[2] excludes itself.
        if (request[4] == SF_P9_TWSTAT)
            assert(size >= 15 &&
                   (request[11] | request[12] << 8) == (int)size - 13 &&
                   (request[13] | request[14] << 8) == (int)size - 15);
        if (request[4] == SF_P9_TVERSION && s->msize &&
            rd32(request + 7) > s->msize)
            wr32(request + 7, s->msize);
        bool hit = s->mode != M_NONE && request[4] == s->type &&
                   seen++ == s->nth;
        if (hit && s->mode == M_DIE)
            _exit(0);
        if (hit && s->mode == M_HANG)
            for (;;)
#ifdef _WIN32
                Sleep(INFINITE);
#else
                pause();
#endif
        if (hit && s->mode == M_HALF_WRITE) {
            uint32_t count = rd32(request + 19), half = count / 2;
            wr32(request + 19, half);
            wr32(request, size - (count - half));
        }
        if (hit && s->mode == M_WRITE_ERROR) {
            const char *text = "write failed";
            size_t text_len = strlen(text);
            response[4] = SF_P9_RERROR;
            response[5] = request[5];
            response[6] = request[6];
            response[7] = (uint8_t)text_len;
            response[8] = (uint8_t)(text_len >> 8);
            memcpy(response + 9, text, text_len);
            wr32(response, (uint32_t)(9 + text_len));
            if (!io_all(fd, response, 9 + text_len, true))
                _exit(0);
            continue;
        }
        size_t len = 0;
        if (!sf_p9_handle(&child_session, request, size, response,
                          sizeof response, &len))
            _exit(1);
        if (hit && s->mode == M_TRICKLE) {
            for (size_t i = 0; i < len; i++) {
                struct timespec pause = {0, 100000000L};
                nanosleep(&pause, NULL);
                if (!io_all(fd, response + i, 1, true))
                    _exit(0);
            }
            continue;
        }
        if (hit && s->mode == M_HALF) {
            (void)io_all(fd, response, len / 2, true);
            _exit(0);
        }
        if (hit)
            corrupt(s, &len);
        if (!io_all(fd, response, len, true))
            _exit(0);
    }
}

#ifdef _WIN32
static struct sockaddr_un unix_address(const char *path)
{
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    assert(strlen(path) < sizeof a.sun_path);
    strcpy(a.sun_path, path);
    return a;
}

// The child side of start: argv holds the script, the WAL and the socket.
static void serve_child(char **argv)
{
    Script s = {(uint8_t)atoi(argv[2]), atoi(argv[3]), atoi(argv[4]),
                (uint32_t)strtoul(argv[5], NULL, 10),
                (unsigned)strtoul(argv[6], NULL, 10)};
    assert(strlen(argv[7]) < sizeof child_path);
    strcpy(child_path, argv[7]);
    struct sockaddr_un a = unix_address(argv[8]);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0);
    serve(fd, &s);
}
#endif

static pid_t start(Script s, int timeout_ms, int *adopt_rc)
{
    int sv[2];
    strcpy(child_path, "/tmp/semfs-client-XXXXXX");
    int tmp = mkstemp(child_path);
    assert(tmp >= 0 && close(tmp) == 0 && unlink(child_path) == 0);
    fflush(NULL);
#ifdef _WIN32
    char sock[sizeof child_path + 5], text[5][16];
    snprintf(sock, sizeof sock, "%s.sock", child_path);
    struct sockaddr_un a = unix_address(sock);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&a, sizeof a) == 0 &&
           listen(listener, 1) == 0);
    snprintf(text[0], sizeof text[0], "%u", s.type);
    snprintf(text[1], sizeof text[1], "%d", s.nth);
    snprintf(text[2], sizeof text[2], "%d", s.mode);
    snprintf(text[3], sizeof text[3], "%u", (unsigned)s.msize);
    snprintf(text[4], sizeof text[4], "%u", s.seed);
    char *args[] = {"test_p9_client", "--serve", text[0], text[1], text[2],
                    text[3], text[4], child_path, sock, NULL};
    pid_t pid = os_spawn(os_self(), args, -1, -1, -1);
    assert(pid >= 0);
    struct pollfd p = {listener, POLLIN, 0};
    assert(poll(&p, 1, 10000) == 1); // a child that died never connects
    sv[0] = accept(listener, NULL, NULL);
    assert(sv[0] >= 0 && close(listener) == 0 && unlink(sock) == 0);
#else
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(sv[0]);
        serve(sv[1], &s);
    }
    close(sv[1]);
#endif
    sf_p9c_init(&client, NULL, timeout_ms);
    int rc = sf_p9c_adopt(&client, sv[0]);
    if (adopt_rc)
        *adopt_rc = rc;
    else
        assert(rc == 0);
    return pid;
}

static void stop(pid_t pid)
{
    sf_p9c_close(&client);
    assert(client.fd < 0);
    kill(pid, SIGKILL); // a hung child would never see EOF
    assert(waitpid(pid, NULL, 0) == pid);
    assert(unlink(child_path) == 0 || errno == ENOENT);
}

static Script plain(void)
{
    Script s = {0, 0, M_NONE, 0, 0};
    return s;
}

static int open_close(const char *path, int flags)
{
    uint32_t handle = 0;
    int rc = sf_p9c_open_handle(&client, path, flags, &handle);
    return rc ? rc : sf_p9c_clunk_handle(&client, handle);
}

static void put_file(const char *path, const char *text)
{
    int rc = sf_p9c_create(&client, path, false);
    assert(rc == 0 || rc == -EEXIST);
    assert(open_close(path, O_WRONLY | O_TRUNC) == 0);
    assert(sf_p9c_write(&client, path, 0, text, strlen(text)) ==
           (int)strlen(text));
}

static bool file_is(const char *path, const void *want, size_t len)
{
    static uint8_t buf[SF_WAL_VALUE_MAX + 16];
    size_t got = 0;
    bool is_dir = true;
    uint64_t size = 0;
    return sf_p9c_read(&client, path, 0, buf, sizeof buf, &got) == 0 &&
           got == len && !memcmp(buf, want, len) &&
           sf_p9c_getattr(&client, path, &is_dir, &size) == 0 && !is_dir &&
           size == len;
}

typedef struct {
    char names[64][32];
    bool dirs[64];
    int count, stop_after;
} Listing;

static int collect(void *arg, const char *name, bool is_dir, uint64_t size)
{
    (void)size;
    Listing *l = arg;
    assert(l->count < 64 && strlen(name) < 32);
    strcpy(l->names[l->count], name);
    l->dirs[l->count++] = is_dir;
    return l->stop_after && l->count == l->stop_after;
}

static void test_operations(uint32_t msize)
{
    Script s = plain();
    s.msize = msize;
    pid_t pid = start(s, 5000, NULL);
    assert(client.msize == (msize ? msize : SF_P9_MAX_MSG));
#ifndef _WIN32
    // The socket must not leak into programs the caller execs.
    assert(fcntl(client.fd, F_GETFD) & FD_CLOEXEC);
#endif
    bool is_dir = false;
    uint64_t size = 1;
    assert(sf_p9c_getattr(&client, "/", &is_dir, &size) == 0 && is_dir &&
           size == 0);
    assert(sf_p9c_getattr(&client, "/none", &is_dir, &size) == -ENOENT);

    // create, mkdir and their errors
    assert(sf_p9c_create(&client, "/d", true) == 0);
    assert(sf_p9c_create(&client, "/d/f", false) == 0);
    assert(sf_p9c_create(&client, "/d/f", false) == -EEXIST);
    assert(sf_p9c_create(&client, "/d", true) == -EEXIST);
    assert(sf_p9c_create(&client, "/", true) == -EEXIST);
    assert(sf_p9c_create(&client, "/none/f", false) == -ENOENT);
    assert(sf_p9c_create(&client, "/d/f/g", false) == -ENOTDIR);
    assert(sf_p9c_getattr(&client, "/d/f", &is_dir, &size) == 0 &&
           !is_dir && size == 0);

    // write is pwrite: overwrite in place, extend, zero-fill a hole
    assert(sf_p9c_write(&client, "/d/f", 0, "hello", 5) == 5);
    assert(sf_p9c_write(&client, "/d/f", 1, "X", 1) == 1);
    assert(file_is("/d/f", "hXllo", 5));
    assert(sf_p9c_write(&client, "/d/f", 7, "Z", 1) == 1);
    assert(file_is("/d/f", "hXllo\0\0Z", 8));
    assert(sf_p9c_write(&client, "/d", 0, "x", 1) == -EISDIR);
    assert(sf_p9c_write(&client, "/none", 0, "x", 1) == -ENOENT);
    size_t got = 9;
    char small[4];
    assert(sf_p9c_read(&client, "/d/f", 6, small, sizeof small, &got) == 0 &&
           got == 2 && !memcmp(small, "\0Z", 2));
    assert(sf_p9c_read(&client, "/d/f", 100, small, sizeof small, &got) ==
               0 &&
           got == 0);
    assert(sf_p9c_read(&client, "/d", 0, small, sizeof small, &got) ==
           -EISDIR);
    assert(sf_p9c_read(&client, "/none", 0, small, 1, &got) == -ENOENT);

    // truncate and O_TRUNC
    assert(sf_p9c_truncate(&client, "/d/f", 3) == 0);
    assert(file_is("/d/f", "hXl", 3));
    assert(sf_p9c_truncate(&client, "/d/f", 5) == 0);
    assert(file_is("/d/f", "hXl\0\0", 5));
    assert(sf_p9c_truncate(&client, "/d", 0) == -EISDIR);
    assert(sf_p9c_truncate(&client, "/none", 0) == -ENOENT);
    assert(open_close("/d/f", O_RDONLY | O_TRUNC) == 0);
    assert(file_is("/d/f", "hXl\0\0", 5));
    assert(open_close("/d/f", O_RDWR) == 0);
    assert(file_is("/d/f", "hXl\0\0", 5));
    assert(open_close("/d/f", O_WRONLY | O_TRUNC) == 0);
    assert(file_is("/d/f", "", 0));
    put_file("/d/f", "abc");
    assert(open_close("/d/f", O_RDWR | O_TRUNC) == 0);
    assert(file_is("/d/f", "", 0));
    assert(open_close("/d", O_RDONLY) == 0);
    assert(open_close("/d", O_WRONLY) == -EISDIR);
    assert(open_close("/none", O_RDONLY) == -ENOENT);

    // The largest file crosses msize on both write and read.
    static uint8_t big[SF_INLINE_MAX];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 31 + i / 251);
    assert(sf_p9c_write(&client, "/d/f", 0, big, sizeof big) ==
           (int)sizeof big);
    assert(file_is("/d/f", big, sizeof big));
    static uint8_t back[SF_INLINE_MAX];
    assert(sf_p9c_read(&client, "/d/f", 1000, back, sizeof back, &got) == 0 &&
           got == sizeof big - 1000 && !memcmp(back, big + 1000, got));

    // readdir: sorted, types, spans several Rreads at a small msize
    Listing l;
    memset(&l, 0, sizeof l);
    char name[32];
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof name, "/d/n%02d", i);
        assert(sf_p9c_create(&client, name, i % 3 == 0) == 0);
    }
    assert(sf_p9c_readdir(&client, "/d", collect, &l) == 0);
    assert(l.count == 21 && !strcmp(l.names[20], "n19") &&
           !strcmp(l.names[0], "f") && !l.dirs[0]);
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof name, "n%02d", i);
        assert(!strcmp(l.names[i + 1], name) && l.dirs[i + 1] == (i % 3 == 0));
    }
    memset(&l, 0, sizeof l);
    l.stop_after = 2;
    assert(sf_p9c_readdir(&client, "/d", collect, &l) == 0 && l.count == 2);
    memset(&l, 0, sizeof l);
    assert(sf_p9c_readdir(&client, "/", collect, &l) == 0 && l.count == 1 &&
           !strcmp(l.names[0], "d") && l.dirs[0]);
    assert(sf_p9c_readdir(&client, "/d/f", collect, &l) == -ENOTDIR);
    assert(sf_p9c_readdir(&client, "/none", collect, &l) == -ENOENT);

    // unlink and rmdir
    assert(sf_p9c_unlink(&client, "/d/n01") == 0);
    assert(sf_p9c_getattr(&client, "/d/n01", &is_dir, &size) == -ENOENT);
    assert(sf_p9c_unlink(&client, "/d/n01") == -ENOENT);
    assert(sf_p9c_unlink(&client, "/d/n00") == -EISDIR);
    assert(sf_p9c_rmdir(&client, "/d/n02") == -ENOTDIR);
    assert(sf_p9c_rmdir(&client, "/d") == -ENOTEMPTY);
    assert(sf_p9c_rmdir(&client, "/d/n00") == 0);
    assert(sf_p9c_rmdir(&client, "/d/n00") == -ENOENT);

    // rename: atomic over an existing name of the same type, and across
    // directories; a non-empty source directory is EXDEV
    put_file("/d/a", "A");
    put_file("/d/b", "B");
    assert(sf_p9c_create(&client, "/e", true) == 0);
    assert(sf_p9c_rename(&client, "/d/a", "/d/c", false) == 0);
    assert(sf_p9c_getattr(&client, "/d/a", &is_dir, &size) == -ENOENT);
    assert(file_is("/d/c", "A", 1));
    assert(sf_p9c_rename(&client, "/d/c", "/d/c", false) == 0);
    assert(sf_p9c_rename(&client, "/d/c", "/d/b", true) == -EEXIST);
    assert(sf_p9c_rename(&client, "/d/c", "/d/fresh", true) == 0);
    assert(sf_p9c_rename(&client, "/d/fresh", "/d/c", false) == 0);
    assert(file_is("/d/b", "B", 1));
    assert(sf_p9c_rename(&client, "/d/c", "/d/b", false) == 0);
    assert(file_is("/d/b", "A", 1));
    assert(sf_p9c_getattr(&client, "/d/c", &is_dir, &size) == -ENOENT);
    assert(sf_p9c_rename(&client, "/d/b", "/e/b", false) == 0);
    assert(file_is("/e/b", "A", 1));
    assert(sf_p9c_getattr(&client, "/d/b", &is_dir, &size) == -ENOENT);
    assert(sf_p9c_rename(&client, "/e/b", "/d/none/x", false) == -ENOENT);
    assert(sf_p9c_rename(&client, "/d/none", "/d/x", false) == -ENOENT);
    assert(sf_p9c_rename(&client, "/e/b", "/d/n03", false) == -EISDIR);
    assert(sf_p9c_rename(&client, "/d/n03", "/e/b", false) == -ENOTDIR);
    assert(sf_p9c_rename(&client, "/d/n03", "/d/m03", false) == 0);
    assert(sf_p9c_rename(&client, "/d/m03", "/d/n06", false) == 0); // empty
    assert(sf_p9c_getattr(&client, "/d/m03", &is_dir, &size) == -ENOENT);
    put_file("/d/n09/f", "F");
    assert(sf_p9c_rename(&client, "/d/n06", "/d/n09", false) == -ENOTEMPTY);
    assert(sf_p9c_rename(&client, "/d/n06", "/d/n06/x", false) == -EINVAL);
    assert(sf_p9c_rename(&client, "/d", "/moved", false) == -EXDEV);
    assert(sf_p9c_rename(&client, "/", "/x", false) == -EBUSY);
    assert(file_is("/e/b", "A", 1) && file_is("/d/n09/f", "F", 1));
    assert(sf_p9c_getattr(&client, "/d/n06", &is_dir, &size) == 0 && is_dir);

    // Deeper than one Twalk (16 names) and malformed paths.
    char deep[SF_P9_PATH_MAX] = "";
    for (int i = 0; i < 20; i++) {
        strcat(deep, "/x");
        assert(sf_p9c_create(&client, deep, true) == 0);
    }
    strcat(deep, "/leaf");
    put_file(deep, "deep");
    assert(file_is(deep, "deep", 4));
    strcpy(deep + strlen(deep) - 4, "none");
    assert(sf_p9c_getattr(&client, deep, &is_dir, &size) == -ENOENT);
    assert(sf_p9c_getattr(&client, "d", &is_dir, &size) == -EINVAL);
    assert(sf_p9c_getattr(&client, "/d//f", &is_dir, &size) == -EINVAL);
    assert(sf_p9c_getattr(&client, "/d/../d", &is_dir, &size) == -EINVAL);
    assert(sf_p9c_getattr(&client, "/d/", &is_dir, &size) == -EINVAL);
    // Only "." and ".." are reserved: "x." is a name the server judges.
    assert(sf_p9c_getattr(&client, "/d/x.", &is_dir, &size) == -ENOENT);
    memset(deep, 'a', 300);
    deep[0] = '/';
    deep[300] = 0;
    assert(sf_p9c_getattr(&client, deep, &is_dir, &size) == -ENAMETOOLONG);
    assert(client.fd >= 0); // errors so far were answers, not breakage
    stop(pid);
}

// Each malformed or missing reply fails the call with EIO and drops the
// connection; with no socket path the next call is ENOTCONN.
static void expect_broken(Script s, int (*op)(void))
{
    pid_t pid = start(s, 2000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    assert(sf_p9c_write(&client, "/f", 0, "data", 4) == 4);
    assert(sf_p9c_create(&client, "/dir", true) == 0);
    assert(sf_p9c_create(&client, "/dir/x", false) == 0);
    int rc = op();
    assert(rc == -EIO);
    assert(client.fd < 0);
    bool is_dir = false;
    uint64_t size = 0;
    assert(sf_p9c_getattr(&client, "/f", &is_dir, &size) == -ENOTCONN);
    stop(pid);
}

static int op_read(void)
{
    char buf[8];
    size_t got = 0;
    return sf_p9c_read(&client, "/f", 0, buf, sizeof buf, &got);
}

static int op_read_two(void)
{
    char buf[2];
    size_t got = 0;
    return sf_p9c_read(&client, "/f", 0, buf, sizeof buf, &got);
}

static int op_write(void)
{
    return sf_p9c_write(&client, "/f", 0, "new", 3);
}

static int op_stat(void)
{
    bool is_dir = false;
    uint64_t size = 0;
    return sf_p9c_getattr(&client, "/f", &is_dir, &size);
}

static int op_list(void)
{
    Listing l;
    memset(&l, 0, sizeof l);
    return sf_p9c_readdir(&client, "/dir", collect, &l);
}

static int op_missing(void) // Rerror path
{
    bool is_dir = false;
    uint64_t size = 0;
    return sf_p9c_getattr(&client, "/none", &is_dir, &size);
}

static int op_rename(void)
{
    return sf_p9c_rename(&client, "/f", "/g", false);
}

static int op_trunc(void)
{
    return open_close("/f", O_WRONLY | O_TRUNC);
}

static Script at(uint8_t type, int nth, int mode)
{
    Script s = {type, nth, mode, 0, 0};
    return s;
}

static void test_malformed(void)
{
    // Twalk 0-3 and Tclunk 0-3 are used by the setup in expect_broken.
    const int modes[] = {M_DIE, M_HALF, M_SIZE_SMALL, M_SIZE_BIG,
                         M_TRAILING, M_SHORT, M_TAG, M_TYPE};
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        expect_broken(at(SF_P9_TREAD, 0, modes[i]), op_read);
        expect_broken(at(SF_P9_TWRITE, 1, modes[i]), op_write);
        expect_broken(at(SF_P9_TSTAT, 0, modes[i]), op_stat);
        expect_broken(at(SF_P9_TWALK, 4, modes[i]), op_stat);
        expect_broken(at(SF_P9_TCLUNK, 4, modes[i]), op_stat);
        expect_broken(at(SF_P9_TWSTAT, 0, modes[i]), op_rename);
        expect_broken(at(SF_P9_TOPEN, 1, modes[i]), op_trunc);
    }
    expect_broken(at(SF_P9_TWALK, 4, M_ERROR_LEN), op_missing);
    expect_broken(at(SF_P9_TREAD, 0, M_COUNT), op_read_two);
    expect_broken(at(SF_P9_TWRITE, 1, M_COUNT), op_write);
    expect_broken(at(SF_P9_TREAD, 0, M_NAME_SLASH), op_list);
    expect_broken(at(SF_P9_TREAD, 0, M_STAT_SIZE), op_list);
    expect_broken(at(SF_P9_TSTAT, 0, M_STAT_SIZE), op_stat);
    expect_broken(at(SF_P9_TSTAT, 0, M_STAT_TRAILING), op_stat);
    // A refused clunk (a failed commit) fails its call only: the fid is gone
    // either way (clunk(5)), and other handles stay open.
    pid_t refused = start(at(SF_P9_TCLUNK, 1, M_CLUNK_ERROR), 2000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    uint32_t held = 0;
    assert(sf_p9c_open_handle(&client, "/f", O_RDWR, &held) == 0);
    assert(op_write() == -EIO && client.fd >= 0);
    assert(sf_p9c_write_handle(&client, held, 0, "ok", 2) == 2);
    assert(sf_p9c_clunk_handle(&client, held) == 0);
    stop(refused);

    // A refused handshake leaves the client unconnected.
    Script oversize = at(SF_P9_TSTAT, 0, M_OVERSIZE);
    oversize.msize = 256;
    expect_broken(oversize, op_stat);

    const int handshake[] = {M_VERSION, M_VERSION_LONG, M_MSIZE, M_DIE,
                             M_TAG, M_SIZE_BIG, M_TRAILING, M_QID_TYPE};
    for (size_t i = 0; i < sizeof handshake / sizeof handshake[0]; i++) {
        int rc = 0;
        pid_t pid = start(at(SF_P9_TVERSION, 0, handshake[i]), 2000, &rc);
        assert(rc == -EIO && client.fd < 0);
        stop(pid);
        pid = start(at(SF_P9_TATTACH, 0, handshake[i]), 2000, &rc);
        assert(rc == -EIO && client.fd < 0);
        stop(pid);
    }

    // A server that stops answering costs one timeout, not a hang. The setup
    // create commits, which can take longer than 300 ms on a slow disk.
    pid_t pid = start(at(SF_P9_TWRITE, 0, M_HANG), 5000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    client.timeout_ms = 300;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(sf_p9c_write(&client, "/f", 0, "x", 1) == -EIO);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double waited = (double)(t1.tv_sec - t0.tv_sec) +
                    (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    assert(waited >= 0.25 && waited < 5);
    assert(client.fd < 0);
    stop(pid);

    // Nor does one that answers a byte at a time: the timeout covers the
    // whole call. The call starts in the first 100 ms of a second of the
    // monotonic clock, so a deadline kept in whole seconds would run ~1 s.
    pid = start(at(SF_P9_TWRITE, 0, M_TRICKLE), 5000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    client.timeout_ms = 300;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (t0.tv_nsec < 100000000L)
            break;
        struct timespec pause = {0, 1000000000L - t0.tv_nsec};
        nanosleep(&pause, NULL);
    }
    assert(sf_p9c_write(&client, "/f", 0, "x", 1) == -EIO);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    waited = (double)(t1.tv_sec - t0.tv_sec) +
             (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    assert(waited >= 0.25 && waited < 0.85);
    assert(client.fd < 0);
    stop(pid);
}

// A server that closes mid-call fails it at once, not after the timeout;
// a client socket that is fd 0 is used and closed like any other.
static void test_peer_close(void)
{
    pid_t pid = start(at(SF_P9_TREAD, 0, M_DIE), 5000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(op_read() == -EIO && client.fd < 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double waited = (double)(t1.tv_sec - t0.tv_sec) +
                    (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    assert(waited < 2.5); // the timeout is 5 s
    stop(pid);
#ifndef _WIN32 // POSIX fd numbering: the lowest free one
    int saved = dup(0);
    assert(saved > 0 && close(0) == 0);
    pid = start(at(SF_P9_TCLUNK, 0, M_DIE), 2000, NULL);
    assert(client.fd == 0);
    assert(sf_p9c_create(&client, "/f", false) == -EIO && client.fd < 0);
    assert(fcntl(0, F_GETFD) < 0 && errno == EBADF);
    stop(pid);
    assert(dup2(saved, 0) == 0 && close(saved) == 0);
#endif
}

// A short Rwrite is legal 9P: the client must send the rest.
static void test_short_write(void)
{
    // No progress is an error, not a loop; the reply itself was well-formed.
    pid_t zero = start(at(SF_P9_TWRITE, 0, M_ZERO_WRITE), 2000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    assert(sf_p9c_write(&client, "/f", 0, "abc", 3) == -EIO);
    assert(client.fd >= 0);
    stop(zero);

    pid_t pid = start(at(SF_P9_TWRITE, 0, M_HALF_WRITE), 2000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    assert(sf_p9c_write(&client, "/f", 0, "abcdefgh", 8) == 8);
    assert(file_is("/f", "abcdefgh", 8));
    stop(pid);
}

// Random bit flips in one reply: the client answers with 0 or an errno,
// never crashes, and either keeps a usable connection or drops it.
static void test_fuzz(unsigned rounds)
{
    const uint8_t types[] = {SF_P9_TWALK, SF_P9_TSTAT, SF_P9_TREAD,
                             SF_P9_TWRITE, SF_P9_TCLUNK, SF_P9_TCREATE,
                             SF_P9_TWSTAT, SF_P9_TREMOVE, SF_P9_TOPEN,
                             SF_P9_TVERSION, SF_P9_TATTACH};
    for (unsigned seed = 1; seed <= rounds; seed++) {
        Script s = {types[seed % sizeof types], (int)(seed / 11 % 3), M_FLIP,
                    seed % 2 ? 256 : 0, seed};
        int rc = 0;
        pid_t pid = start(s, 50, &rc); // a flipped size only costs a timeout
        if (!rc) {
            Listing l;
            char buf[64];
            size_t got = 0;
            bool is_dir = false;
            uint64_t size = 0;
            (void)sf_p9c_create(&client, "/d", true);
            (void)sf_p9c_create(&client, "/d/f", false);
            (void)sf_p9c_write(&client, "/d/f", 0, "content", 7);
            (void)sf_p9c_read(&client, "/d/f", 0, buf, sizeof buf, &got);
            assert(got <= sizeof buf);
            memset(&l, 0, sizeof l);
            (void)sf_p9c_readdir(&client, "/d", collect, &l);
            (void)sf_p9c_getattr(&client, "/d/f", &is_dir, &size);
            (void)open_close("/d/f", O_WRONLY | O_TRUNC);
            (void)sf_p9c_rename(&client, "/d/f", "/d/g", false);
            rc = sf_p9c_unlink(&client, "/d/g");
            assert(rc <= 0);
            rc = sf_p9c_rmdir(&client, "/d");
            assert(rc <= 0);
        }
        stop(pid);
    }
}

static pid_t spawn_semfsd(const char *wal, const char *sock)
{
    fflush(NULL);
    char *args[] = {"semfsd", "--wal", (char *)wal, "--socket", (char *)sock,
                    NULL};
#ifdef _WIN32
    pid_t pid = os_spawn("./semfsd", args, -1, -1, -1);
    assert(pid >= 0);
#else
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(300); // survives execv: an aborted test leaves no orphan daemon
        execv("./semfsd", args);
        _exit(127);
    }
#endif
    for (int i = 0; i < 500; i++) {
        if (sf_p9c_connect(&client) == 0)
            return pid;
        struct timespec ts = {0, 10 * 1000000L};
        nanosleep(&ts, NULL);
    }
    assert(!"semfsd did not come up");
    return -1;
}

// A listener whose backlog is full: Linux makes a blocking connect wait for
// room (BSD and macOS refuse it), so the client connects nonblocking.
static void test_full_backlog(void)
{
#ifndef _WIN32
    char path[] = "/tmp/semfs-backlog-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, path);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&a, sizeof a) == 0 &&
           listen(listener, 0) == 0);
    int queued[64];
    unsigned count = 0;
    bool full = false;
    while (!full && count < 64) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        assert(fd >= 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0 ||
            errno == EINPROGRESS) {
            queued[count++] = fd;
        } else {
            full = true;
            close(fd);
        }
    }
    if (full) {
        SfP9Client c;
        sf_p9c_init(&c, path, 300);
        alarm(10); // a blocking connect ends the test here
        assert(sf_p9c_connect(&c) < 0 && c.fd < 0);
        alarm(0);
    }
    while (count)
        close(queued[--count]);
    assert(close(listener) == 0 && unlink(path) == 0);
#endif
}

// A write whose later fragment fails reports the bytes already staged.
static void test_partial_write(void)
{
    size_t max = SF_P9_MAX_MSG - 23;
    size_t len = max + 100;
    static uint8_t data[SF_P9_MAX_MSG + 100];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i % 251);

    pid_t pid = start(at(SF_P9_TWRITE, 1, M_WRITE_ERROR), 2000, NULL);
    assert(sf_p9c_create(&client, "/f", false) == 0);
    uint32_t handle = 0;
    assert(sf_p9c_open_handle(&client, "/f", O_RDWR, &handle) == 0);
    assert(sf_p9c_write_handle(&client, handle, 0, data, len) == (int)max);
    assert(sf_p9c_sync_handle(&client, handle) == 0);
    assert(file_is("/f", data, max));
    assert(sf_p9c_clunk_handle(&client, handle) == 0);
    stop(pid);

    pid = start(at(SF_P9_TWRITE, 1, M_WRITE_ERROR), 2000, NULL);
    assert(sf_p9c_create(&client, "/p", false) == 0);
    assert(sf_p9c_write(&client, "/p", 0, data, len) == (int)max);
    assert(file_is("/p", data, max));
    stop(pid);
}

// The real daemon: one writer, survives client loss, client reconnects.
static void test_semfsd(void)
{
    char wal[] = "/tmp/semfsd-client-XXXXXX";
    int fd = mkstemp(wal);
    assert(fd >= 0 && close(fd) == 0 && unlink(wal) == 0);
    char sock[sizeof wal + 5];
    snprintf(sock, sizeof sock, "%s.sock", wal);
    sf_p9c_init(&client, sock, 5000);
    // A peer's file with a name no client path can hold is left out.
    static SfIndex index;
    SfWal log;
    char name[SF_P9_NAME_MAX + 8] = "/long/";
    memset(name + 6, 'n', sizeof name - 7);
    assert(strlen(name) == SF_P9_NAME_MAX + 7);
    assert(sf_wal_open(&log, wal, true, true) && sf_index_load(&index, &log));
    assert(sf_index_write(&index, &log, name, 0, "x", 1, NULL) &&
           sf_index_write(&index, &log, "/long/a", 0, "x", 1, NULL) &&
           sf_index_write(&index, &log, "/long/z", 0, "x", 1, NULL) &&
           sf_wal_close(&log));
    pid_t pid = spawn_semfsd(wal, sock);
    Listing l;
    memset(&l, 0, sizeof l);
    assert(sf_p9c_readdir(&client, "/long", collect, &l) == 0 &&
           l.count == 2 && !strcmp(l.names[1], "z"));
    assert(sf_p9c_create(&client, "/notes", true) == 0);
    put_file("/notes/a", "kept");
    // The daemon dies: the call in flight fails, the next finds no server.
    assert(kill(pid, SIGKILL) == 0 && waitpid(pid, NULL, 0) == pid);
    assert(sf_p9c_write(&client, "/notes/a", 0, "lost", 4) == -EIO);
    bool is_dir = false;
    uint64_t size = 0;
    assert(sf_p9c_getattr(&client, "/notes/a", &is_dir, &size) == -ENOTCONN);
    pid = spawn_semfsd(wal, sock);
    sf_p9c_close(&client); // reconnect from a call, not from spawn_semfsd
#ifndef _WIN32
    int saved = dup(0); // the reconnect's socket() then returns fd 0
    assert(saved > 0 && close(0) == 0);
    assert(file_is("/notes/a", "kept", 4) && client.fd == 0);
#else
    assert(file_is("/notes/a", "kept", 4));
#endif
    put_file("/notes/b", "second");
    // Held handles: open, write, read, truncate, sync and clunk on one fid.
    assert(sf_p9c_create(&client, "/notes/h", false) == 0);
    uint32_t handle = 0;
    assert(sf_p9c_open_handle(&client, "/notes/h", O_RDWR, &handle) == 0);
    assert(sf_p9c_write_handle(&client, handle, 0, "abc", 3) == 3);
    assert(sf_p9c_write_handle(&client, handle, 3, "def", 3) == 3);
    uint8_t hbuf[16];
    size_t hgot = 0;
    assert(sf_p9c_read_handle(&client, handle, 0, hbuf, sizeof hbuf,
                              &hgot) == 0 &&
           hgot == 6 && !memcmp(hbuf, "abcdef", 6));
    assert(sf_p9c_truncate_handle(&client, handle, 4) == 0);
    assert(sf_p9c_sync_handle(&client, handle) == 0);
    assert(file_is("/notes/h", "abcd", 4));
    assert(sf_p9c_clunk_handle(&client, handle) == 0);
    assert(sf_p9c_clunk_handle(&client, handle) == -EBADF);
    assert(file_is("/notes/h", "abcd", 4));
    // A rename retargets a held handle on the source; a handle on the
    // displaced target is invalidated and cannot overwrite the new file.
    put_file("/notes/src", "AA");
    uint32_t moved = 0;
    assert(sf_p9c_open_handle(&client, "/notes/src", O_RDWR, &moved) == 0);
    assert(sf_p9c_rename(&client, "/notes/src", "/notes/dst", false) == 0);
    put_file("/notes/src", "NEW");
    assert(sf_p9c_write_handle(&client, moved, 0, "ZZ", 2) == 2);
    assert(sf_p9c_clunk_handle(&client, moved) == 0);
    assert(file_is("/notes/dst", "ZZ", 2));
    assert(file_is("/notes/src", "NEW", 3));
    put_file("/notes/tgt", "TT");
    uint32_t displaced = 0;
    assert(sf_p9c_open_handle(&client, "/notes/tgt", O_RDWR, &displaced) == 0);
    put_file("/notes/src2", "SS");
    assert(sf_p9c_rename(&client, "/notes/src2", "/notes/tgt", false) == 0);
    assert(sf_p9c_write_handle(&client, displaced, 0, "XX", 2) < 0);
    assert(file_is("/notes/tgt", "SS", 2));
    assert(sf_p9c_clunk_handle(&client, displaced) == 0);
    // All 30 held fids can be open at once; one more is refused.
    uint32_t many[32];
    for (unsigned i = 0; i < 30; i++) {
        assert(sf_p9c_open_handle(&client, "/notes/h", O_RDONLY,
                                  &many[i]) == 0);
    }
    assert(sf_p9c_open_handle(&client, "/notes/h", O_RDONLY, &handle) ==
           -EMFILE);
    for (unsigned i = 0; i < 30; i++)
        assert(sf_p9c_clunk_handle(&client, many[i]) == 0);
    // A handle from before a reconnect cannot name a fid of the new socket.
    uint32_t old_handle = 0, new_handle = 0;
    assert(sf_p9c_open_handle(&client, "/notes/h", O_RDONLY, &old_handle) ==
           0);
    sf_p9c_close(&client);
    assert(file_is("/notes/a", "kept", 4));
    assert(sf_p9c_open_handle(&client, "/notes/h", O_RDWR, &new_handle) == 0);
    assert(old_handle != new_handle);
    assert(sf_p9c_write_handle(&client, old_handle, 0, "x", 1) == -EBADF);
    assert(sf_p9c_clunk_handle(&client, old_handle) == -EBADF);
    assert(sf_p9c_sync_handle(&client, new_handle) == 0);
    assert(sf_p9c_clunk_handle(&client, new_handle) == 0);
    assert(kill(pid, SIGTERM) == 0 && waitpid(pid, NULL, 0) == pid);
    sf_p9c_close(&client);
#ifndef _WIN32
    assert(dup2(saved, 0) == 0 && close(saved) == 0);
#endif

    // Every acknowledged change is in the WAL semfsd wrote.
    static SfWal wal_check;
    static SfIndex index_check;
    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(sf_wal_open(&wal_check, wal, false, true) &&
           sf_index_load(&index_check, &wal_check));
    assert(sf_index_lookup(&index_check, "/notes/b", &value, &value_len) &&
           value_len == 6 && !memcmp(value, "second", 6));
    assert(sf_wal_close(&wal_check));
    assert(unlink(wal) == 0);
    (void)unlink(sock);
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    if (argc == 9 && !strcmp(argv[1], "--serve"))
        serve_child(argv);
#else
    (void)argc, (void)argv;
#endif
    test_operations(0);
    test_operations(256);
    test_malformed();
    test_short_write();
    test_peer_close();
    test_full_backlog();
    test_fuzz(132); // every type, at several positions and both msizes
    test_partial_write();
    test_semfsd();
    puts("p9 client tests passed");
    return 0;
}
