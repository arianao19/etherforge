#ifndef SEMFS_P9_SERVER_H
#define SEMFS_P9_SERVER_H

#include <stdbool.h>

// Listening AF_UNIX socket at path, owner-only (0600) from the first instant.
// Any socket at path is replaced, even a live one; any other file fails.
int sf_p9_listen(const char *path);

#endif
