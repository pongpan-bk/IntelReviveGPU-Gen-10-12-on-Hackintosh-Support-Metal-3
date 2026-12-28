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

#import "MyIntelGPUMTLDriver.hpp"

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

/* ── Fat (universal) container unwrapping ─────────────────────────────────
 * Apple ships default.metallib as a universal container: 0xcafebabe/0xcafebabf
 * followed by one arch entry per GPU family. None of those slices belongs to
 * an Intel Gen12 GPU (19 slices measured in QuartzCore's file: one 'MTLB' plus
 * eighteen Mach-O binaries), but every slice embeds the same architecture
 * independent AIR bitcode and function table, so the first slice that starts
 * with 'MTLB' is enough to enumerate the real function names.
 * Returns 1 and the slice when found, 0 when data is not a fat container,
 * -1 when it is fat but carries no 'MTLB' slice. */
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
        if (!mtlbTagIs(data + off, "MTLB"))
            continue;
        *slice = data + off;
        *sliceLen = (size_t)size;
        return 1;
    }
    return -1;
}

int myintel_mtlb_parse(const uint8_t *data, size_t length, myintel_mtlb_file *out)
{
    if (out == NULL) return MYINTEL_MTLB_ERR_SHORT;
    memset(out, 0, sizeof(*out));
    if (data == NULL || length < 0x58) return MYINTEL_MTLB_ERR_SHORT;

    const uint8_t *slice = NULL;
    size_t sliceLen = 0;
    if (mtlbFirstFatSlice(data, length, &slice, &sliceLen) > 0) {
        data = slice;
        length = sliceLen;
    }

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
        (size_t)out->metadataOffset + 8 > (size_t)out->airOffset) return MYINTEL_MTLB_ERR_RANGE;
    if ((size_t)out->airOffset > length ||
        (size_t)out->airSize > length - (size_t)out->airOffset) return MYINTEL_MTLB_ERR_RANGE;
    if (out->declaredFunctions > MYINTEL_MTLB_MAX_FUNCTIONS) return MYINTEL_MTLB_ERR_TOO_MANY;

    const size_t mdEnd = out->airOffset;
    const uint32_t count = mtlbRead32(data + out->metadataOffset);
    uint32_t blockLen = mtlbRead32(data + out->metadataOffset + 4);
    size_t o = (size_t)out->metadataOffset + 8;

    if (count > MYINTEL_MTLB_MAX_FUNCTIONS) return MYINTEL_MTLB_ERR_TOO_MANY;

    for (uint32_t i = 0; i < count; i++) {
        myintel_mtlb_function *fn = &out->functions[i];
        uint64_t airRel = 0;
        int      haveAirRel = 0;
        const size_t blockStart = o;

        if (blockLen == 0 || blockStart + blockLen > mdEnd) return MYINTEL_MTLB_ERR_METADATA;
        const size_t blockEnd = blockStart + blockLen;

        for (;;) {
            if (o + 6 > mdEnd) return MYINTEL_MTLB_ERR_METADATA;
            const uint8_t *tag = data + o;
            const uint16_t len = mtlbRead16(data + o + 4);
            if ((size_t)len > mdEnd - (o + 6)) return MYINTEL_MTLB_ERR_METADATA;
            const uint8_t *payload = data + o + 6;

            if (mtlbTagIs(tag, "NAME")) {
                size_t n = len < (MYINTEL_MTLB_NAME_MAX - 1) ? len : (MYINTEL_MTLB_NAME_MAX - 1);
                memcpy(fn->name, payload, n);
                fn->name[n] = '\0';
            } else if (mtlbTagIs(tag, "TYPE")) {
                fn->type = len ? payload[0] : 0;
            } else if (mtlbTagIs(tag, "HASH")) {
                size_t n = len < sizeof(fn->hash) ? len : sizeof(fn->hash);
                memcpy(fn->hash, payload, n);
                fn->hashLen = (uint32_t)n;
            } else if (mtlbTagIs(tag, "OFFT")) {
                /* three u64; the third is the AIR-section-relative offset. */
                if (len >= 24) {
                    airRel = mtlbRead64(payload + 16);
                    haveAirRel = 1;
                }
            } else if (mtlbTagIs(tag, "MDSZ")) {
                if (len >= 8) fn->airChunkSize = (uint32_t)mtlbRead64(payload);
            } else if (mtlbTagIs(tag, "RFLT")) {
                if (len >= 8) fn->reflectLen = (uint32_t)mtlbRead64(payload);
            }

            if (mtlbTagIs(tag, "ENDT")) {
                /* 'ENDT' + u32 next block length (u16 length + u16 pad). */
                if (o + 8 > mdEnd) return MYINTEL_MTLB_ERR_METADATA;
                blockLen = mtlbRead32(data + o + 4);
                o += 8;
                break;
            }

            o += 6 + (size_t)len;
        }

        if (o != blockEnd) return MYINTEL_MTLB_ERR_METADATA;
        if (fn->name[0] == '\0' || !haveAirRel || fn->airChunkSize == 0)
            return MYINTEL_MTLB_ERR_METADATA;
        if (fn->airChunkSize < 16) return MYINTEL_MTLB_ERR_WRAPPER;

        const uint64_t abs = (uint64_t)out->airOffset + airRel;
        if (abs > length || (uint64_t)fn->airChunkSize > length - abs)
            return MYINTEL_MTLB_ERR_RANGE;
        fn->airChunkOffset = (uint32_t)abs;

        fn->wrapperMagic = mtlbRead32(data + abs);
        if (fn->wrapperMagic != MYINTEL_MTLB_WRAPPER_MAGIC) return MYINTEL_MTLB_ERR_WRAPPER;
        fn->wrapperVersion = mtlbRead32(data + abs + 4);
        const uint32_t wOff  = mtlbRead32(data + abs + 8);
        const uint32_t wSize = mtlbRead32(data + abs + 12);
        if (wOff > fn->airChunkSize || wSize > fn->airChunkSize - wOff) return MYINTEL_MTLB_ERR_WRAPPER;
        if ((uint64_t)abs + wOff + wSize > length) return MYINTEL_MTLB_ERR_RANGE;
        const uint8_t *bc = data + abs + wOff;
        if (!(bc[0] == 'B' && bc[1] == 'C' && bc[2] == 0xC0 && bc[3] == 0xDE))
            return MYINTEL_MTLB_ERR_WRAPPER;
        fn->bitcodeOffset = (uint32_t)(abs + wOff);
        fn->bitcodeSize   = wSize;

        out->functionCount = i + 1;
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

/* =========================================================================
 *  MTLB-backed MTLLibrary / MTLFunction
 *
 *  Backed by the parsed table only: function lookup, names and the AIR
 *  bitcode location. No shader is compiled and no GPU object is created.
 * ======================================================================= */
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
                bitcodeSize:(uint32_t)bitcodeSize;
@property (nonatomic, readonly) uint32_t bitcodeOffset;
@property (nonatomic, readonly) uint32_t bitcodeSize;
@end

@implementation MyIntelMTLBParsedFunction {
    NSString       *_name;
    id<MTLDevice>   _device;
    MTLFunctionType _functionType;
    NSString       *_label;
    uint32_t        _bitcodeOffset;
    uint32_t        _bitcodeSize;
}

@synthesize bitcodeOffset = _bitcodeOffset;
@synthesize bitcodeSize = _bitcodeSize;

- (instancetype)initWithName:(NSString *)name
                     device:(id<MTLDevice>)device
               functionType:(MTLFunctionType)functionType
              bitcodeOffset:(uint32_t)bitcodeOffset
                bitcodeSize:(uint32_t)bitcodeSize
{
    self = [super init];
    if (self) {
        _name = [name copy];
        _device = device;
        _functionType = functionType;
        _bitcodeOffset = bitcodeOffset;
        _bitcodeSize = bitcodeSize;
    }
    return self;
}

- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (NSString *)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return @[]; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return @[]; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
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

- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }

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

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
{
    const myintel_mtlb_function *fn = myintel_mtlb_find(&_parsed, functionName.UTF8String);
    MTLBTRACE("parsed library newFunctionWithName:%s -> %s\n",
              functionName.UTF8String ?: "(nil)", fn ? "FOUND" : "nil");
    if (fn == NULL) return nil;
    return [[MyIntelMTLBParsedFunction alloc] initWithName:functionName
                                                    device:_device
                                              functionType:mtlbFunctionType(fn->type)
                                             bitcodeOffset:fn->bitcodeOffset
                                               bitcodeSize:fn->bitcodeSize];
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                       constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error
{
    MTLBTRACE("parsed library newFunctionWithName:%s constantValues:%s\n",
              name.UTF8String ?: "(nil)", constantValues ? "set" : "nil");
    (void)constantValues;
    if (error) *error = nil;
    return [self newFunctionWithName:name];
}

- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler
{
    (void)constantValues;
    if (completionHandler) completionHandler([self newFunctionWithName:name], nil);
}

- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler
{
    if (completionHandler) completionHandler([self newFunctionWithName:(descriptor.name ?: @"")], nil);
}

- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                      error:(NSError **)error
{
    if (error) *error = nil;
    return [self newFunctionWithName:(descriptor.name ?: @"")];
}

- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                           completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler
{
    (void)descriptor;
    if (completionHandler) completionHandler(nil, nil);
}

- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                                                    error:(NSError **)error
{
    (void)descriptor;
    if (error) *error = nil;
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
