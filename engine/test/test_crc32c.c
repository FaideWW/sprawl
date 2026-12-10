#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "bytes.h"
#include "tests.h"
#include "page.h"
#include "rng.h"

static u32 crc32c_bitwise(const u8 *data, size_t size) {
    u32 crc = 0xFFFFFFFF;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];                     
        for (int bit = 0; bit < 8; bit++) { 
            if (crc & 1) crc = (crc >> 1) ^ 0x82F63B78;
            else         crc =  crc >> 1;
        }
    }
    return crc ^ 0xFFFFFFFF;
}

static void test_crc32c_bitwise(u64 *rng) {
    CHECK(crc32c_sw((const u8 *)"123456789", 9) == 0xE3069283);

    u8 buf[600];
    for (size_t size = 0; size < sizeof(buf); size++) {

        for (u32 i = 0; i < size; i++) {
            buf[i] = (u8)rng_next(rng);
        }

        u32 sw = crc32c_sw(buf, size);
        u32 bitwise = crc32c_bitwise(buf, size);

        CHECK(sw == bitwise);
    }
}

#ifdef SPRAWL_CRC_HARDWARE
static void test_crc32c_hw_sw_parity(u64 *rng) {
    CHECK(crc32c_sw((const u8 *)"123456789", 9) == 0xE3069283);
    CHECK(crc32c_hw((const u8 *)"123456789", 9) == 0xE3069283);
    
    u8 buf[600];

    for (size_t size = 0; size < sizeof(buf); size++) {
        memset(buf, 0, sizeof(buf));

        for (u32 i = 0; i < size; i++) {
            buf[i] = (u8)rng_next(rng);
        }

        u32 hw = crc32c_hw(buf, size);
        u32 sw = crc32c_sw(buf, size);

        CHECK(hw == sw);
    }
}
#endif 

void test_crc32c(u64 seed) {
    TIMED(test_crc32c_bitwise(&seed));
#ifdef SPRAWL_CRC_HARDWARE
    TIMED(test_crc32c_hw_sw_parity(&seed));
#endif
}
