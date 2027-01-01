/*
 * myintel_mtlb_parser.mm -- Metal library container reader for the plugin.
 *
 * Two halves, both self-contained (MyIntelGPUMTLDriver.mm is untouched):
 *   1. a bounds-checked C parser for the 'MTLB' container that CoreDisplay
 *      ships as default.metallib (header, function table, AIR wrappers);
 *   2. MTLLibrary / MTLFunction objects backed by that table, returned from
 *      a MyIntelGPUMTLDevice category so a Metal plugin can consume the file
 *      without compiling anything.
 *
 * This reads bitcode; it does not compile it. newFunctionWithName: returns a
 * function object that carries the AIR bitcode location, not GPU code.
 */
#include "myintel_mtlb_parser.h"

#ifndef MYINTEL_MTLB_PARSER_NO_OBJC
#import "MyIntelGPUMTLDriver.hpp"
#endif

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* Same switch as MyIntelGPUMTLDriver.mm's CATRACE so one env var traces both
 * libraries: MYINTEL_CA_TRACE=1 prints every shader function CoreAnimation
 * asks for and whether the parsed table had it. */
static int mtlbTraceOn(void)
{
    static int on = -1;
    if (on < 0) on = getenv("MYINTEL_CA_TRACE") ? 1 : 0;
    return on;
}
#define MTLBTRACE(...) do { if (mtlbTraceOn()) fprintf(stderr, "[ca-trace] " __VA_ARGS__); } while (0)

/* ── little-endian readers (the file is LE like the host) ───────────────── */
static uint16_t mtlbRead16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t mtlbRead32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t mtlbRead64(const uint8_t *p)
{
    return (uint64_t)mtlbRead32(p) | ((uint64_t)mtlbRead32(p + 4) << 32);
}

static int mtlbTagIs(const uint8_t *tag, const char *want)
{
    return memcmp(tag, want, 4) == 0;
}

/* Fat Mach-O headers are big-endian, unlike everything else here. */
static uint32_t mtlbRead32BE(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t mtlbRead64LE(const uint8_t *p) { return mtlbRead64(p); }

/* ── dynamic function table ─────────────────────────────────────────────── */
static int mtlbGrowFunctions(myintel_mtlb_file *out, uint32_t need)
{
    if (need <= out->functionCapacity) return 1;
    uint32_t cap = out->functionCapacity ? out->functionCapacity : 64;
    while (cap < need) {
        if (cap > (UINT32_MAX / 2u)) { cap = need; break; }
        cap *= 2;
    }
    if (cap < need) cap = need;
    size_t bytes = (size_t)cap * sizeof(myintel_mtlb_function);
    myintel_mtlb_function *nf = (myintel_mtlb_function *)realloc(out->functions, bytes);
    if (!nf) return 0;
    /* zero the newly grown tail */
    if (cap > out->functionCapacity) {
        memset(nf + out->functionCapacity, 0,
               (size_t)(cap - out->functionCapacity) * sizeof(myintel_mtlb_function));
    }
    out->functions = nf;
    out->functionCapacity = cap;
    return 1;
}

void myintel_mtlb_free(myintel_mtlb_file *file)
{
    if (!file) return;
    free(file->functions);
    file->functions = NULL;
    file->functionCapacity = 0;
    file->functionCount = 0;
}

/* ── Mach-O (__TEXT,__metallib) extraction ────────────────────────────────
 * Some metallibs are Fat/Mach-O containers whose slices are Mach-O images
 * carrying the actual MTLB blob in section __TEXT,__metallib.  We extract
 * that section and parse it as a normal MTLB.  Bounds-checked throughout. */
static int mtlbFindMachOMetallibSection(const uint8_t *img, size_t imgLen,
                                        const uint8_t **out, size_t *outLen)
{
    if (!img || imgLen < 32) return 0;
    uint32_t magic = mtlbRead32(img);
    int is64 = 0, swap = 0;
    if (magic == 0xFEEDFACF) { is64 = 1; swap = 0; }
    else if (magic == 0xCFFAEDFE) { is64 = 1; swap = 0; } /* already LE on disk */
    else if (magic == 0xFEEDFACE) { is64 = 0; swap = 0; }
    else if (magic == 0xCEFAEDFE) { is64 = 0; swap = 0; }
    else return 0;

    /* Mach-O headers on disk for x86_64/arm64 slices in fat are native endian
     * (little-endian on Intel). The fat header itself is BE, but slice content
     * is LE. So just use LE readers. */
    const uint32_t ncmds = mtlbRead32(img + 16);
    const uint32_t sizeofcmds = mtlbRead32(img + 20);
    const size_t hdr = is64 ? 32 : 28;
    if (ncmds > 4096) return 0;
    if (sizeofcmds > imgLen - hdr) return 0;

    size_t o = hdr;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (o + 8 > hdr + sizeofcmds || o + 8 > imgLen) return 0;
        uint32_t cmd = mtlbRead32(img + o);
        uint32_t cmdsize = mtlbRead32(img + o + 4);
        if (cmdsize < 8 || o + cmdsize > hdr + sizeofcmds || o + cmdsize > imgLen) return 0;

        const uint32_t LC_SEGMENT_64 = 0x19;
        const uint32_t LC_SEGMENT    = 0x1;
        if ((is64 && cmd == LC_SEGMENT_64) || (!is64 && cmd == LC_SEGMENT)) {
            if (is64) {
                if (cmdsize < 72) { o += cmdsize; continue; }
                uint32_t nsects = mtlbRead32(img + o + 64);
                size_t so = o + 72;
                for (uint32_t j = 0; j < nsects; j++) {
                    if (so + 80 > o + cmdsize) break;
                    const char *sectname = (const char *)(img + so);
                    const char *segname  = (const char *)(img + so + 16);
                    uint32_t foff  = mtlbRead32(img + so + 48);
                    uint64_t sz64  = mtlbRead64LE(img + so + 40);
                    /* sectname/segname are 16-byte fixed fields (may not be NUL-terminated) */
                    if (strncmp(segname, "__TEXT", 16) == 0 && strncmp(sectname, "__metallib", 16) == 0) {
                        if (sz64 > 0 && foff <= imgLen && sz64 <= imgLen - foff) {
                            *out = img + foff;
                            *outLen = (size_t)sz64;
                            return 1;
                        }
                    }
                    (void)sz64;
                    so += 80;
                }
            } else {
                if (cmdsize < 56) { o += cmdsize; continue; }
                uint32_t nsects = mtlbRead32(img + o + 48);
                size_t so = o + 56;
                for (uint32_t j = 0; j < nsects; j++) {
                    if (so + 68 > o + cmdsize) break;
                    const char *sectname = (const char *)(img + so);
                    const char *segname  = (const char *)(img + so + 16);
                    uint32_t foff = mtlbRead32(img + so + 40);
                    uint32_t sz32 = mtlbRead32(img + so + 36);
                    if (strncmp(segname, "__TEXT", 16) == 0 && strncmp(sectname, "__metallib", 16) == 0) {
                        if (sz32 > 0 && foff <= imgLen && sz32 <= imgLen - foff) {
                            *out = img + foff;
                            *outLen = (size_t)sz32;
                            return 1;
                        }
                    }
                    so += 68;
                }
            }
        }
        o += cmdsize;
    }
    return 0;
}

/* ── Fat / universal container unwrapping ─────────────────────────────────
 * Apple ships default.metallib as a universal container: 0xcafebabe/0xcafebabf
 * followed by one arch entry per GPU family. Some slices are raw 'MTLB',
 * others are Mach-O images containing __TEXT,__metallib.  Prefer a raw MTLB
 * slice; otherwise extract __TEXT,__metallib from the first Mach-O slice
 * that has one.  Returns 1 and the slice when found, 0 when not a fat
 * container, -1 when fat but carries no usable metallib. */
static int mtlbFirstFatSlice(const uint8_t *data, size_t length,
                             const uint8_t **slice, size_t *sliceLen)
{
    if (length < 8)
        return 0;
    const int is64 = (data[0] == 0xCA && data[1] == 0xFE && data[2] == 0xBA && data[3] == 0xBF);
    const int is32 = (data[0] == 0xCA && data[1] == 0xFE && data[2] == 0xBA && data[3] == 0xBE);
    if (!is64 && !is32)
        return 0;
    const uint32_t n = mtlbRead32BE(data + 4);
    const size_t archSize = is64 ? 32 : 20;
    if (n == 0 || n > 64 || length < 8 + (size_t)n * archSize)
        return -1;
    /* First pass: prefer a raw MTLB slice. */
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *a = data + 8 + (size_t)i * archSize;
        uint64_t off, size;
        if (is64) {
            off  = ((uint64_t)mtlbRead32BE(a + 8) << 32) | mtlbRead32BE(a + 12);
            size = ((uint64_t)mtlbRead32BE(a + 16) << 32) | mtlbRead32BE(a + 20);
        } else {
            off  = mtlbRead32BE(a + 8);
            size = mtlbRead32BE(a + 12);
        }
        if (off > length || size > length - off || size < 0x58)
            continue;
        if (mtlbTagIs(data + off, "MTLB")) {
            *slice = data + off;
            *sliceLen = (size_t)size;
            return 1;
        }
    }
    /* Second pass: Mach-O slice containing __TEXT,__metallib (air64). */
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *a = data + 8 + (size_t)i * archSize;
        uint64_t off, size;
        if (is64) {
            off  = ((uint64_t)mtlbRead32BE(a + 8) << 32) | mtlbRead32BE(a + 12);
            size = ((uint64_t)mtlbRead32BE(a + 16) << 32) | mtlbRead32BE(a + 20);
        } else {
            off  = mtlbRead32BE(a + 8);
            size = mtlbRead32BE(a + 12);
        }
        if (off > length || size > length - off || size < 32)
            continue;
        const uint8_t *mtlb = NULL;
        size_t mtlbLen = 0;
        if (mtlbFindMachOMetallibSection(data + off, (size_t)size, &mtlb, &mtlbLen)) {
            if (mtlbLen >= 0x58 && mtlbTagIs(mtlb, "MTLB")) {
                *slice = mtlb;
                *sliceLen = mtlbLen;
                return 1;
            }
        }
    }
    return -1;
}

/* Unwrap raw MTLB / fat / Mach-O container into a pointer to an MTLB blob. */
static int mtlbUnwrapContainer(const uint8_t *data, size_t length,
                               const uint8_t **out, size_t *outLen)
{
    if (!data || length < 4) return 0;
    if (mtlbTagIs(data, "MTLB")) {
        *out = data;
        *outLen = length;
        return 1;
    }
    /* Fat container */
    const uint8_t *slice = NULL;
    size_t sliceLen = 0;
    int fr = mtlbFirstFatSlice(data, length, &slice, &sliceLen);
    if (fr > 0) { *out = slice; *outLen = sliceLen; return 1; }
    if (fr < 0) return 0; /* fat but no usable slice */

    /* Plain Mach-O image containing __TEXT,__metallib */
    const uint8_t *mtlb = NULL;
    size_t mtlbLen = 0;
    if (mtlbFindMachOMetallibSection(data, length, &mtlb, &mtlbLen)) {
        if (mtlbLen >= 0x58 && mtlbTagIs(mtlb, "MTLB")) {
            *out = mtlb;
            *outLen = mtlbLen;
            return 1;
        }
    }
    return 0;
}

int myintel_mtlb_parse(const uint8_t *data, size_t length, myintel_mtlb_file *out)
{
    if (out == NULL) return MYINTEL_MTLB_ERR_SHORT;
    memset(out, 0, sizeof(*out));
    if (data == NULL || length < 0x58) return MYINTEL_MTLB_ERR_SHORT;

    const uint8_t *slice = NULL;
    size_t sliceLen = 0;
    if (!mtlbUnwrapContainer(data, length, &slice, &sliceLen)) {
        /* Distinguish fat-without-slice from not-MTLB */
        if (length >= 4 && (data[0] == 0xCA && data[1] == 0xFE &&
                            (data[2] == 0xBA && (data[3] == 0xBE || data[3] == 0xBF))))
            return MYINTEL_MTLB_ERR_MAGIC;
        return mtlbTagIs(data, "MTLB") ? MYINTEL_MTLB_ERR_SHORT : MYINTEL_MTLB_ERR_MAGIC;
    }
    data = slice;
    length = sliceLen;

    if (!mtlbTagIs(data, "MTLB")) return MYINTEL_MTLB_ERR_MAGIC;

    out->data           = data;
    out->length         = length;
    out->fileSize       = mtlbRead32(data + 0x10);
    out->metadataOffset = mtlbRead32(data + 0x18);
    out->airOffset      = mtlbRead32(data + 0x48);
    out->airSize        = mtlbRead32(data + 0x50);
    out->declaredFunctions = mtlbRead32(data + 0x54);

    if (out->fileSize == 0 || out->fileSize > length) return MYINTEL_MTLB_ERR_RANGE;
    if (out->metadataOffset < 0x58 ||
        (size_t)out->metadataOffset + 8 > length) return MYINTEL_MTLB_ERR_RANGE;
    if ((size_t)out->airOffset > length ||
        (size_t)out->airSize > length - (size_t)out->airOffset) return MYINTEL_MTLB_ERR_RANGE;

    /* metadata must lie before the AIR section (normal layout) */
    const size_t mdEnd = (out->airOffset > 0 && out->airOffset <= length) ? out->airOffset : length;
    if ((size_t)out->metadataOffset + 8 > mdEnd) return MYINTEL_MTLB_ERR_RANGE;

    const uint32_t count = mtlbRead32(data + out->metadataOffset);
    uint32_t blockLen = mtlbRead32(data + out->metadataOffset + 4);
    size_t o = (size_t)out->metadataOffset + 8;

    /* pre-allocate (grow dynamically as needed) */
    if (count > 0 && !mtlbGrowFunctions(out, count)) return MYINTEL_MTLB_ERR_TOO_MANY;

    for (uint32_t i = 0; i < count; i++) {
        if (o + 6 > mdEnd) { myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_METADATA; }

        /* Parse one block into a temporary function record. */
        myintel_mtlb_function fn;
        memset(&fn, 0, sizeof(fn));
        uint64_t airRel = UINT64_MAX;
        int      haveAirRel = 0;
        const size_t blockStart = o;
        if (blockLen == 0 || blockStart + blockLen > mdEnd) {
            myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_METADATA;
        }
        /* Save blockEnd before inner loop may update blockLen via ENDT */
        const size_t blockEnd = blockStart + blockLen;

        for (;;) {
            if (o + 6 > mdEnd) { myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_METADATA; }
            const uint8_t *tag = data + o;
            const uint16_t len = mtlbRead16(data + o + 4);

            /* ENDT is special: its "len" field is not a normal payload length and
             * may be garbage on the last block. Handle before bounds-checking len. */
            if (mtlbTagIs(tag, "ENDT")) {
                if (o + 8 > mdEnd) { myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_METADATA; }
                blockLen = mtlbRead32(data + o + 4);
                o += 8;
                break;
            }

            if ((size_t)len > mdEnd - (o + 6)) { myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_METADATA; }
            const uint8_t *payload = data + o + 6;

            if (mtlbTagIs(tag, "NAME")) {
                size_t n = len < (MYINTEL_MTLB_NAME_MAX - 1) ? len : (MYINTEL_MTLB_NAME_MAX - 1);
                memcpy(fn.name, payload, n);
                fn.name[n] = '\0';
            } else if (mtlbTagIs(tag, "TYPE")) {
                if (len >= 2) fn.type = mtlbRead16(payload);
                else if (len >= 1) fn.type = payload[0];
            } else if (mtlbTagIs(tag, "HASH")) {
                size_t n = len < sizeof(fn.hash) ? len : sizeof(fn.hash);
                memcpy(fn.hash, payload, n);
                fn.hashLen = (uint32_t)n;
            } else if (mtlbTagIs(tag, "OFFT")) {
                /* three u64; the third is the AIR-section-relative offset. */
                if (len >= 24) {
                    airRel = mtlbRead64(payload + 16);
                    haveAirRel = 1;
                } else if (len >= 8) {
                    /* some variants store a single u64 */
                    airRel = mtlbRead64(payload);
                    haveAirRel = 1;
                }
            } else if (mtlbTagIs(tag, "MDSZ")) {
                if (len >= 8) fn.airChunkSize = (uint32_t)mtlbRead64(payload);
                else if (len >= 4) fn.airChunkSize = mtlbRead32(payload);
            } else if (mtlbTagIs(tag, "RFLT")) {
                if (len >= 8) fn.reflectLen = (uint32_t)mtlbRead64(payload);
                else if (len >= 4) fn.reflectLen = mtlbRead32(payload);
            }

            o += 6 + (size_t)len;
        }

        if (o != blockEnd) { myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_METADATA; }

        /* Skip extern/visible or incomplete entries that carry no AIR bitcode.
         * These appear in real system metallibs (e.g. extern references) and
         * must not abort parsing of the whole file. */
        const int noAir = (!haveAirRel || airRel == UINT64_MAX || fn.airChunkSize == 0);
        if (fn.name[0] == '\0' || noAir) {
            continue;
        }

        if (fn.airChunkSize < 16) { myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_WRAPPER; }

        const uint64_t abs = (uint64_t)out->airOffset + airRel;
        if (abs > length || (uint64_t)fn.airChunkSize > length - abs) {
            myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_RANGE;
        }
        fn.airChunkOffset = (uint32_t)abs;

        fn.wrapperMagic = mtlbRead32(data + abs);
        if (fn.wrapperMagic != MYINTEL_MTLB_WRAPPER_MAGIC) {
            /* Bad wrapper on an entry that claimed to have AIR: skip defensively. */
            continue;
        }
        fn.wrapperVersion = mtlbRead32(data + abs + 4);
        const uint32_t wOff  = mtlbRead32(data + abs + 8);
        const uint32_t wSize = mtlbRead32(data + abs + 12);
        if (wOff > fn.airChunkSize || wSize > fn.airChunkSize - wOff) {
            myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_WRAPPER;
        }
        if ((uint64_t)abs + wOff + wSize > length) { myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_RANGE; }
        const uint8_t *bc = data + abs + wOff;
        if (!(bc[0] == 'B' && bc[1] == 'C' && bc[2] == 0xC0 && bc[3] == 0xDE)) {
            /* Not real bitcode (could be an extern placeholder) — skip. */
            continue;
        }
        fn.bitcodeOffset = (uint32_t)(abs + wOff);
        fn.bitcodeSize   = wSize;

        if (!mtlbGrowFunctions(out, out->functionCount + 1)) {
            myintel_mtlb_free(out); return MYINTEL_MTLB_ERR_TOO_MANY;
        }
        out->functions[out->functionCount++] = fn;
    }

    return MYINTEL_MTLB_OK;
}

const myintel_mtlb_function *myintel_mtlb_find(const myintel_mtlb_file *file, const char *name)
{
    if (file == NULL || name == NULL) return NULL;
    for (uint32_t i = 0; i < file->functionCount; i++) {
        if (strncmp(file->functions[i].name, name, MYINTEL_MTLB_NAME_MAX) == 0)
            return &file->functions[i];
    }
    return NULL;
}

const char *myintel_mtlb_type_name(uint32_t type)
{
    switch (type) {
    case 0:  return "vertex";
    case 1:  return "fragment";
    case 2:  return "kernel";
    default: return "other";
    }
}

const char *myintel_mtlb_error_name(int err)
{
    switch (err) {
    case MYINTEL_MTLB_OK:           return "OK";
    case MYINTEL_MTLB_ERR_SHORT:    return "SHORT";
    case MYINTEL_MTLB_ERR_MAGIC:    return "MAGIC";
    case MYINTEL_MTLB_ERR_RANGE:    return "RANGE";
    case MYINTEL_MTLB_ERR_METADATA: return "METADATA";
    case MYINTEL_MTLB_ERR_WRAPPER:  return "WRAPPER";
    case MYINTEL_MTLB_ERR_TOO_MANY: return "TOO_MANY";
    default:                       return "?";
    }
}
#ifndef MYINTEL_MTLB_PARSER_NO_OBJC
#import <CommonCrypto/CommonDigest.h>

static MTLFunctionType mtlbFunctionType(uint32_t type)
{
    switch (type) {
    case 0:  return MTLFunctionTypeVertex;
    case 1:  return MTLFunctionTypeFragment;
    default: return MTLFunctionTypeKernel;
    }
}

@interface MyIntelMTLBParsedFunction : NSObject <MTLFunction>
- (instancetype)initWithName:(NSString *)name
                     device:(id<MTLDevice>)device
               functionType:(MTLFunctionType)functionType
              bitcodeOffset:(uint32_t)bitcodeOffset
                bitcodeSize:(uint32_t)bitcodeSize
                   fileData:(NSData *)fileData;
@property (nonatomic, readonly) uint32_t bitcodeOffset;
@property (nonatomic, readonly) uint32_t bitcodeSize;
- (NSData *)bitcodeData;
@end

@implementation MyIntelMTLBParsedFunction {
    NSString       *_name;
    id<MTLDevice>   _device;
    MTLFunctionType _functionType;
    NSString       *_label;
    uint32_t        _bitcodeOffset;
    uint32_t        _bitcodeSize;
    NSData         *_fileData;
    uint8_t         _bitCodeHash[32];
    BOOL            _bitCodeHashReady;
}

@synthesize bitcodeOffset = _bitcodeOffset;
@synthesize bitcodeSize = _bitcodeSize;

- (instancetype)initWithName:(NSString *)name
                     device:(id<MTLDevice>)device
               functionType:(MTLFunctionType)functionType
              bitcodeOffset:(uint32_t)bitcodeOffset
                bitcodeSize:(uint32_t)bitcodeSize
                   fileData:(NSData *)fileData
{
    self = [super init];
    if (self) {
        _name = [name copy];
        _device = device;
        _functionType = functionType;
        _bitcodeOffset = bitcodeOffset;
        _bitcodeSize = bitcodeSize;
        _fileData = fileData;
        memset(_bitCodeHash, 0, sizeof(_bitCodeHash));
        _bitCodeHashReady = NO;
    }
    return self;
}

- (NSData *)bitcodeData
{
    if (!_fileData) return nil;
    if ((NSUInteger)_bitcodeOffset + (NSUInteger)_bitcodeSize > _fileData.length) return nil;
    return [_fileData subdataWithRange:NSMakeRange(_bitcodeOffset, _bitcodeSize)];
}

- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (NSString *)name { return _name ?: @""; }
- (MTLFunctionType)functionType { return _functionType; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return @[]; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return @[]; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (NSArray<NSString *> *)externFunctionNames { return @[]; }
- (NSArray *)arguments { return @[]; }
- (id)returnType { return nil; }
/* MTLFunctionSPI: raw pointer to 32-byte SHA-256 hash. Must NEVER be NULL. */
- (const void *)bitCodeHash {
    if (!_bitCodeHashReady) {
        NSData *bc = [self bitcodeData];
        if (bc.length > 0) {
            CC_SHA256(bc.bytes, (CC_LONG)bc.length, _bitCodeHash);
        } else {
            const char *n = _name.UTF8String ?: "";
            CC_SHA256(n, (CC_LONG)strlen(n), _bitCodeHash);
        }
        _bitCodeHashReady = YES;
    }
    return (const void *)_bitCodeHash;
}
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
{ (void)bufferIndex; return nil; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
                                                 reflection:(MTLAutoreleasedArgument _Nullable)reflection
{ (void)bufferIndex; (void)reflection; return nil; }
@end

@interface MyIntelMTLBParsedLibrary : NSObject <MTLLibrary>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                     fileData:(NSData *)fileData
                    functions:(const myintel_mtlb_file *)parsed;
@end

@implementation MyIntelMTLBParsedLibrary {
    id<MTLDevice>    _device;
    NSData          *_fileData;
    myintel_mtlb_file _parsed;
    NSString        *_label;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                     fileData:(NSData *)fileData
                    functions:(const myintel_mtlb_file *)parsed
{
    self = [super init];
    if (self && parsed) {
        _device = device;
        _fileData = fileData;      /* keeps _parsed.data valid */
        _parsed = *parsed;
    }
    return self;
}

- (void)dealloc
{
    myintel_mtlb_free(&_parsed);
}

- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return @""; }
- (NSArray<NSString *> *)externFunctionNames { return @[]; }

- (NSArray<NSString *> *)functionNames
{
    NSMutableArray<NSString *> *names =
        [NSMutableArray arrayWithCapacity:(NSUInteger)_parsed.functionCount];
    for (uint32_t i = 0; i < _parsed.functionCount; i++) {
        NSString *name = [NSString stringWithUTF8String:_parsed.functions[i].name];
        if (name) [names addObject:name];
    }
    return names;
}

- (const myintel_mtlb_function *)mtlbFindFunctionNamed:(NSString *)functionName
{
    if (!functionName) return NULL;
    const char *want = functionName.UTF8String;
    if (!want) return NULL;
    const myintel_mtlb_function *fn = myintel_mtlb_find(&_parsed, want);
    if (fn) return fn;
    /* Fallback: some callers pass a base name while the metallib stores a
     * specialized/qualified variant (e.g. constant-specialized names). */
    size_t wantLen = strlen(want);
    const myintel_mtlb_function *best = NULL;
    for (uint32_t i = 0; i < _parsed.functionCount; i++) {
        const char *n = _parsed.functions[i].name;
        if (strncmp(n, want, wantLen) == 0) {
            char next = n[wantLen];
            if (next == '\0' || next == '.' || next == '_') { best = &_parsed.functions[i]; break; }
        }
    }
    return best;
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
{
    const myintel_mtlb_function *fn = [self mtlbFindFunctionNamed:functionName];
    MTLBTRACE("parsed library newFunctionWithName:%s -> %s\n",
              functionName.UTF8String ?: "(nil)", fn ? "FOUND" : "nil");
    if (fn == NULL) return nil;
    NSString *resolvedName = functionName;
    if (fn->name[0] != '\0') {
        NSString *n = [NSString stringWithUTF8String:fn->name];
        if (n) resolvedName = n;
    }
    return [[MyIntelMTLBParsedFunction alloc] initWithName:resolvedName
                                                    device:_device
                                              functionType:mtlbFunctionType(fn->type)
                                             bitcodeOffset:fn->bitcodeOffset
                                               bitcodeSize:fn->bitcodeSize
                                                  fileData:_fileData];
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                       constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error
{
    MTLBTRACE("parsed library newFunctionWithName:%s constantValues:%s\n",
              name.UTF8String ?: "(nil)", constantValues ? "set" : "nil");
    (void)constantValues;
    id<MTLFunction> fn = [self newFunctionWithName:name];
    if (!fn) {
        if (error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorFunctionNotFound
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"function not found: %@",
                                                     name ?: @"(nil)"]}];
        return nil;
    }
    if (error) *error = nil;
    return fn;
}

- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler
{
    (void)constantValues;
    id<MTLFunction> fn = [self newFunctionWithName:name];
    if (completionHandler) {
        if (!fn) {
            NSError *err = [NSError errorWithDomain:MTLLibraryErrorDomain
                                               code:MTLLibraryErrorFunctionNotFound
                                           userInfo:@{NSLocalizedDescriptionKey:
                                                          [NSString stringWithFormat:@"function not found: %@",
                                                           name ?: @"(nil)"]}];
            completionHandler(nil, err);
        } else {
            completionHandler(fn, nil);
        }
    }
}

- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler
{
    id<MTLFunction> fn = [self newFunctionWithName:(descriptor.name ?: @"")];
    if (completionHandler) {
        if (!fn) {
            NSError *err = [NSError errorWithDomain:MTLLibraryErrorDomain
                                               code:MTLLibraryErrorFunctionNotFound
                                           userInfo:@{NSLocalizedDescriptionKey:
                                                          [NSString stringWithFormat:@"function not found: %@",
                                                           descriptor.name ?: @"(nil)"]}];
            completionHandler(nil, err);
        } else {
            completionHandler(fn, nil);
        }
    }
}

- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                      error:(NSError **)error
{
    id<MTLFunction> fn = [self newFunctionWithName:(descriptor.name ?: @"")];
    if (!fn) {
        if (error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorFunctionNotFound
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"function not found: %@",
                                                     descriptor.name ?: @"(nil)"]}];
        return nil;
    }
    if (error) *error = nil;
    return fn;
}

- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                           completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler
{
    (void)descriptor;
    NSError *err = [NSError errorWithDomain:MTLLibraryErrorDomain
                                       code:MTLLibraryErrorUnsupported
                                   userInfo:@{NSLocalizedDescriptionKey: @"intersection functions are not supported"}];
    if (completionHandler) completionHandler(nil, err);
}

- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                                                    error:(NSError **)error
{
    (void)descriptor;
    if (error)
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                     code:MTLLibraryErrorUnsupported
                                 userInfo:@{NSLocalizedDescriptionKey: @"intersection functions are not supported"}];
    return nil;
}
@end

/* ── Device category: backing for MTLDevice URL/File/Data selectors ────── */
@implementation MyIntelGPUMTLDevice (MTLBParser)

- (id<MTLLibrary>)newLibraryWithMTLBData:(NSData *)fileData error:(NSError **)error
{
    if (fileData == nil || fileData.length == 0) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorUnsupported
                                     userInfo:@{NSLocalizedDescriptionKey: @"MTLB library data is empty"}];
        }
        return nil;
    }

    myintel_mtlb_file parsed;
    int perr = myintel_mtlb_parse((const uint8_t *)fileData.bytes, fileData.length, &parsed);
    if (perr != MYINTEL_MTLB_OK) {
        if (error) {
            NSString *msg = [NSString stringWithFormat:@"MTLB parse failed (%s)", myintel_mtlb_error_name(perr)];
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorCompileFailure
                                     userInfo:@{NSLocalizedDescriptionKey: msg}];
        }
        return nil;
    }

    if (error) *error = nil;
    return [[MyIntelMTLBParsedLibrary alloc] initWithDevice:self
                                                   fileData:fileData
                                                  functions:&parsed];
}

- (id<MTLLibrary>)newLibraryWithMTLBContentsOfFile:(NSString *)path
                                             error:(NSError **)error
{
    if (path == nil || path.length == 0) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorUnsupported
                                     userInfo:@{NSLocalizedDescriptionKey: @"MTLB filepath is nil"}];
        }
        return nil;
    }
    NSError *ioErr = nil;
    NSData *fileData = [NSData dataWithContentsOfFile:path options:0 error:&ioErr];
    if (fileData == nil) {
        if (error) *error = ioErr;
        return nil;
    }
    return [self newLibraryWithMTLBData:fileData error:error];
}

- (id<MTLLibrary>)newLibraryWithMTLBContentsOfFile:(NSString *)path
{
    return [self newLibraryWithMTLBContentsOfFile:path error:nil];
}

- (id<MTLLibrary>)newLibraryWithMTLBContentsOfFile:(NSString *)path
                                     functionCount:(uint32_t *)functionCountOut
{
    if (functionCountOut) *functionCountOut = 0;
    id<MTLLibrary> lib = [self newLibraryWithMTLBContentsOfFile:path error:nil];
    if (lib && functionCountOut) *functionCountOut = (uint32_t)lib.functionNames.count;
    return lib;
}

@end
#endif /* MYINTEL_MTLB_PARSER_NO_OBJC */
