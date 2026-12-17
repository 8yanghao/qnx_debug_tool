/* SPDX-License-Identifier: Apache-2.0 */
#ifndef QADB_ADB_H
#define QADB_ADB_H
#include <stddef.h>
#include <stdint.h>

/* One unauthenticated ADB stream per transport; concurrent shells own separate transports. */
struct qadb_remote {
    int fd;
    uint32_t version;
    uint32_t max_payload;
    int shell_v2;
};

/* Connect and CNXN handshake. On failure, remote->fd is -1. */
int qadb_connect(struct qadb_remote *remote, const char *endpoint, char *error, size_t error_size);
void qadb_close(struct qadb_remote *remote);

/*
 * Request Android's root: service and return its plain-text response.
 * Return 0 when already root or when restart and reconnection succeeded; -1
 * means rejection, protocol failure or reconnection timeout. No local privilege
 * change is made. A clean rejection keeps the transport; I/O failures close it.
 * Each of the request and reconnection phases uses QADB_TIMEOUT_MS.
 */
int qadb_root(struct qadb_remote *remote, const char *endpoint, char *response, size_t capacity,
              char *error, size_t error_size);

/*
 * Serve one shell over local_fd. Local frames use the shell-v2 layout:
 * one byte id, four little-endian bytes length, payload.
 * Input: 0 stdin, 4 close stdin, 5 window size (rowsxcols,xpixelsxypixels).
 * Output: 1 stdout, 2 stderr, 3 exit (one byte).
 * No authentication, TLS or delayed_ack feature is advertised.
 * Return 0 after normal stream closure; -1 means discard the transport.
 * On failure the caller sends local frame 6 (error text), then closes local_fd.
 */
int qadb_shell(struct qadb_remote *remote, int local_fd, const char *command, int pty, char *error,
               size_t error_size);
#endif
