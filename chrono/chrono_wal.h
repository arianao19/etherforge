#ifndef CHRONO_WAL_H
#define CHRONO_WAL_H

#include "chrono.h"

// Stores the run as one text file /chrono/<started>-<pid> (one line per
// event) in the semfs WAL at path. started is Unix time in seconds.
bool chrono_wal_write(const char *path, const ChronoRing *ring, uint32_t pid,
                      uint64_t started);

#endif
