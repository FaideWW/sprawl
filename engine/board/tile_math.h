#ifndef SPRAWL_BOARD_TILE_MATH_H
#define SPRAWL_BOARD_TILE_MATH_H

#include "bytes.h"
#include "sprawl_types.h"

typedef struct {
    u64 lo;
    i64 hi;
} sprawl_tile;

#define SPRAWL_TILE_MIN ((sprawl_tile){ .lo = 0, .hi = INT64_MIN })
#define SPRAWL_TILE_MAX ((sprawl_tile){ .lo = UINT64_MAX, .hi = INT64_MAX })

// signed 192-bit integer
typedef struct {
    u64 w[3];
} i192;

// compute 2^exp as an f64
static inline f64 f64_exp2(i32 exp) {
    CHECK(exp >= -1022 && exp <= 1023);
    u64 scale_bits = (u64)(1023 + exp) << 52;
    return f64_from_u64(scale_bits);
}

// compute the largest k such that 2^k <= x
static inline i32 f64_floor_log2(f64 x) {
    CHECK(__builtin_isfinite(x) && x >= 0x1p-1022);
    
    u64 bits = u64_from_f64(x);
    i32 exp = (i32)((bits >> 52) & 0x7FF) - 1023;

    return exp;
}

// compute the smallest k such that 2^k >= x
static inline i32 f64_ceil_log2(f64 x) {
    CHECK(__builtin_isfinite(x) && x >= 0x1p-1022);

    u64 bits = u64_from_f64(x);
    u64 exp = ((bits >> 52) & 0x7FF) - 1023;
    u64 mant = bits & ((1ULL << 52) - 1);

    // either use the exponent directly if the float is 1.0 * 2^exp, or promote to 2^(exp+1)
    return (mant == 0) ? (i32)exp : (i32)exp + 1;
}

static inline i192 i192_add(i192 a, i192 b) {
    u64 carry = 0;
    i192 out;
    for (u32 i = 0; i < 3; i++) {
        u64 sum1 = a.w[i] + b.w[i];
        u64 c1 = (sum1 < a.w[i]) ? 1 : 0; // did a + b wrap
        u64 sum2 = sum1 + carry;
        u64 c2 = (sum2 < sum1) ? 1 : 0; // did sum + carry wrap
        out.w[i] = sum2;
        carry = c1 + c2;
    }
    return out;
}

static inline i192 i192_from_i64(i64 x) {
    i192 w;
    u64 sign = x < 0 ? UINT64_MAX : 0;
    w.w[0] = (u64)x;
    w.w[1] = sign;
    w.w[2] = sign;
    return w;
}

// convert v into an i192, writing the fractional component to frac_out
static inline i192 i192_from_f64(f64 v, f64 *frac_out) {
    CHECK(v >= -0x1p191 && v < 0x1p191);
    i192 w = {0};
    *frac_out = 0.0;
    if (__builtin_fabs(v) < 0x1p52) {
        i64 fl = (i64)v;
        if ((f64)fl > v) fl--;
        w = i192_from_i64(fl);
        *frac_out = (f64)(v - (f64)fl);
    } else {
        u64 bits = u64_from_f64(v);
        bool neg = (bits >> 63) != 0;
        u64 exp = ((bits >> 52) & 0x7FF) - 1023;
        u64 mant = (bits & ((1ULL << 52) - 1)) | (1ULL << 52);
        u64 shift = exp - 52;
        u64 word = shift / 64;
        u64 bit = shift % 64;
        if (bit > 11) {
            w.w[word+1] = mant >> (64 - bit);
        }

        w.w[word] = mant << bit;

        if (neg) {
            w.w[0] = ~w.w[0];
            w.w[1] = ~w.w[1];
            w.w[2] = ~w.w[2];
            i192 one = { .w= {1, 0, 0} };
            w = i192_add(w, one);
        }
    }
    return w;
}

// arithmetic right-shift: shift w right by k bits, and sign-extend from the left.
// w * 2^(-k)
static inline i192 i192_ashr(i192 w, u32 k) {
    i192 out = {0};
    if (k == 0) return w;
    u64 word_shift = k / 64;
    u64 bit_shift = k % 64;
    u64 sign_fill = ((i64)w.w[2] < 0) ? UINT64_MAX : 0;

    for (u64 i = 0; i < 3; i++) {
        u64 lo = (i + word_shift < 3) ? w.w[i + word_shift] : sign_fill;
        u64 hi = (i + word_shift + 1 < 3) ? w.w[i + word_shift + 1] : sign_fill;

        if (bit_shift == 0) { 
            out.w[i] = lo; 
        } else {
            out.w[i] = (hi << (64 - bit_shift)) | (lo >> bit_shift);
        }
    }

    return out;
}

// can an i192 be safely demoted to an i128 (the size of sprawl_tile)
static inline bool i192_fits_i128(i192 w) {
    u64 sign_extension = 0;
    if ((i64)w.w[1] < 0) {
        sign_extension = UINT64_MAX;
    }

    return w.w[2] == sign_extension;
}

static inline i192 i192_from_tile(sprawl_tile tile) {
    i192 tile192 = {
        .w = {
            tile.lo,
            (u64)tile.hi,
            (tile.hi < 0) ? ~0ULL : 0,
        },
    };

    return tile192;
}

// compute ((s - floor(s / 2^k) * 2^k) + frac) / 2^k,
// the fractional component of a mapping into 2^(-k) space.
static inline f64 i192_rem_div_2k(i192 s, u32 k, f64 s_frac) {
    // i192 s   - a tile index in L-space (defined by anchor.scale_l)
    // u32 k    - a mapping to G-space (1 G-space cell = 2^k L-space cells)
    // f64 frac - an offset into s (in L-space)
    //
    // 1) Map `s` into G-space. `m = s - floor(s/2^k) * 2^k = s mod 2^k` - a value from [0, 2^k) representing the index of s into its G-cell 
    // 2) Add frac and normalize into G-cell local space: `(m + frac) / 2^k` - a value from [0, 1) inside a G-cell.
    // 
    // m <- s - cell * 2^k ; low k bits of s 
    u64 m[3];
    for (u32 i = 0; i < 3; i++) {
        if (k >= (i + 1) * 64) {
            m[i] = s.w[i];
        } else if (k > i * 64) {
            u32 keep = k - i * 64;
            m[i] = s.w[i] & ((1ULL << keep) - 1ULL); 
        } else {
            m[i] = 0;
        }
    } 

    // convert m into an f64, add frac, and * 2^(-k)
    f64 p2_64 = 0x1p64;
    f64 p2_128 = 0x1p128;

    f64 num = (f64)m[2] * p2_128 + (f64)m[1] * p2_64 + (f64)m[0] + s_frac;

    // build an IEEE-754 f64 of 2^(-k)
    f64 scale = f64_exp2(-(i32)k);
    return num * scale;
}

static inline sprawl_tile tile_from_i192(i192 w) {
    CHECK(i192_fits_i128(w));
    return (sprawl_tile){ 
        .lo = w.w[0],
        .hi = (i64)w.w[1],
    };
}

// converts an f64 into an i128 (sprawl_tile) and its fractional component
static inline sprawl_tile tile_from_f64(f64 s, f64 *frac_out) {
    CHECK(s >= -0x1p127 && s < 0x1p127);
    i192 w = i192_from_f64(s, frac_out);
    return tile_from_i192(w);
}

static inline sprawl_tile tile_from_i64(i64 s) {
    if (s < 0) {
        return (sprawl_tile){ .hi = -1, .lo = (u64)s };
    }
    return (sprawl_tile){ .hi = 0, .lo = (u64)s };
}

static inline int tile_compare(sprawl_tile a, sprawl_tile b) {
    if (a.hi < b.hi) return -1;
    if (a.hi > b.hi) return 1;
    if (a.lo < b.lo) return -1;
    if (a.lo > b.lo) return 1;
    return 0;
}

static inline bool tile_eq(sprawl_tile a, sprawl_tile b) {
    return tile_compare(a, b) == 0;
}

static inline sprawl_tile tile_inc(sprawl_tile t) {
    CHECK(!tile_eq(t, SPRAWL_TILE_MAX));
    t.lo++;
    if (t.lo == 0) t.hi++;
    return t;
}

static inline sprawl_tile tile_dec(sprawl_tile t) {
    CHECK(!tile_eq(t, SPRAWL_TILE_MIN));
    if (t.lo == 0) t.hi--;
    t.lo--;
    return t;
}

static inline f64 f64_from_tile(sprawl_tile t) {
    if (t.hi < 0) {
        u64 mag_lo = ~t.lo + 1;
        u64 mag_hi = ~(u64)t.hi + (mag_lo == 0 ? 1ULL : 0ULL);

        return -((f64)mag_hi * 0x1p64 + (f64)mag_lo);
    }

    return (f64)t.hi * 0x1p64 + (f64)t.lo;
}

#endif // SPRAWL_BOARD_TILE_MATH_H
