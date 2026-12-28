/*
 * myintel_debuglog.h - debug logging, compile-time stripped by default
 *
 * IODebug/FBLog/AccelDebug used to expand to IOLog unconditionally.
 * In interrupt paths (GT IRQ + 60Hz vblank) that spammed the 1MB
 * kernel msgbuf hard enough to make `log show 'sender == "MyIntelGPU"'`
 * effectively hang.
 *
 * Shipping builds (default): MYINTEL_DEBUGLOG is a no-op. Code paths gate on
 * a constant-false helper so clang dead-strips the log bodies.
 *
 * Debug builds: pass MYINTEL_DEBUG=1 to make (e.g. `make MYINTEL_DEBUG=1`).
 * Then MYINTEL_DEBUGLOG is additionally gated at runtime by boot arg
 * myinteldebug=1 (or -myinteldebug).
 */
#ifndef MYINTEL_DEBUGLOG_H
#define MYINTEL_DEBUGLOG_H

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#if defined(MYINTEL_DEBUG)

static inline bool myIntelDebugLogEnabled(void) {
    static int sParsed = 0;
    static bool sEnabled = false;
    if (!sParsed) {
        unsigned int flag = 0;
        if (PE_parse_boot_argn("myinteldebug", &flag, sizeof(flag)) && flag != 0) {
            sEnabled = true;
        }
        if (!sEnabled && PE_parse_boot_argn("-myinteldebug", &flag, sizeof(flag))) {
            sEnabled = true;
        }
        sParsed = 1;
    }
    return sEnabled;
}

#define MYINTEL_DEBUGLOG(tag, fmt, ...)                          \
    do {                                                         \
        if (myIntelDebugLogEnabled()) {                          \
            IOLog(tag ":%d " fmt "\n", __LINE__, ##__VA_ARGS__); \
        }                                                        \
    } while (0)

#else /* MYINTEL_DEBUG not defined - shipping build */

static inline bool myIntelDebugLogEnabled(void) { return false; }

#define MYINTEL_DEBUGLOG(tag, fmt, ...) do { } while (0)

#endif /* MYINTEL_DEBUG */

#endif /* MYINTEL_DEBUGLOG_H */
