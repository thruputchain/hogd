/* CRC32C (Castagnoli), as used by ramdb's write-ahead log.
 *
 * ramdb_crc32c_extend(crc, data, len) continues a running checksum: starting
 * from 0 and feeding a buffer in any number of pieces yields the standard
 * CRC32C of the whole buffer (the same contract as crc32c::Extend in
 * google/crc32c, which the C++ engine uses).
 *
 * A portable slicing-by-8 implementation is always built.  On x86-64 the
 * SSE4.2 CRC32 instruction is used when the CPU has it, and on AArch64 the
 * ARMv8 CRC extension likewise; both are detected at run time.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CRC32C_POLY_REFLECTED 0x82f63b78u

static uint32_t table[8][256];

static void init_tables(void)
{
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++)
      c = (c & 1) ? (c >> 1) ^ CRC32C_POLY_REFLECTED : c >> 1;
    table[0][i] = c;
  }
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = table[0][i];
    for (int t = 1; t < 8; t++) {
      c = table[0][c & 0xff] ^ (c >> 8);
      table[t][i] = c;
    }
  }
}

static uint32_t extend_portable(uint32_t state, const uint8_t *p, size_t len)
{
  while (len >= 8) {
    uint64_t w;
    memcpy(&w, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    w = __builtin_bswap64(w);
#endif
    w ^= state;
    state = table[7][w & 0xff] ^ table[6][(w >> 8) & 0xff] ^
            table[5][(w >> 16) & 0xff] ^ table[4][(w >> 24) & 0xff] ^
            table[3][(w >> 32) & 0xff] ^ table[2][(w >> 40) & 0xff] ^
            table[1][(w >> 48) & 0xff] ^ table[0][(w >> 56) & 0xff];
    p += 8;
    len -= 8;
  }
  while (len--)
    state = table[0][(state ^ *p++) & 0xff] ^ (state >> 8);
  return state;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define RAMDB_CRC32C_ACCEL 1
#include <nmmintrin.h>

__attribute__((target("sse4.2")))
static uint32_t extend_accel(uint32_t state, const uint8_t *p, size_t len)
{
  uint64_t s = state;
  while (len >= 8) {
    uint64_t w;
    memcpy(&w, p, 8);
    s = _mm_crc32_u64(s, w);
    p += 8;
    len -= 8;
  }
  uint32_t s32 = (uint32_t)s;
  while (len--)
    s32 = _mm_crc32_u8(s32, *p++);
  return s32;
}

static int detect_accel(void)
{
  __builtin_cpu_init();
  return __builtin_cpu_supports("sse4.2");
}

#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__linux__) || defined(__APPLE__))
#define RAMDB_CRC32C_ACCEL 1
#include <arm_acle.h>
#if defined(__linux__)
#include <sys/auxv.h>
#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1 << 7)
#endif
#endif

__attribute__((target("+crc")))
static uint32_t extend_accel(uint32_t state, const uint8_t *p, size_t len)
{
  while (len >= 8) {
    uint64_t w;
    memcpy(&w, p, 8);
    state = __crc32cd(state, w);
    p += 8;
    len -= 8;
  }
  while (len--)
    state = __crc32cb(state, *p++);
  return state;
}

static int detect_accel(void)
{
#if defined(__APPLE__)
  return 1; /* every Apple AArch64 CPU has the CRC extension */
#else
  return (getauxval(AT_HWCAP) & HWCAP_CRC32) != 0;
#endif
}
#endif

static int use_accel;

/* Runs before main(), so the tables are never built concurrently. */
__attribute__((constructor))
static void ramdb_crc32c_init(void)
{
  init_tables();
#ifdef RAMDB_CRC32C_ACCEL
  use_accel = detect_accel();
#else
  use_accel = 0;
#endif
}

uint32_t ramdb_crc32c_extend(uint32_t crc, const uint8_t *data, size_t len)
{
  uint32_t state = crc ^ 0xffffffffu;
#ifdef RAMDB_CRC32C_ACCEL
  if (use_accel)
    return extend_accel(state, data, len) ^ 0xffffffffu;
#endif
  return extend_portable(state, data, len) ^ 0xffffffffu;
}

/* The portable path alone, so tests can check it against the accelerated
 * one on machines that would otherwise never run it. */
uint32_t ramdb_crc32c_extend_portable(uint32_t crc, const uint8_t *data,
                                      size_t len)
{
  return extend_portable(crc ^ 0xffffffffu, data, len) ^ 0xffffffffu;
}
