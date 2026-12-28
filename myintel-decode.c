/*
 * myintel-decode — Annex-B H.264 userspace application for MyIntelGPU.kext
 *
 * Layer 1 (Application) of the 4-layer media stack:
 *   myintel-decode (this file)
 *     -> VCSMediaHarness bridge (parse/pool/submit)                [Layer 2/3]
 *       -> MyIntelVCSClient selector 6 (raw command ABI)            [Layer 2]
 *         -> VDBOX via VCS ring (Gen12 MFX/HCP packets)            [Layer 4]
 *
 * Usage:
 *   myintel-decode <input> <output.nv12> [--codec h264] [--max-frames N]
 *                                        [--no-detile] [--detile-wide] [--golden FILE]
 *
 * De-tiling uses the generalized Gen12 4KB-tile walk for every width: canonical
 * 128x96, generated 720p and generated 1080p are bit-exact against their golden
 * references. --detile-wide is accepted as a no-op for older callers. P010 needs
 * --no-detile.
 *
 * This is a custom userspace frontend, not a VideoToolbox decoder plugin.
 * Exit codes: 0 ok, 1 usage/io error, 2 decode error, 3 golden mismatch.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <sys/stat.h>

#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

#include "VCSMediaHarness/myintel_vcs_user.h"
#include "VCSMediaHarness/myintelvcs_bridge.h"
#include "VCSMediaHarness/myintel_h264_parse.h"
#include "VCSMediaHarness/myintel_hevc_parse.h"

extern int vtddi_session_decode(void *ctx, const uint8_t *annexb, uint32_t annexbLen,
                                uint32_t width, uint32_t height, uint32_t surfFmt,
                                void *outFrame, uint32_t codecTag);
#define VTDDI_CODEC_H264 0x617634
#define VTDDI_CODEC_HEVC 0x687663

#define MAX_FILE_BYTES (256u * 1024u * 1024u)
#define MAX_NAL_UNITS (1024u * 1024u)

struct nal_span {
    size_t off, len;
    uint8_t type;
};

static size_t find_start_code(const uint8_t *p, size_t n, size_t from, size_t *scLen) {
    for (size_t i = from; i + 3 <= n; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            *scLen = 3;
            return i;
        }
        if (i + 4 <= n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) {
            *scLen = 4;
            return i;
        }
    }
    return SIZE_MAX;
}

/* Split Annex-B stream into access units. A new AU starts at a VCL NAL
 * whose (frame_num, pic_order_cnt_lsb, is_idr) differs from the previous
 * VCL NAL. Parameter sets / SEI bind to the following AU. Returns AU count. */
static size_t split_access_units(const uint8_t *data, size_t len, struct nal_span **outNals, size_t *outNalCount,
                                 size_t *outAuOffsets, size_t maxNals) {
    struct nal_span *nals = malloc(maxNals * sizeof(*nals));
    if (!nals) {
        *outNals = NULL;
        *outNalCount = 0;
        return 0;
    }
    size_t nNals = 0;
    size_t pos = 0;
    while (nNals < maxNals) {
        size_t scLen = 0;
        size_t sc = find_start_code(data, len, pos, &scLen);
        if (sc == SIZE_MAX)
            break;
        size_t nalStart = sc + scLen;
        size_t nextScLen = 0;
        size_t next = find_start_code(data, len, nalStart, &nextScLen);
        if (nalStart >= len || next == nalStart) {
            free(nals);
            *outNals = NULL;
            *outNalCount = 0;
            return SIZE_MAX;
        }
        nals[nNals].off = sc;
        nals[nNals].len = (next == SIZE_MAX) ? len - sc : next - sc;
        nals[nNals].type = data[nalStart] & 0x1F;
        nNals++;
        pos = nalStart;
    }
    size_t extraScLen = 0;
    if (nNals == maxNals && find_start_code(data, len, pos, &extraScLen) != SIZE_MAX) {
        free(nals);
        *outNals = NULL;
        *outNalCount = 0;
        return SIZE_MAX;
    }

    H264SPS sps;
    H264PPS pps;
    memset(&sps, 0, sizeof(sps));
    memset(&pps, 0, sizeof(pps));
    bool haveSps = false, havePps = false;
    uint32_t prevFrameNum = 0, prevPoc = 0;
    bool prevIdr = false, prevInit = false;

    size_t nBound = 0;
    outAuOffsets[nBound++] = 0;
    size_t auHasVcl = 0;
    uint8_t rbsp[16384];
    for (size_t i = 0; i < nNals; i++) {
        uint8_t t = nals[i].type;
        int isVcl = (t >= 1 && t <= 5);
        size_t scLen = (nals[i].len >= 4 && !memcmp(data + nals[i].off, "\x00\x00\x00\x01", 4)) ? 4 : 3;
        const uint8_t *nalPtr = data + nals[i].off + scLen;
        uint32_t nalLen = (uint32_t)(nals[i].len - scLen);

        int newAu = 0;
        if (t == 7 || t == 8 || isVcl) {
            uint32_t rbspLen = h264_rbsp(nalPtr, nalLen, rbsp, sizeof(rbsp));
            if (t == 7 && rbspLen > 0) {
                haveSps = h264_parse_sps(rbsp, rbspLen, &sps);
            } else if (t == 8 && rbspLen > 0 && haveSps) {
                havePps = h264_parse_pps(rbsp, rbspLen, &pps, &sps);
            } else if (isVcl && rbspLen > 0 && haveSps && havePps) {
                H264SliceHdr sh;
                memset(&sh, 0, sizeof(sh));
                if (h264_parse_slice(rbsp, rbspLen, &sh, &sps, &pps, t == 5)) {
                    int poc = (sps.picOrderCntType == 0) ? (int)sh.picOrderCntLsb : (int)sh.frameNum;
                    int isIdr = (t == 5);
                    newAu = prevInit &&
                            ((int)sh.frameNum != (int)prevFrameNum || poc != (int)prevPoc || isIdr != (int)prevIdr);
                    prevFrameNum = sh.frameNum;
                    prevPoc = (uint32_t)poc;
                    prevIdr = (bool)isIdr;
                    prevInit = true;
                } else {
                    newAu = auHasVcl != 0;
                }
            } else if (isVcl) {
                newAu = auHasVcl != 0;
            }
        }

        if (newAu && auHasVcl) {
            outAuOffsets[nBound++] = i;
            auHasVcl = 0;
        }
        if (isVcl)
            auHasVcl = 1;
    }
    outAuOffsets[nBound] = nNals; /* sentinel = end */
    *outNals = nals;
    *outNalCount = nNals;
    return nBound;
}

/* HEVC Annex-B splitter. A new access unit starts at a VCL NAL whose
 * first_slice_segment_in_pic_flag is set, after the current AU already has a
 * VCL NAL. Parameter sets bind to the following AU, same as the H.264 path. */
static size_t split_access_units_hevc(const uint8_t *data, size_t len, struct nal_span **outNals, size_t *outNalCount,
                                      size_t *outAuOffsets, size_t maxNals) {
    struct nal_span *nals = malloc(maxNals * sizeof(*nals));
    if (!nals) {
        *outNals = NULL;
        *outNalCount = 0;
        return 0;
    }
    size_t nNals = 0;
    size_t pos = 0;
    while (nNals < maxNals) {
        size_t scLen = 0;
        size_t sc = find_start_code(data, len, pos, &scLen);
        if (sc == SIZE_MAX)
            break;
        size_t nalStart = sc + scLen;
        size_t nextScLen = 0;
        size_t next = find_start_code(data, len, nalStart, &nextScLen);
        if (nalStart >= len || next == nalStart) {
            free(nals);
            *outNals = NULL;
            *outNalCount = 0;
            return SIZE_MAX;
        }
        nals[nNals].off = sc;
        nals[nNals].len = (next == SIZE_MAX) ? len - sc : next - sc;
        nals[nNals].type = (uint8_t)((data[nalStart] >> 1) & 0x3F);
        nNals++;
        pos = nalStart;
    }
    size_t extraScLen = 0;
    if (nNals == maxNals && find_start_code(data, len, pos, &extraScLen) != SIZE_MAX) {
        free(nals);
        *outNals = NULL;
        *outNalCount = 0;
        return SIZE_MAX;
    }

    HEVCSps sps;
    HEVCPps pps;
    memset(&sps, 0, sizeof(sps));
    memset(&pps, 0, sizeof(pps));
    bool haveSps = false, havePps = false;

    size_t nBound = 0;
    outAuOffsets[nBound++] = 0;
    size_t auHasVcl = 0;
    uint8_t rbsp[16384];
    for (size_t i = 0; i < nNals; i++) {
        uint8_t t = nals[i].type;
        int isVcl = hevc_nal_is_slice(t) ? 1 : 0;
        size_t scLen = (nals[i].len >= 4 && !memcmp(data + nals[i].off, "\x00\x00\x00\x01", 4)) ? 4 : 3;
        const uint8_t *nalPtr = data + nals[i].off + scLen;
        uint32_t nalLen = (uint32_t)(nals[i].len - scLen);

        int newAu = 0;
        if (t == HEVC_NAL_SPS || t == HEVC_NAL_PPS || isVcl) {
            uint32_t rbspLen = hevc_rbsp(nalPtr, nalLen, rbsp, sizeof(rbsp));
            if (t == HEVC_NAL_SPS && rbspLen > 0) {
                haveSps = hevc_parse_sps(rbsp, rbspLen, &sps);
            } else if (t == HEVC_NAL_PPS && rbspLen > 0 && haveSps) {
                havePps = hevc_parse_pps(rbsp, rbspLen, &pps);
            } else if (isVcl && rbspLen > 0 && haveSps && havePps) {
                HEVCSliceHdr sh;
                memset(&sh, 0, sizeof(sh));
                if (hevc_parse_slice(rbsp, rbspLen, &sh, &sps, &pps, t)) {
                    newAu = sh.firstSliceSegmentInPic && auHasVcl;
                } else {
                    newAu = auHasVcl != 0;
                }
            } else if (isVcl) {
                newAu = auHasVcl != 0;
            }
        }

        if (newAu && auHasVcl) {
            outAuOffsets[nBound++] = i;
            auHasVcl = 0;
        }
        if (isVcl)
            auHasVcl = 1;
    }
    outAuOffsets[nBound] = nNals; /* sentinel = end */
    *outNals = nals;
    *outNalCount = nNals;
    return nBound;
}

/* NV12 Gen12 4KB-tile de-tile.
 *
 * Tiles are 4096 B. Y tile = 128 px x 32 rows (8 sub-blocks of 16 px across);
 * chroma tile = 64 chroma samples x 32 rows, i.e. 128 luma px x 64 luma rows.
 * Tiles are walked row-major, `tilesPerRow = pitch/128` tiles per row, so the
 * width==128 case that was verified against golden_ubuntu.nv12 keeps the exact
 * same offsets (tilesPerRow == 1).
 *
 * Returns a malloc'd linear buffer of w*h*3/2 bytes, or NULL when the surface
 * is smaller than the tiled footprint (never read past the mapped surface). */
static uint8_t *detile_nv12_gen12(const uint8_t *buf, size_t bufLen, uint32_t w, uint32_t h) {
    if (!buf || w == 0 || h == 0 || (w % 2) != 0 || (h % 2) != 0)
        return NULL;
    if ((size_t)w > SIZE_MAX / ((size_t)h * 3 / 2))
        return NULL;

    const uint32_t pitch = (w + 127u) / 128u * 128u;
    const uint32_t tilesPerRow = pitch / 128u;
    /* Y occupies whole 32-row tile rows, so chroma starts after the padded
     * luma plane (720p: 1280*736 = 942080, not 1280*720 = 921600). */
    const size_t yPlaneBytes = (size_t)pitch * ((h + 31u) / 32u * 32u);
    const size_t yBytes = (size_t)w * h;
    const uint32_t chromaRows = h / 2;
    const uint32_t chromaCols = w / 2;

    size_t yLast = (size_t)((h - 1) / 32 * tilesPerRow + (pitch - 1) / 128) * 4096 +
                   (size_t)((h - 1) % 32) * 16 + (size_t)((pitch - 1) % 128) / 16 * 512 + ((pitch - 1) % 16);
    size_t uvLast = yPlaneBytes + (size_t)((chromaRows - 1) / 32 * tilesPerRow + (chromaCols - 1) / 64) * 4096 +
                    (size_t)((chromaRows - 1) % 32) * 16 + (size_t)((chromaCols - 1) % 64) / 8 * 512 +
                    (size_t)((chromaCols - 1) % 8) * 2 + 1;
    size_t tiledSize = (yLast > uvLast) ? yLast + 1 : uvLast + 1;
    if (bufLen < tiledSize)
        return NULL;

    uint8_t *out = malloc((size_t)w * h * 3 / 2);
    if (!out)
        return NULL;

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x += 16) {
            size_t o = (size_t)(y / 32 * tilesPerRow + x / 128) * 4096 + (size_t)(y % 32) * 16 +
                       (size_t)(x % 128) / 16 * 512;
            size_t n = w - x < 16u ? (size_t)(w - x) : 16u;
            memcpy(out + (size_t)y * w + x, buf + o, n);
        }
    }
    for (uint32_t v = 0; v < chromaRows; v++) {
        for (uint32_t u = 0; u < chromaCols; u += 8) {
            size_t o = yPlaneBytes + (size_t)(v / 32 * tilesPerRow + u / 64) * 4096 + (size_t)(v % 32) * 16 +
                       (size_t)(u % 64) / 8 * 512;
            size_t remain = (size_t)(chromaCols - u) * 2u;
            size_t n = remain < 16u ? remain : 16u;
            memcpy(out + yBytes + (size_t)v * w + (size_t)u * 2u, buf + o, n);
        }
    }
    return out;
}

static int parse_positive_u32(const char *text, uint32_t *value) {
    char *end = NULL;
    unsigned long parsed;

    if (!text || !*text || text[0] == '-')
        return 0;
    errno = 0;
    parsed = strtoul(text, &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || parsed == 0 || parsed > UINT32_MAX)
        return 0;
    *value = (uint32_t)parsed;
    return 1;
}

/* VDBOX emits bitstream order; goldens are in presentation order, so buffer by POC. */
#define REORDER_CAP 16
struct rframe {
    int32_t poc;
    unsigned char *data;
    size_t len;
};
static struct rframe g_rb[REORDER_CAP];
static size_t g_rbN;

static int rb_write_idx(FILE *of, size_t idx, size_t *bytesOut) {
    if (fwrite(g_rb[idx].data, 1, g_rb[idx].len, of) != g_rb[idx].len)
        return -1;
    *bytesOut += g_rb[idx].len;
    free(g_rb[idx].data);
    g_rb[idx] = g_rb[--g_rbN];
    return 0;
}

static int rb_flush_min(FILE *of, size_t *bytesOut) {
    size_t mi = 0;
    for (size_t i = 1; i < g_rbN; i++)
        if (g_rb[i].poc < g_rb[mi].poc)
            mi = i;
    return rb_write_idx(of, mi, bytesOut);
}

static int rb_push(int32_t poc, const unsigned char *src, size_t len, FILE *of, size_t *bytesOut) {
    if (g_rbN == REORDER_CAP && rb_flush_min(of, bytesOut) != 0)
        return -1;
    unsigned char *copy = malloc(len);
    if (!copy)
        return -1;
    memcpy(copy, src, len);
    g_rb[g_rbN].poc = poc;
    g_rb[g_rbN].data = copy;
    g_rb[g_rbN].len = len;
    g_rbN++;
    return 0;
}

static int rb_drain(FILE *of, size_t *bytesOut) {
    while (g_rbN)
        if (rb_flush_min(of, bytesOut) != 0)
            return -1;
    return 0;
}

/* IDR closes the GOP: every buffered frame belongs to the previous POC epoch
 * and must be written before the reset-POC IDR frame. */
static int au_has_h264_idr(const struct nal_span *nals, size_t b, size_t e) {
    for (size_t i = b; i < e; i++)
        if (nals[i].type == 5)
            return 1;
    return 0;
}

static void print_usage(FILE *stream) {
    fprintf(stream, "usage: myintel-decode <input.h264|input.hevc> <output.raw> "
                    "[--codec h264|hevc] [--max-frames N] [--no-detile] [--detile-wide] [--golden FILE]\n"
                    "Decode Annex-B H.264 or HEVC through the MyIntelGPU userspace bridge.\n"
                    "Default de-tiling uses the generalized Gen12 4KB-tile walk (bit-exact vs golden\n"
                    "for width=128; verified bit-exact for 720p and 1080p too). --detile-wide is the\n"
                    "default and is accepted for compatibility.\n"
                    "--no-detile writes the raw tiled surface instead (required for P010).\n");
}


static int g_vcs_lock_fd = -1;

static int vcs_lock_acquire(void) {
    const char *path = getenv("MYINTEL_VCS_LOCK_PATH");
    if (!path || !*path) path = "/tmp/myintel_vcs0_decode.lock";
    g_vcs_lock_fd = open(path, O_CREAT | O_RDWR, 0666);
    if (g_vcs_lock_fd < 0) {
        perror("open vcs lock");
        return -1;
    }
    /* Advisory cross-process serialization for single-VCS0 engine.
     * Bounded wait: 30s total, then fail (do not mask HW faults). */
    for (int i = 0; i < 3000; i++) {
        if (flock(g_vcs_lock_fd, LOCK_EX | LOCK_NB) == 0) return 0;
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            perror("flock vcs lock");
            close(g_vcs_lock_fd);
            g_vcs_lock_fd = -1;
            return -1;
        }
        usleep(10000); /* 10ms */
    }
    fprintf(stderr, "[FAIL] timeout waiting for VCS0 cross-process lock (%s)\n", path);
    close(g_vcs_lock_fd);
    g_vcs_lock_fd = -1;
    return -1;
}

static void vcs_lock_release(void) {
    if (g_vcs_lock_fd >= 0) {
        flock(g_vcs_lock_fd, LOCK_UN);
        close(g_vcs_lock_fd);
        g_vcs_lock_fd = -1;
    }
}
int main(int argc, char **argv) {
    const char *inPath = NULL, *outPath = NULL, *goldenPath = NULL;
    const char *codec = "h264";
    uint32_t maxFrames = UINT32_MAX;
    int noDetile = 0;
    struct stat st;
    FILE *f = NULL, *of = NULL;
    uint8_t *data = NULL;
    size_t *auOffsets = NULL;
    struct nal_span *nalsPtr = NULL;
    size_t nNals = 0, nAu = 0, bytesOut = 0;
    uint32_t frames = 0;
    mvcs_ctx *ctx = NULL;
    int result = 1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            print_usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "--codec")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--codec requires a value\n");
                print_usage(stderr);
                return 1;
            }
            codec = argv[++i];
        } else if (!strcmp(argv[i], "--max-frames")) {
            if (i + 1 >= argc || !parse_positive_u32(argv[i + 1], &maxFrames)) {
                fprintf(stderr, "--max-frames requires a positive integer\n");
                print_usage(stderr);
                return 1;
            }
            i++;
        } else if (!strcmp(argv[i], "--golden")) {
            if (i + 1 >= argc || !argv[i + 1][0]) {
                fprintf(stderr, "--golden requires a file path\n");
                print_usage(stderr);
                return 1;
            }
            goldenPath = argv[++i];
        } else if (!strcmp(argv[i], "--no-detile"))
            noDetile = 1;
        else if (!strcmp(argv[i], "--detile-wide"))
            ; /* wide is the default; flag retained for compatibility */
        else if (argv[i][0] == '-') {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            print_usage(stderr);
            return 1;
        } else if (!inPath)
            inPath = argv[i];
        else if (!outPath)
            outPath = argv[i];
        else {
            fprintf(stderr, "unexpected argument %s\n", argv[i]);
            return 1;
        }
    }
    if (!inPath || !outPath) {
        print_usage(stderr);
        return 1;
    }
    if (strcmp(codec, "h264") != 0 && strcmp(codec, "hevc") != 0) {
        fprintf(stderr, "--codec %s not supported (h264 or hevc)\n", codec);
        return 1;
    }
    int isHevc = (strcmp(codec, "hevc") == 0);

    if (stat(inPath, &st) != 0) {
        perror("input");
        goto cleanup;
    }
    if (st.st_size <= 0 || (uint64_t)st.st_size > MAX_FILE_BYTES) {
        fprintf(stderr, "input size must be between 1 and %u bytes\n", MAX_FILE_BYTES);
        goto cleanup;
    }
    f = fopen(inPath, "rb");
    if (!f) {
        perror("open input");
        goto cleanup;
    }
    data = malloc((size_t)st.st_size);
    if (!data) {
        perror("allocate input");
        goto cleanup;
    }
    size_t inputSize = (size_t)st.st_size;
    size_t readSize = fread(data, 1, inputSize, f);
    if (readSize != inputSize || ferror(f)) {
        fprintf(stderr, "failed to read complete input file\n");
        goto cleanup;
    }
    if (fclose(f) != 0) {
        f = NULL;
        perror("close input");
        goto cleanup;
    }
    f = NULL;

    size_t nalCap = inputSize / 4 + 2;
    if (nalCap > MAX_NAL_UNITS)
        nalCap = MAX_NAL_UNITS;
    if (nalCap > SIZE_MAX / sizeof(*auOffsets) - 1 || nalCap > SIZE_MAX / sizeof(*nalsPtr)) {
        fprintf(stderr, "input is too large to index safely\n");
        goto cleanup;
    }
    auOffsets = malloc((nalCap + 1) * sizeof(*auOffsets));
    if (!auOffsets) {
        perror("allocate access-unit index");
        goto cleanup;
    }
    nAu = isHevc ? split_access_units_hevc(data, inputSize, &nalsPtr, &nNals, auOffsets, nalCap)
                 : split_access_units(data, inputSize, &nalsPtr, &nNals, auOffsets, nalCap);
    if (nAu == SIZE_MAX) {
        fprintf(stderr, "input has a malformed Annex-B NAL or exceeds the %u-NAL limit\n", MAX_NAL_UNITS);
        goto cleanup;
    }
    if (!nalsPtr) {
        perror("allocate NAL index");
        goto cleanup;
    }
    if (nAu == 0 || nNals == 0) {
        fprintf(stderr, "input contains no Annex-B %s access units\n", isHevc ? "HEVC" : "H.264");
        goto cleanup;
    }
    int hasVcl = 0;
    for (size_t i = 0; i < nNals; i++) {
        int isVcl =
            isHevc ? (hevc_nal_is_slice(nalsPtr[i].type) ? 1 : 0) : (nalsPtr[i].type >= 1 && nalsPtr[i].type <= 5);
        if (isVcl) {
            hasVcl = 1;
            break;
        }
    }
    if (!hasVcl) {
        fprintf(stderr, "input contains no %s coded picture data\n", isHevc ? "HEVC" : "H.264");
        goto cleanup;
    }
    const struct nal_span *nals = nalsPtr;
    printf("[INFO] input=%s bytes=%lld nals=%zu access_units=%zu\n", inPath, (long long)st.st_size, nNals, nAu);

    if (vcs_lock_acquire() != 0) {
        result = 2;
        goto cleanup;
    }

    if (mvcs_open(&ctx) != 0) {
        fprintf(stderr, "mvcs_open failed (kext loaded?)\n");
        result = 2;
        goto cleanup;
    }

    of = fopen(outPath, "wb");
    if (!of) {
        perror("open output");
        goto cleanup;
    }

    result = 0;
    for (size_t a = 0; a < nAu && frames < maxFrames; a++) {
        size_t b = auOffsets[a], e = auOffsets[a + 1];
        size_t auLen = (size_t)nals[e - 1].off + nals[e - 1].len - (size_t)nals[b].off;
        const uint8_t *au = data + nals[b].off;
        int closeGop = !isHevc && au_has_h264_idr(nals, b, e);

        mvcs_frame_t fr;
        memset(&fr, 0, sizeof(fr));
        int drc = isHevc ? vtddi_session_decode(ctx, au, (uint32_t)auLen, 0, 0, 0, &fr, VTDDI_CODEC_HEVC)
                         : vtddi_session_decode(ctx, au, (uint32_t)auLen, 0, 0, MYVCS_SURF_FMT_NV12, &fr, VTDDI_CODEC_H264);
        if (drc != 0) {
            fprintf(stderr, "[FAIL] AU %zu: %s rc=%d\n", a, isHevc ? "mvcs_decode_hevc" : "mvcs_decode_h264", drc);
            mvcs_frame_release(ctx, &fr);
            result = 2;
            break;
        }
        uint32_t h = fr.height, w = fr.width;
        const uint8_t *px = fr.pixels;
        size_t pxLen = fr.size;
        if (!px || w == 0 || h == 0) {
            fprintf(stderr, "[FAIL] AU %zu: decoder returned an invalid frame\n", a);
            mvcs_frame_release(ctx, &fr);
            result = 2;
            break;
        }
        if (closeGop && rb_drain(of, &bytesOut) != 0) {
            perror("write output");
            mvcs_frame_release(ctx, &fr);
            result = 1;
            break;
        }

        if (!noDetile) {
            if (fr.surfFmt == MYVCS_SURF_FMT_P010) {
                fprintf(stderr, "[FAIL] P010 output needs --no-detile (NV12-only de-tile)\n");
                mvcs_frame_release(ctx, &fr);
                result = 2;
                break;
            }
            if ((w % 2) != 0 || (h % 2) != 0) {
                fprintf(stderr, "[FAIL] de-tile needs even dimensions (got %ux%u); use --no-detile\n", w, h);
                mvcs_frame_release(ctx, &fr);
                result = 2;
                break;
            }
            uint8_t *lin = detile_nv12_gen12(px, pxLen, w, h);
            if (!lin) {
                fprintf(stderr,
                        "[FAIL] AU %zu: tiled surface is smaller than the %ux%u tile footprint "
                        "(mapped %zu B) or de-tile allocation failed\n",
                        a, w, h, pxLen);
                result = 2;
                mvcs_frame_release(ctx, &fr);
                break;
            }
            size_t linearSize = (size_t)w * h * 3 / 2;
            if (rb_push(fr.picOrderCnt, lin, linearSize, of, &bytesOut) != 0) {
                perror("write output");
                free(lin);
                mvcs_frame_release(ctx, &fr);
                result = 1;
                break;
            }
            free(lin);
        } else {
            if (rb_push(fr.picOrderCnt, px, pxLen, of, &bytesOut) != 0) {
                perror("write output");
                mvcs_frame_release(ctx, &fr);
                result = 1;
                break;
            }
        }
        frames++;
        printf("[OK] frame %u (AU %zu) %ux%u\n", frames, a, w, h);
        mvcs_frame_release(ctx, &fr);
    }

    if (result == 0 && rb_drain(of, &bytesOut) != 0) {
        perror("write output");
        result = 1;
    }
    while (g_rbN)
        free(g_rb[--g_rbN].data);

    if (fclose(of) != 0) {
        of = NULL;
        perror("close output");
        result = 1;
    } else {
        of = NULL;
    }
    printf("[INFO] wrote %s (%zu bytes, %u frames)\n", outPath, bytesOut, frames);

    if (result == 0 && frames == 0) {
        fprintf(stderr, "no frames decoded\n");
        result = 2;
    }
    if (goldenPath && result == 0) {
        FILE *gf = fopen(goldenPath, "rb");
        FILE *cf = fopen(outPath, "rb");
        if (!gf || !cf) {
            perror("open golden/output for comparison");
            if (gf)
                fclose(gf);
            if (cf)
                fclose(cf);
            result = 3;
        } else {
            int mismatch = 0;
            size_t idx = 0;
            int c, g;
            while ((c = fgetc(cf)) != EOF && (g = fgetc(gf)) != EOF) {
                if (c != g) {
                    if (mismatch < 5)
                        fprintf(stderr, "[DIFF] byte %zu: out=0x%02X golden=0x%02X\n", idx, c, g);
                    mismatch++;
                }
                idx++;
            }
            int ioError = ferror(cf) || ferror(gf);
            int extraC = fgetc(cf), extraG = fgetc(gf);
            fclose(gf);
            fclose(cf);
            if (!ioError && extraC == EOF && extraG == EOF && mismatch == 0 && idx == bytesOut) {
                printf("[GOLDEN] MATCH (%zu bytes)\n", idx);
            } else {
                printf("[GOLDEN] MISMATCH (compared %zu bytes; %d differing bytes)\n", idx, mismatch);
                result = 3;
            }
        }
    }

cleanup:
    if (f)
        fclose(f);
    if (of)
        fclose(of);
    if (ctx)
        mvcs_close(ctx);
    /* Bounded post-close settle while lock is held: prevent next process from
     * reopening immediately after engine/context teardown (dual-proc churn). */
    usleep(50000);
    vcs_lock_release();
    free(nalsPtr);
    free(auOffsets);
    free(data);
    return result;
}
