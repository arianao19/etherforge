#ifndef SEMFS_PRIV_H
#define SEMFS_PRIV_H

#include <stdbool.h>

// Become user (name) for good; NULL keeps the current one. Call it before the
// first file is created and before any client or peer can connect.
bool sf_priv_drop(const char *user);
// Give up what a running semfsd never needs, where the system can enforce it:
// pledge(2) and unveil(2) on OpenBSD, nothing elsewhere.
bool sf_priv_confine(const char *wal_path, const char *socket_path);

#endif
