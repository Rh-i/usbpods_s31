/*
 * usbpods_log.h — compile-time log levels.
 *
 * USBPODS_LOG_NONE: no ULOG_LITE/FULL output (format strings removed)
 * USBPODS_LOG_LITE: state changes/errors only (default)
 * USBPODS_LOG_FULL: per-packet / queue / handshake diagnostics
 *
 * Override at build time with -DUSBPODS_LOG_LEVEL=0/1/2.
 * ERROR logs are always kept.
 */
#ifndef USBPODS_LOG_H
#define USBPODS_LOG_H

#include <stdio.h>

#define USBPODS_LOG_NONE 0
#define USBPODS_LOG_LITE 1
#define USBPODS_LOG_FULL 2

#ifndef USBPODS_LOG_LEVEL
#define USBPODS_LOG_LEVEL USBPODS_LOG_LITE
#endif

#if USBPODS_LOG_LEVEL >= USBPODS_LOG_LITE
#define ULOG_LITE(...) printf(__VA_ARGS__)
#else
#define ULOG_LITE(...) do { } while (0)
#endif

#if USBPODS_LOG_LEVEL >= USBPODS_LOG_FULL
#define ULOG_FULL(...) printf(__VA_ARGS__)
#else
#define ULOG_FULL(...) do { } while (0)
#endif

/* Errors are never compiled out. */
#define ULOG_ERR(...) printf(__VA_ARGS__)

#endif /* USBPODS_LOG_H */
