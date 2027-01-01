#ifndef MYINTEL_MTLB_PARSER_H
#define MYINTEL_MTLB_PARSER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Metal library container ('MTLB'), as shipped in CoreDisplay's
 * default.metallib. Layout on this machine (24,128 B file):
 *
 *   0x00 'MTLB' + version words
 *   0x10 u64 total file size
 *   0x18 u64 metadata offset
 *   0x48 u64 AIR bitcode section offset
 *   0x50 u64 AIR bitcode section size
 *   0x54 u32 declared function count
 *
 * Metadata is a chain of blocks:
 *   [u32 count][u32 block0 length][block0] ... [blockN]
 * where a block is a run of TLVs:
 *   tag[4] + u16 length + payload[length]
 * (NAME/TYPE/HASH/OFFT/VERS/MDSZ/RFLT), terminated by:
 *   'ENDT' + u32 nextBlockLength
 * so the next block starts right after that u32.
 *
 * OFFT payload = three u64; the third is the function's offset relative to
 * the AIR section. MDSZ = the AIR chunk size (wrapper + bitcode). Each chunk
 * starts with the LLVM bitcode wrapper:
 *   u32 magic 0x0B17C0DE | u32 version | u32 bitcode offset | u32 bitcode size
 * and the raw bitcode ('BC' 0xC0 0xDE) follows at the wrapper's offset. */

/* Heap-allocated function table: system metallibs can be very large
 * (ci_filters.metallib ~612, MPSCore.metallib ~4470 functions). Names can
 * exceed 64 chars (e.g. specialized/constant-function variants). */
#define MYINTEL_MTLB_NAME_MAX      256
#define MYINTEL_MTLB_WRAPPER_MAGIC 0x0B17C0DEu

typedef struct {
    char     name[MYINTEL_MTLB_NAME_MAX];
    uint32_t type;            /* TYPE payload: 0 = vertex, 1 = fragment, 2 = kernel */
    uint32_t airChunkOffset;   /* absolute file offset of the AIR chunk */
    uint32_t airChunkSize;     /* MDSZ: wrapper header + bitcode */
    uint32_t wrapperMagic;     /* must be MYINTEL_MTLB_WRAPPER_MAGIC */
    uint32_t wrapperVersion;
    uint32_t bitcodeOffset;    /* absolute file offset of the raw bitcode */
    uint32_t bitcodeSize;      /* wrapper's bitcode size field */
    uint8_t  hash[32];
    uint32_t hashLen;
    uint32_t reflectLen;
} myintel_mtlb_function;

typedef struct {
    const uint8_t        *data;   /* borrowed: caller keeps the buffer alive */
    size_t                length;
    uint32_t              fileSize;
    uint32_t              metadataOffset;
    uint32_t              airOffset;
    uint32_t              airSize;
    uint32_t              declaredFunctions;
    uint32_t              functionCount;
    uint32_t              functionCapacity;
    myintel_mtlb_function *functions; /* heap-owned, freed by myintel_mtlb_free() */
} myintel_mtlb_file;

enum {
    MYINTEL_MTLB_OK            = 0,
    MYINTEL_MTLB_ERR_SHORT     = 1,  /* buffer smaller than the header */
    MYINTEL_MTLB_ERR_MAGIC     = 2,  /* not 'MTLB' */
    MYINTEL_MTLB_ERR_RANGE     = 3,  /* offset/length leaves the buffer */
    MYINTEL_MTLB_ERR_METADATA  = 4,  /* malformed TLV stream */
    MYINTEL_MTLB_ERR_WRAPPER   = 5,  /* AIR wrapper magic/offset/size wrong */
    MYINTEL_MTLB_ERR_TOO_MANY  = 6   /* more functions than the table holds */
};

/* Parses a whole MTLB image. Never reads outside [data, data+length).
 * Returns MYINTEL_MTLB_OK or one of the MYINTEL_MTLB_ERR_* values.
 * On success out->functions is heap-allocated; caller must call myintel_mtlb_free(). */
int myintel_mtlb_parse(const uint8_t *data, size_t length, myintel_mtlb_file *out);

/* Releases heap storage owned by a parsed file (safe on zeroed/failed parse). */
void myintel_mtlb_free(myintel_mtlb_file *file);

/* Function lookup by name; NULL when absent. */
const myintel_mtlb_function *myintel_mtlb_find(const myintel_mtlb_file *file, const char *name);

/* "vertex" / "fragment" / "other". */
const char *myintel_mtlb_type_name(uint32_t type);

/* Symbolic name for a MYINTEL_MTLB_ERR_* value ("OK", "RANGE", ...). */
const char *myintel_mtlb_error_name(int err);

#ifdef __cplusplus
}
#endif

#ifdef __OBJC__
#import "MyIntelGPUMTLDriver.hpp"

@interface MyIntelGPUMTLDevice (MTLBParser)
- (id<MTLLibrary>)newLibraryWithMTLBData:(NSData *)fileData error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithMTLBContentsOfFile:(NSString *)path;
- (id<MTLLibrary>)newLibraryWithMTLBContentsOfFile:(NSString *)path
                                     functionCount:(uint32_t *)functionCountOut;
- (id<MTLLibrary>)newLibraryWithMTLBContentsOfFile:(NSString *)path
                                             error:(NSError **)error;
@end
#endif

#endif /* MYINTEL_MTLB_PARSER_H */
