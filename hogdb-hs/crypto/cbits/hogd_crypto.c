/* See hogd_crypto.h. */

#include "hogd_crypto.h"

#include <string.h>

#include "blake3.h"

void
hogd_blake3_xof(const uint8_t *in, size_t len, uint8_t *out, size_t out_len)
{
  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  blake3_hasher_update(&hasher, in, len);
  blake3_hasher_finalize(&hasher, out, out_len);
}

size_t
hogd_blake3_hasher_size(void)
{
  return sizeof(blake3_hasher);
}

size_t
hogd_blake3_hasher_align(void)
{
  return _Alignof(blake3_hasher);
}

void
hogd_blake3_init(void *hasher)
{
  blake3_hasher_init((blake3_hasher *)hasher);
}

void
hogd_blake3_update(void *hasher, const uint8_t *in, size_t len)
{
  blake3_hasher_update((blake3_hasher *)hasher, in, len);
}

void
hogd_blake3_finalize(const void *hasher, uint8_t *out, size_t out_len)
{
  blake3_hasher_finalize((const blake3_hasher *)hasher, out, out_len);
}

/* Lanes are little-endian in memory whatever the host is, and are loaded and
 * stored through memcpy so the state may sit at any address.  On a
 * little-endian host the swaps vanish and compilers turn fold() into
 * unaligned vector adds. */
static inline uint16_t
lane_from_le(uint16_t v)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  return (uint16_t)((v << 8) | (v >> 8));
#else
  return v;
#endif
}

static void
fold(uint8_t *restrict state, const uint8_t *restrict lanes, int negate)
{
  if (negate) {
    for (size_t i = 0; i < HOGD_LTHASH16_COMPONENTS; ++i) {
      uint16_t s, l;
      memcpy(&s, state + 2 * i, 2);
      memcpy(&l, lanes + 2 * i, 2);
      s = lane_from_le((uint16_t)(lane_from_le(s) - lane_from_le(l)));
      memcpy(state + 2 * i, &s, 2);
    }
  }
  else {
    for (size_t i = 0; i < HOGD_LTHASH16_COMPONENTS; ++i) {
      uint16_t s, l;
      memcpy(&s, state + 2 * i, 2);
      memcpy(&l, lanes + 2 * i, 2);
      s = lane_from_le((uint16_t)(lane_from_le(s) + lane_from_le(l)));
      memcpy(state + 2 * i, &s, 2);
    }
  }
}

static void
finish(uint8_t *state, const blake3_hasher *hasher, int negate)
{
  _Alignas(64) uint8_t lanes[HOGD_LTHASH16_BYTES];
  blake3_hasher_finalize(hasher, lanes, sizeof(lanes));
  fold(state, lanes, negate);
}

void
hogd_lthash16_apply(uint8_t *state, const uint8_t *element, size_t len,
                    int negate)
{
  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  blake3_hasher_update(&hasher, element, len);
  finish(state, &hasher, negate);
}

void
hogd_lthash16_apply_item(uint8_t *state, const uint8_t *key, size_t key_len,
                         uint8_t type, const uint8_t *value, size_t value_len,
                         int negate)
{
  /* The key length frames the key/value boundary, as a fixed-width
   * little-endian uint64 (hogd/crypto/lthash16.h, apply_pieces). */
  uint8_t frame[8];
  uint64_t n = (uint64_t)key_len;
  for (int i = 0; i < 8; ++i)
    frame[i] = (uint8_t)(n >> (8 * i));

  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  blake3_hasher_update(&hasher, frame, sizeof(frame));
  blake3_hasher_update(&hasher, key, key_len);
  blake3_hasher_update(&hasher, &type, 1);
  blake3_hasher_update(&hasher, value, value_len);
  finish(state, &hasher, negate);
}

void
hogd_lthash16_combine(uint8_t *dst, const uint8_t *src, int negate)
{
  /* fold() promises the compiler its buffers do not overlap. */
  if (dst == src) {
    uint8_t copy[HOGD_LTHASH16_BYTES];
    memcpy(copy, src, sizeof(copy));
    fold(dst, copy, negate);
    return;
  }
  fold(dst, src, negate);
}
