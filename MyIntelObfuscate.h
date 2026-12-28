

#ifndef __MY_INTEL_OBFUSCATE_H__
#define __MY_INTEL_OBFUSCATE_H__

#include <stdint.h>
#include <string.h>

#define OBFUSCATE_XOR_KEY 0x5A

#define DECRYPT_STRING(encrypted, buffer, len) \
    do { \
        for (int _i = 0; _i < (len); _i++) { \
            (buffer)[_i] = (char)((encrypted)[_i] ^ OBFUSCATE_XOR_KEY); \
        } \
        (buffer)[(len)] = '\0'; \
    } while (0)

static const uint8_t ENCRYPTED_MyIntelVCS[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x0C, 0x19, 0x09};

static const uint8_t ENCRYPTED_MyIntelVCSClient[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x0C,
                                                     0x19, 0x09, 0x19, 0x36, 0x33, 0x3F, 0x34, 0x2E};

static const uint8_t ENCRYPTED_MyIntelGPU[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1D, 0x0A, 0x0F};

static const uint8_t ENCRYPTED_MyIntelRing[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x08, 0x33, 0x34, 0x3D};

static const uint8_t ENCRYPTED_MyIntelFramebuffer[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1C, 0x28,
                                                       0x3B, 0x37, 0x3F, 0x38, 0x2F, 0x3C, 0x3C, 0x3F, 0x28};

static const uint8_t ENCRYPTED_IOUserClientClass[] = {0x13, 0x15, 0x0F, 0x29, 0x3F, 0x28, 0x19, 0x36, 0x33,
                                                      0x3F, 0x34, 0x2E, 0x19, 0x36, 0x3B, 0x29, 0x29};

static inline uint32_t obf_getVCSBase(void) {
    
    volatile uint32_t a = 0x0E0000;
    volatile uint32_t b = 0x0E0000;
    return (a + b);
}

static inline uint32_t obf_getRingTail(void) {
    
    volatile uint32_t x = 0x15;
    return (x << 1) + 6;
}

static inline uint32_t obf_getRingHead(void) {
    
    volatile uint32_t x = 0x15;
    return (x << 1) + 10;
}

static inline uint32_t obf_getRingStart(void) {
    
    volatile uint32_t x = 0x15;
    return (x << 1) + 14;
}

static inline uint32_t obf_getRingCtl(void) {
    
    volatile uint32_t x = 0x15;
    return (x << 1) + 18;
}

static inline uint32_t obf_getMfxStatus(void) {
    
    volatile uint32_t x = 0x0400;
    return (x << 1);
}

static inline uint32_t obf_getHcpStatus(void) {
    
    volatile uint32_t x = 0x1400;
    return (x << 1);
}

static const uint8_t ENCRYPTED_MyIntelGPUClient[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1D,
                                                     0x0A, 0x0F, 0x19, 0x36, 0x33, 0x3F, 0x34, 0x2E};

static char DEC_BUFFER_VCS[11];
static char DEC_BUFFER_VCSClient[17];
static char DEC_BUFFER_GPU[11];
static char DEC_BUFFER_GPUClient[17];
static char DEC_BUFFER_Ring[12];
static char DEC_BUFFER_Framebuffer[19];
static char DEC_BUFFER_IOUserClient[18];

static inline void obfuscate_init(void) {
    DECRYPT_STRING(ENCRYPTED_MyIntelVCS, DEC_BUFFER_VCS, 10);
    DECRYPT_STRING(ENCRYPTED_MyIntelVCSClient, DEC_BUFFER_VCSClient, 16);
    DECRYPT_STRING(ENCRYPTED_MyIntelGPU, DEC_BUFFER_GPU, 10);
    DECRYPT_STRING(ENCRYPTED_MyIntelGPUClient, DEC_BUFFER_GPUClient, 16);
    DECRYPT_STRING(ENCRYPTED_MyIntelRing, DEC_BUFFER_Ring, 11);
    DECRYPT_STRING(ENCRYPTED_MyIntelFramebuffer, DEC_BUFFER_Framebuffer, 18);
    DECRYPT_STRING(ENCRYPTED_IOUserClientClass, DEC_BUFFER_IOUserClient, 17);
}

static const uint8_t ENCRYPTED_MyIntelAccelerator[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1B, 0x39, 0x39, 0x3F, 0x36, 0x3F, 0x28, 0x3B, 0x2E, 0x35, 0x28};
static const uint8_t ENCRYPTED_MyIntelGPUMTLDriver[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1D, 0x0A, 0x0F, 0x17, 0x0E, 0x16, 0x1E, 0x28, 0x33, 0x2C, 0x3F, 0x28};
static const uint8_t ENCRYPTED_MyIntelMedia[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x17, 0x3F, 0x3E, 0x33, 0x3B};
static const uint8_t ENCRYPTED_MyIntelGEMBuffer[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1D, 0x1F, 0x17, 0x18, 0x2F, 0x3C, 0x3C, 0x3F, 0x28};
static const uint8_t ENCRYPTED_MyIntelAccel[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1B, 0x39, 0x39, 0x3F, 0x36};
static const uint8_t ENCRYPTED_MyIntelAGDC[] = {0x17, 0x23, 0x13, 0x34, 0x2E, 0x3F, 0x36, 0x1B, 0x1D, 0x1E, 0x19};
#endif 
