#ifndef SPRAWL_BYTES_H_
#define SPRAWL_BYTES_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "sprawl_types.h"

// typecast helpers
static inline u32 u32_from_f32(const f32 v) {
    u32 u;
    memcpy(&u, &v, sizeof(u32));
    return u;
}

static inline f32 f32_from_u32(const u32 v) {
    f32 f;
    memcpy(&f, &v, sizeof(f32));
    return f;
}

static inline u64 u64_from_f64(const f64 v) {
    u64 u;
    memcpy(&u, &v, sizeof(u64));
    return u;
}

static inline f64 f64_from_u64(const u64 v) {
    f64 f;
    memcpy(&f, &v, sizeof(f64));
    return f;
}


// Little-endian
//
static inline u64 get_u64le(const u8 *b) {
    return ((u64)(*(b + 7)) << 56 | 
            (u64)(*(b + 6)) << 48 | 
            (u64)(*(b + 5)) << 40 | 
            (u64)(*(b + 4)) << 32 | 
            (u64)(*(b + 3)) << 24 | 
            (u64)(*(b + 2)) << 16 | 
            (u64)(*(b + 1)) <<  8 | 
            (u64)(*b)
);
}

static inline void put_u64le(u8 *b, u64 v) {
    b[0] = (u8) v;
    b[1] = (u8) (v >> 8);
    b[2] = (u8) (v >> 16);
    b[3] = (u8) (v >> 24);
    b[4] = (u8) (v >> 32);
    b[5] = (u8) (v >> 40);
    b[6] = (u8) (v >> 48);
    b[7] = (u8) (v >> 56);
} 

static inline u32 get_u32le(const u8 *b) {
    return ((u32)(*(b + 3)) << 24 | 
            (u32)(*(b + 2)) << 16 | 
            (u32)(*(b + 1)) <<  8 | 
            (u32)(*b));
}

static inline void put_u32le(u8 *b, u32 v) {
    b[0] = (u8) v;
    b[1] = (u8) (v >> 8);
    b[2] = (u8) (v >> 16);
    b[3] = (u8) (v >> 24);
} 

static inline u16 get_u16le(const u8 *b) {
    return (u16)(b[1] << 8 | b[0]);
}

static inline void put_u16le(u8 *b, u16 v) {
    b[0] = (u8) v;
    b[1] = (u8) (v >> 8);
} 

static inline f32 get_f32le(const u8 *b) {
    return f32_from_u32(get_u32le(b));
}

static inline void put_f32le(u8 *b, f32 v) {
    put_u32le(b, u32_from_f32(v));
}

// Big-endian
static inline u64 get_u64be(const u8 *b) {
    return ((u64)(*b) << 56 | 
            (u64)(*(b + 1)) << 48 | 
            (u64)(*(b + 2)) << 40 | 
            (u64)(*(b + 3)) << 32 | 
            (u64)(*(b + 4)) << 24 | 
            (u64)(*(b + 5)) << 16 | 
            (u64)(*(b + 6)) <<  8 | 
            (u64)(*(b + 7))
);
}

static inline void put_u64be(u8 *b, u64 v) {
    b[0] = (u8) (v >> 56);
    b[1] = (u8) (v >> 48);
    b[2] = (u8) (v >> 40);
    b[3] = (u8) (v >> 32);
    b[4] = (u8) (v >> 24);
    b[5] = (u8) (v >> 16);
    b[6] = (u8) (v >> 8);
    b[7] = (u8) v;
} 

static inline u32 get_u32be(const u8 *b) {
    return ((u32)(*b) << 24 | 
            (u32)(*(b + 1)) << 16 | 
            (u32)(*(b + 2)) <<  8 | 
            (u32)(*(b + 3)));
}

static inline void put_u32be(u8 *b, u32 v) {
    b[0] = (u8) (v >> 24);
    b[1] = (u8) (v >> 16);
    b[2] = (u8) (v >> 8);
    b[3] = (u8) v;
}

static inline u16 get_u16be(const u8 *b) {
    return (u16)(b[0] << 8 | b[1]);
}

static inline void put_u16be(u8 *b, u16 v) {
    b[0] = (u8) (v >> 8);
    b[1] = (u8) v;
}

#endif
