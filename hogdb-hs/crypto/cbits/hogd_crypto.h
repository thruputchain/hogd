/* C side of hogd-crypto: thin entry points over BLAKE3 for the Haskell FFI.
 *
 * Every function takes plain byte pointers and is safe to call from several
 * threads at once as long as no two calls write the same buffer. */

#ifndef HOGD_CRYPTO_H
#define HOGD_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* An LtHash16 state: 1024 little-endian uint16 lanes. */
#define HOGD_LTHASH16_COMPONENTS 1024
#define HOGD_LTHASH16_BYTES (HOGD_LTHASH16_COMPONENTS * 2)

/* BLAKE3 of [in, in+len), extended to out_len bytes of output. */
void hogd_blake3_xof(const uint8_t *in, size_t len, uint8_t *out,
                     size_t out_len);

/* Streaming BLAKE3 over caller-allocated storage of hogd_blake3_hasher_size()
 * bytes, aligned to hogd_blake3_hasher_align(). */
size_t hogd_blake3_hasher_size(void);
size_t hogd_blake3_hasher_align(void);
void hogd_blake3_init(void *hasher);
void hogd_blake3_update(void *hasher, const uint8_t *in, size_t len);
void hogd_blake3_finalize(const void *hasher, uint8_t *out, size_t out_len);

/* state +/-= expand(element): hashes the element with BLAKE3, extends the
 * output to HOGD_LTHASH16_BYTES and adds (negate == 0) or subtracts it lane
 * by lane, modulo 2^16.  state need not be aligned. */
void hogd_lthash16_apply(uint8_t *state, const uint8_t *element, size_t len,
                         int negate);

/* The same for the element le64(key_len) || key || type || value, without
 * building it. */
void hogd_lthash16_apply_item(uint8_t *state, const uint8_t *key,
                              size_t key_len, uint8_t type,
                              const uint8_t *value, size_t value_len,
                              int negate);

/* dst +/-= src, lane by lane. */
void hogd_lthash16_combine(uint8_t *dst, const uint8_t *src, int negate);

#endif /* HOGD_CRYPTO_H */
