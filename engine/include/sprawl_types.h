#ifndef SPRAWL_TYPES_H_
#define SPRAWL_TYPES_H_

#include <float.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

_Noreturn void sprawl_panic(const char *file, int line, const char *cond);
#define CHECK(cond) do { if (!(cond)) { sprawl_panic(__FILE__, __LINE__, #cond); } } while (0)

#define POW2_1(x) ((x) | ((x) >> 1))
#define POW2_2(x) (POW2_1(x) | (POW2_1(x) >> 2))
#define POW2_4(x) (POW2_2(x) | (POW2_2(x) >> 4))
#define POW2_8(x) (POW2_4(x) | (POW2_4(x) >> 8))
#define POW2_16(x) (POW2_8(x) | (POW2_8(x) >> 16))

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

typedef int8_t  i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

typedef float   f32;
typedef double  f64;

typedef ptrdiff_t isize;
typedef size_t    usize;

_Static_assert(sizeof(bool) == 1, "bool must be 1 byte");
_Static_assert(sizeof(f32) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128, "float is not a binary32");
_Static_assert(sizeof(f64) == 8 && FLT_RADIX == 2 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024, "double is not a binary64");

typedef struct {
    f32 x, y, p;
} sprawl_point;

typedef struct {
    u64 hlc;
    u64 writer;
} sprawl_ts;

typedef struct {
    u64 writer;
    u32 seq;
} sprawl_dot;

static inline bool is_power_of_two(u32 x) {
    return (x != 0) && ((x & (x - 1)) == 0);
}

#endif 
