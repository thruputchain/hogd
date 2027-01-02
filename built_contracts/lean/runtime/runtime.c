// The parts of Lean's runtime lean.h doesn't inline, and Thruput/Guest.lean's
// externs. Nothing is freed, since memory lasts one call.
#include <lean/lean.h>

enum Syscall {
  kSHA256 = 0,
  kGetMsgSender = 1,
  kGetCalldataLen = 2,
  kGetCalldata = 3,
  kReturn = 6,
  kExit = 8,
  kNonnegativeIntGet = 16,
  kNonnegativeIntSetAdd = 17,
  kSetStorageFlags = 36,
};

enum { kStorageKeyNotExist = 8, kExclusiveLock = 1 };
#define OMITTED UINT32_MAX

// The syscall API version the artifact declares; the lowerer reads it.
__attribute__((section("thruputsyscallapiv0"),
               used)) static const uint32_t syscall_api[2] = {1, 0};

static uint32_t
ecall(uint32_t number, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
      uint32_t e)
{
  register uint32_t a0 __asm__("a0") = number;
  register uint32_t a1 __asm__("a1") = a;
  register uint32_t a2 __asm__("a2") = b;
  register uint32_t a3 __asm__("a3") = c;
  register uint32_t a4 __asm__("a4") = d;
  register uint32_t a5 __asm__("a5") = e;
  register uint32_t a6 __asm__("a6") = 0;
  register uint32_t a7 __asm__("a7") = 0;
  __asm__ volatile("ecall"
                   : "+r"(a0)
                   : "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a6),
                     "r"(a7)
                   : "memory");
  return a0;
}

#define ADDR(p) ((uint32_t)(uintptr_t)(p))

static LEAN_NORETURN void
fault(void)
{
  ecall(kExit, 0, 0, 0, 0, 0);
  __builtin_trap();
}

static LEAN_NORETURN void
finish_return(const uint8_t *data, uint32_t len)
{
  ecall(kReturn, ADDR(data), len, 0, 0, 0);
  __builtin_trap();
}

static LEAN_NORETURN void
finish_revert(void)
{
  ecall(kReturn, 0, 0, 1, 0, 0);
  __builtin_trap();
}

static void
check(uint32_t error)
{
  if (error != 0) {
    fault();
  }
}

// --- C library ---

extern char __heap_base[], __heap_end[];

void *
malloc(size_t size)
{
  // lean.h puts a size word before each object; this 8-aligns what follows it.
  static char *next = __heap_base + sizeof(size_t);
  size = (size + 7) & ~(size_t)7;
  if (size > (size_t)(__heap_end - next)) {
    fault();
  }
  void *block = next;
  next += size;
  return block;
}

void
free(void *block)
{}

void *
memcpy(void *restrict to, const void *restrict from, size_t len)
{
  for (size_t i = 0; i < len; ++i) {
    ((uint8_t *)to)[i] = ((const uint8_t *)from)[i];
  }
  return to;
}

void *
memset(void *to, int byte, size_t len)
{
  for (size_t i = 0; i < len; ++i) {
    ((uint8_t *)to)[i] = byte;
  }
  return to;
}

// --- Lean ---

lean_object *l_ByteArray_empty;

lean_object *
initialize_Init(uint8_t builtin, lean_object *world)
{
  l_ByteArray_empty = lean_alloc_sarray(1, 0, 0);
  lean_mark_persistent(l_ByteArray_empty);
  return lean_io_result_mk_ok(lean_box(0));
}

lean_object *
lean_alloc_object(size_t size)
{
  return lean_alloc_small_object(size);
}

void
lean_free_object(lean_object *object)
{}

void
lean_inc_heartbeat(void)
{}

void
lean_dec_ref_cold(lean_object *object)
{}

void
lean_mark_persistent(lean_object *object)
{
  if (!lean_is_scalar(object)) {
    object->m_rc = 0; // never exclusive, so never updated in place
  }
}

void
lean_internal_panic_out_of_memory(void)
{
  fault();
}

// Reference counts are atomic only for objects shared between threads.
int atomic_sub(volatile void *object, int value,
               int order) __asm__("__atomic_fetch_sub_4");

int
atomic_sub(volatile void *object, int value, int order)
{
  fault();
}

static lean_object *
bytes(const uint8_t *data, size_t len, size_t capacity)
{
  lean_object *array = lean_alloc_sarray(1, len, capacity);
  memcpy(lean_sarray_cptr(array), data, len);
  return array;
}

lean_object *
lean_byte_array_push(lean_object *array, uint8_t byte)
{
  size_t len = lean_sarray_size(array);
  if (!lean_is_exclusive(array) || len == lean_sarray_capacity(array)) {
    array = bytes(lean_sarray_cptr(array), len, 2 * len + 16);
  }
  lean_sarray_cptr(array)[len] = byte;
  lean_sarray_set_size(array, len + 1);
  return array;
}

// ByteArray.extract, with `start` and `stop` clamped to the array.
lean_object *
l_ByteArray_extract(lean_object *array, lean_object *start, lean_object *stop)
{
  size_t len = lean_sarray_size(array);
  size_t to = lean_unbox(stop) < len ? lean_unbox(stop) : len;
  size_t from = lean_unbox(start) < to ? lean_unbox(start) : to;
  return bytes(lean_sarray_cptr(array) + from, to - from, to - from);
}

// A Nat of 2^31 or more would need a bignum library, so making one faults.
#define NO_BIG_NAT(result, name)                                               \
  result name(lean_object *a, lean_object *b)                                  \
  {                                                                            \
    fault();                                                                   \
  }
NO_BIG_NAT(lean_object *, lean_nat_big_add)
NO_BIG_NAT(lean_object *, lean_nat_big_sub)
NO_BIG_NAT(bool, lean_nat_big_eq)
NO_BIG_NAT(bool, lean_nat_big_le)

lean_object *
lean_big_usize_to_nat(size_t value)
{
  fault();
}

// --- Thruput.Guest ---

typedef struct {
  uint64_t low;
  uint64_t high;
} Int128;

static Int128
add(Int128 a, Int128 b)
{
  uint64_t low = a.low + b.low;
  return (Int128){low, a.high + b.high + (low < a.low)};
}

static Int128
negate(uint64_t value)
{
  return (Int128){-value, value == 0 ? 0 : UINT64_MAX};
}

typedef struct {
  uint8_t bytes[32];
} Hash;

static Hash
storage_key(uint8_t tag, lean_object *owner)
{
  uint8_t preimage[1 + sizeof(Hash)];
  size_t len = lean_sarray_size(owner);
  if (len > sizeof(Hash)) {
    fault();
  }
  preimage[0] = tag;
  memcpy(preimage + 1, lean_sarray_cptr(owner), len);
  Hash key;
  check(ecall(kSHA256, ADDR(preimage), 1 + len, ADDR(&key), 0, 0));
  return key;
}

typedef struct {
  Int128 set;
  Int128 add;
  bool has_set;
} Pending;

static uint32_t
get_pending(const Hash *key, Pending *out)
{
  *out = (Pending){0};
  return ecall(kNonnegativeIntGet, ADDR(key), 0, ADDR(&out->set),
               ADDR(&out->has_set), ADDR(&out->add));
}

static uint32_t
get_with_committed(const Hash *key, Pending *out)
{
  *out = (Pending){0};
  return ecall(kNonnegativeIntGet, ADDR(key), 1, ADDR(&out->set),
               ADDR(&out->has_set), ADDR(&out->add));
}

static void
add_to(uint8_t tag, lean_object *owner, Int128 delta)
{
  Hash key = storage_key(tag, owner);
  Pending pending;
  check(get_pending(&key, &pending));
  Int128 sum = add(pending.add, delta);
  check(ecall(kNonnegativeIntSetAdd, ADDR(&key),
              pending.has_set ? ADDR(&pending.set) : OMITTED, ADDR(&sum), 0,
              0));
}

lean_object *
guest_read(uint8_t tag, lean_object *owner, lean_object *world)
{
  Hash key = storage_key(tag, owner);
  Pending pending;
  uint32_t error = get_with_committed(&key, &pending);
  // A slot never written leaves `pending` zero.
  if (error != kStorageKeyNotExist) {
    check(error);
  }
  Int128 value = pending.has_set ? add(pending.set, pending.add) : pending.add;
  if (value.high != 0) {
    fault();
  }
  return lean_io_result_mk_ok(lean_box_uint64(value.low));
}

lean_object *
guest_claim(uint8_t tag, lean_object *owner, uint64_t value, lean_object *world)
{
  Hash key = storage_key(tag, owner);
  Pending pending;
  uint32_t error = get_with_committed(&key, &pending);
  if (error == 0) {
    finish_revert();
  }
  if (error != kStorageKeyNotExist) {
    fault();
  }
  Int128 set = {value, 0};
  Int128 zero = {0, 0};
  check(
      ecall(kNonnegativeIntSetAdd, ADDR(&key), ADDR(&set), ADDR(&zero), 0, 0));
  check(ecall(kSetStorageFlags, ADDR(&key), kExclusiveLock, 0, 0, 0));
  return lean_io_result_mk_ok(lean_box(0));
}

lean_object *
guest_credit(uint8_t tag, lean_object *owner, uint64_t amount,
             lean_object *world)
{
  add_to(tag, owner, (Int128){amount, 0});
  return lean_io_result_mk_ok(lean_box(0));
}

lean_object *
guest_debit(uint8_t tag, lean_object *owner, uint64_t amount,
            lean_object *world)
{
  add_to(tag, owner, negate(amount));
  return lean_io_result_mk_ok(lean_box(0));
}

lean_object *
guest_sender(lean_object *world)
{
  Hash sender;
  check(ecall(kGetMsgSender, ADDR(&sender), 0, 0, 0, 0));
  return lean_io_result_mk_ok(bytes(sender.bytes, sizeof(Hash), sizeof(Hash)));
}

lean_object *
guest_calldata(lean_object *world)
{
  uint32_t len, tokens;
  check(ecall(kGetCalldataLen, ADDR(&len), ADDR(&tokens), 0, 0, 0));
  if (tokens != 0) {
    fault(); // no method takes auth tokens
  }
  lean_object *data = lean_alloc_sarray(1, len, len);
  check(ecall(kGetCalldata, ADDR(lean_sarray_cptr(data)), len, ADDR(&len),
              ADDR(&tokens), 0));
  return lean_io_result_mk_ok(data);
}

lean_object *
guest_return(lean_object *data, lean_object *world)
{
  finish_return(lean_sarray_cptr(data), lean_sarray_size(data));
}

lean_object *
guest_revert(lean_object *world)
{
  finish_revert();
}

lean_object *
guest_fault(lean_object *world)
{
  fault();
}

// --- Entry ---

lean_object *initialize_Token_Entry(uint8_t builtin, lean_object *world);
lean_object *contract_main(uint64_t method, lean_object *world);

__attribute__((used)) static void
start(uint64_t method)
{
  initialize_Token_Entry(1, lean_io_mk_world());
  contract_main(method, lean_io_mk_world());
  fault();
}

__attribute__((naked, section(".text._start"))) void
_start(void)
{
  __asm__("lui sp, %hi(__stack_top)\n"
          "addi sp, sp, %lo(__stack_top)\n"
          "tail start");
}
