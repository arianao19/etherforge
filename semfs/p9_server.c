#define _POSIX_C_SOURCE 200809L
#include "p9_server.h"

#include <errno.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

int sf_p9_listen(const char *path)
{
    struct sockaddr_un address;
    size_t path_len = path ? strlen(path) : 0;
    // sun_path is 104 bytes on BSD/macOS and 108 on Linux.
    if (!path_len || path_len >= sizeof address.sun_path)
        return -1;
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, path_len + 1);
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || unlink(path) < 0)
            return -1;
    } else if (errno != ENOENT) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
#ifdef _WIN32
    // No umask: the owner-only DACL goes on before listen, and Windows
    // refuses connects until then.
    if (bind(fd, (const struct sockaddr *)&address, sizeof address) < 0) {
        close(fd);
        return -1;
    }
    if (chmod(path, 0600) < 0 || listen(fd, 4) < 0) {
        close(fd);
        unlink(path);
        return -1;
    }
#else
    // Owner-only from the first instant: no window between bind and chmod.
    mode_t mask = umask(077);
    int bound = bind(fd, (const struct sockaddr *)&address, sizeof address);
    umask(mask);
    if (bound < 0 || listen(fd, 4) < 0) {
        close(fd);
        return -1;
    }
    if (chmod(path, 0600) < 0) {
        close(fd);
        unlink(path);
        return -1;
    }
#endif
    return fd;
}
