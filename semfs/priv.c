// The one file that needs more than POSIX: no _POSIX_C_SOURCE, or the BSDs
// and macOS hide initgroups, pledge and unveil.
#if defined(__linux__) || defined(__CYGWIN__)
#define _DEFAULT_SOURCE
#define _BSD_SOURCE // the same before glibc 2.19
#endif
#include "priv.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#endif

bool sf_priv_drop(const char *user)
{
#ifdef _WIN32
    if (user)
        fprintf(stderr, "semfsd: --user does not exist on Windows\n");
    return !user;
#else
    if (!user) {
        if (!geteuid())
            fprintf(stderr, "semfsd: warning: running as root; use --user "
                            "NAME\n");
        return true;
    }
    const struct passwd *pw = getpwnam(user);
    if (!pw || !pw->pw_uid) {
        fprintf(stderr, "semfsd: --user %s: %s\n", user,
                pw ? "is root" : "no such user");
        return false;
    }
    uid_t uid = pw->pw_uid;
    gid_t gid = pw->pw_gid;
    if (geteuid() == uid && getuid() == uid)
        return true;
    // Groups first: they need root. As root, setgid and setuid also replace
    // the saved ids; the last line proves there is no way back.
    if (initgroups(user, gid) || setgid(gid) || setuid(uid)) {
        fprintf(stderr, "semfsd: --user %s: %s\n", user, strerror(errno));
        return false;
    }
    if (getuid() != uid || geteuid() != uid || getgid() != gid ||
        getegid() != gid || !setuid(0)) {
        fprintf(stderr, "semfsd: --user %s: root was not given up\n", user);
        return false;
    }
    return true;
#endif
}

bool sf_priv_confine(const char *wal_path, const char *socket_path)
{
#ifdef __OpenBSD__
    // Left to do: read and write open files, statvfs on the WAL (NFS FSSTAT),
    // unlink the socket at exit, dial and accept peers, read /dev/urandom.
    if (unveil(wal_path, "r") || unveil(socket_path, "c") ||
        unveil("/dev/urandom", "r") || unveil(NULL, NULL) ||
        pledge("stdio rpath cpath inet unix", NULL)) {
        fprintf(stderr, "semfsd: cannot confine: %s\n", strerror(errno));
        return false;
    }
#else
    (void)wal_path;
    (void)socket_path;
#endif
    return true;
}
