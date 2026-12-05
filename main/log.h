#ifndef LOG_H
#define LOG_H

#include <stddef.h>
#include <stdint.h>

int log_start(const char *host, uint16_t port);
int log_stop(void);

/* The last log lines of the previous boot, if it didn't end with a power loss.
 * Returns a NUL terminated, malloc()ed string, or NULL if not available */
char *log_previous_boot_get(size_t *len);

/* Number of log lines that couldn't be written to the ring (and sent) since
 * another task held the lock for too long */
uint32_t log_lock_timeouts_get(void);

int log_initialize(void);

#endif
