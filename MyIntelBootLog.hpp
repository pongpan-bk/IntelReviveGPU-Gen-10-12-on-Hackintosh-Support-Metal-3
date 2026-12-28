#ifndef MyIntelBootLog_hpp
#define MyIntelBootLog_hpp

#include <stdint.h>

/*
 * Append one record to the boot ring. Never touches the kernel log, so it
 * cannot stall. Silently stops recording (and counts the loss) once the
 * ring is full — a truncated trace is strictly better than a stalled boot.
 */
void myBootLogf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * Emit straight to the kernel log, bypassing the ring. Reserved for the
 * handful of records that must be visible on a default boot: the version
 * banner, per-engine submit summaries, the TIMING line, faults, and the
 * final EDID injection result.
 */
void myBootLogDirect(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * Dump the ring. With -myinteldbg=1 the whole trace is replayed to the
 * kernel log; otherwise a single summary line reports how many records
 * were buffered and how many were dropped. Call once, at the end of
 * start() — that is the only point where a multi-record dump is worth the
 * stall risk, and it only happens in explicit debug mode.
 */
void myBootLogFlush(void);

/* Same replay, ignoring the -myinteldbg=1 gate. Used on the start() failure
 * path: a driver that never reaches Phase 7 has no other way to surface the
 * trace, and it has already failed, so log volume no longer matters. */
void myBootLogFlushForce(void);

/* Drop all buffered records and re-arm the relative clock. Called after a
 * flush so post-start() activity (EDID retry timer, client I/O) cannot
 * scribble over a trace that was already reported. */
void myBootLogReset(void);

#endif /* MyIntelBootLog_hpp */