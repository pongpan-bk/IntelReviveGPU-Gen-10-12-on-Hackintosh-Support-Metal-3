/*
 * bcs_stress.c — userspace proof for the BCS0 (Blitter) execlist ring.
 *
 * Submits N (default 256) XY_FAST_COLOR_BLT + MI_FLUSH_DW batches through the
 * MyIntelGPU user client (selector 26 BcsColorFill), then waits until the
 * kext's fence-verified BCS0Completed counter (selector 28 BcsTelemetry)
 * advances by N. A stalled counter with submitted > completed is exactly the
 * queued-never-dispatched signature the execlist lite-restore guards against.
 *
 * Build: clang -O2 -Wall -Wextra -o bcs_stress bcs_stress.c \
 *            -framework IOKit -framework CoreFoundation
 * Run:   sudo ./bcs_stress [rounds]
 * Exit:  0 PASS · 1 setup error · 2 counter stalled
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#define SEL_ALLOC_GEM 0
#define SEL_BCS_COLOR_FILL 26
#define SEL_BCS_TELEMETRY 28
#define DEFAULT_ROUNDS 256u
#define TELEMETRY_DWORDS 7
#define POLL_TIMEOUT_MS 5000

static kern_return_t scalarCall(io_connect_t conn, uint32_t sel, const uint64_t *in, uint32_t inCnt, uint64_t *out,
                                uint32_t *outCnt) {
    return IOConnectCallScalarMethod(conn, sel, in, inCnt, out, outCnt);
}

static void printTelemetry(const char *tag, const uint64_t *t) {
    printf("%s submitted=%llu completed=%llu liteRestore=%llu dropped=%llu ringInit=%llu pending=%llu drained=%llu\n",
           tag, (unsigned long long)t[0], (unsigned long long)t[1], (unsigned long long)t[2],
           (unsigned long long)t[3], (unsigned long long)t[4], (unsigned long long)t[5],
           (unsigned long long)t[6]);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);

    uint32_t rounds = DEFAULT_ROUNDS;
    if (argc > 1) {
        rounds = (uint32_t)strtoul(argv[1], NULL, 0);
        if (rounds == 0)
            rounds = DEFAULT_ROUNDS;
    }
    printf("BCS0 stress: %u rounds (XY_FAST_COLOR_BLT + MI_FLUSH_DW via sel %d)\n", rounds, SEL_BCS_COLOR_FILL);

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MyIntelGPU"));
    if (!svc) {
        fprintf(stderr, "FAIL: MyIntelGPU service not found\n");
        return 1;
    }
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "FAIL: IOServiceOpen 0x%x\n", kr);
        return 1;
    }

    /* 64 KB destination for the color fills. */
    uint64_t in[4] = {0x10000u, 0, 0, 0};
    uint64_t out[TELEMETRY_DWORDS] = {0};
    uint32_t outCnt = TELEMETRY_DWORDS;
    kr = scalarCall(conn, SEL_ALLOC_GEM, in, 1, out, &outCnt);
    if (kr != KERN_SUCCESS || out[0] == 0) {
        fprintf(stderr, "FAIL: AllocGEM kr=0x%x handle=0x%llx\n", kr, (unsigned long long)out[0]);
        IOServiceClose(conn);
        return 1;
    }
    const uint64_t handle = out[0];

    uint64_t tele[TELEMETRY_DWORDS] = {0};
    outCnt = TELEMETRY_DWORDS;
    kr = scalarCall(conn, SEL_BCS_TELEMETRY, NULL, 0, tele, &outCnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "FAIL: BcsTelemetry kr=0x%x\n", kr);
        IOServiceClose(conn);
        return 1;
    }
    printTelemetry("baseline:", tele);
    if (!tele[4]) {
        fprintf(stderr, "FAIL: BCS0 ring not initialized (no LRC) — check ioreg BCS0RingStatus\n");
        IOServiceClose(conn);
        return 1;
    }
    const uint64_t baseCompleted = tele[1];

    for (uint32_t i = 0; i < rounds; i++) {
        uint64_t bin[4] = {handle, 0, 0x1000u, 0x0000FF00u | (i & 0xFFu)};
        outCnt = 1;
        out[0] = 0;
        kr = scalarCall(conn, SEL_BCS_COLOR_FILL, bin, 4, out, &outCnt);
        if (kr != KERN_SUCCESS || out[0] != 1) {
            fprintf(stderr, "FAIL: BcsColorFill #%u kr=0x%x ok=0x%llx\n", i, kr, (unsigned long long)out[0]);
            IOServiceClose(conn);
            return 1;
        }
    }
    printf("submitted %u color fills, waiting for BCS0Completed +%u...\n", rounds, rounds);

    int waitedMs = 0;
    while (waitedMs < POLL_TIMEOUT_MS) {
        outCnt = TELEMETRY_DWORDS;
        kr = scalarCall(conn, SEL_BCS_TELEMETRY, NULL, 0, tele, &outCnt);
        if (kr == KERN_SUCCESS && tele[1] - baseCompleted >= rounds)
            break;
        usleep(10000);
        waitedMs += 10;
    }
    printTelemetry("final:", tele);

    const uint64_t delta = tele[1] - baseCompleted;
    IOServiceClose(conn);
    if (delta < rounds) {
        printf("FAIL: BCS0Completed advanced %llu/%u in %dms (queued-never-dispatched?)\n",
               (unsigned long long)delta, rounds, waitedMs);
        return 2;
    }
    printf("PASS: %u/%u BCS0 batches completed in ~%dms\n", rounds, rounds, waitedMs);
    return 0;
}
