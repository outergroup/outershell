#ifndef OUTERSHELL_APP_ORIGIN_H
#define OUTERSHELL_APP_ORIGIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Outer Loop opens an app at http://<host>/, where <host> is its socket path in
 * unpadded lowercase base32, split into 50-character labels, followed by
 * .unix.outerssh.localhost, or .pipe.outerssh.localhost for a Windows pipe.
 * This must match OuterSSH's SSHProxyAddress.h, which is in the Outer Loop repository;
 * Scripts/test_app_origins.py checks both against the same vectors. */
static inline bool outer_shell_socket_origin(const char *path, bool https, char *origin, size_t capacity) {
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
    static const char pipe_prefix[] = "\\\\.\\pipe\\";
    bool pipe = path && strncmp(path, pipe_prefix, sizeof(pipe_prefix) - 1) == 0 && path[sizeof(pipe_prefix) - 1];
    const char *suffix = pipe ? ".pipe.outerssh.localhost" : ".unix.outerssh.localhost";
    size_t suffix_length = strlen(suffix);
    const char *scheme = https ? "https://" : "http://";
    size_t path_length = path ? strlen(path) : 0;
    if (!origin || capacity == 0) return false;
    origin[0] = 0;
    if (path_length == 0 || (path[0] != '/' && !pipe) || path_length > 144) return false;
    for (size_t index = 0; index < path_length; index++) {
        if ((unsigned char)path[index] < 32 || path[index] == 127) return false;
    }
    size_t symbols = (path_length * 8 + 4) / 5;
    size_t host_length = symbols + (symbols - 1) / 50 + suffix_length;
    if (host_length >= 254 || strlen(scheme) + host_length >= capacity) return false;
    size_t out = (size_t)snprintf(origin, capacity, "%s", scheme);
    uint32_t bits = 0;
    unsigned count = 0;
    size_t emitted = 0;
    for (size_t index = 0; index < path_length || count; ) {
        if (count < 5 && index < path_length) {
            bits = (bits << 8) | (unsigned char)path[index++];
            count += 8;
        }
        if (count < 5) {
            bits <<= 5 - count;
            count = 5;
        }
        if (emitted && emitted % 50 == 0) origin[out++] = '.';
        count -= 5;
        origin[out++] = alphabet[(bits >> count) & 31];
        emitted++;
        bits &= (1u << count) - 1;
    }
    memcpy(origin + out, suffix, suffix_length + 1);
    return true;
}

/* An app that the host reaches through a published port has the address
 * tcp://127.0.0.1:<port>. Returns the port, or 0 for any other address. */
static inline unsigned outer_shell_loopback_port(const char *address) {
    static const char prefix[] = "tcp://127.0.0.1:";
    if (!address || strncmp(address, prefix, sizeof(prefix) - 1) != 0) return 0;
    unsigned port = 0;
    const char *digit = address + sizeof(prefix) - 1;
    if (*digit == '0') return 0;
    for (; *digit; digit++) {
        if (*digit < '0' || *digit > '9' || port > 6553) return 0;
        port = port * 10 + (unsigned)(*digit - '0');
    }
    return port <= 65535 ? port : 0;
}

/* The browser origin of a Unix socket path, a \\.\pipe\ path, or a published port. */
static inline bool outer_shell_address_origin(const char *address, bool https, char *origin, size_t capacity) {
    unsigned port = outer_shell_loopback_port(address);
    if (!port) return outer_shell_socket_origin(address, https, origin, capacity);
    int length = snprintf(origin, capacity, "%s://127.0.0.1:%u", https ? "https" : "http", port);
    return length > 0 && (size_t)length < capacity;
}

#endif
