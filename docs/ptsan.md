# PointerTagSanitizer builds

[PointerTagSanitizer](https://github.com/Aarno-Labs/PointerTagSanitizer)
(PTSan) is Aarno Labs' memory-safety sanitizer. It stores an object ID in the
upper bits of every pointer and checks each access against the bounds of the
object the pointer was derived from. Unlike AddressSanitizer, it reports an
access that leaves its own object and lands inside another live one. It also
reports use after free, double free, and invalid free. The
[paper](https://arxiv.org/abs/2607.19246) describes the design.

PTSan is not part of LLVM. It is a fork of LLVM, so a PTSan build of hogd
needs that fork's clang, lld, runtime, and libc++. The `HOGD_PTSAN` CMake
option adapts hogd to it. Only Linux on x86-64 has been tried.

## Building and running

Build the toolchain once. This clones PTSan 0.5.1 (LLVM 23.1.5) and builds
clang, unmodified. It takes about half an hour on 4 cores and 4.5 GB of disk:

```sh
./scripts/ptsan/build-toolchain.sh
```

The source and build go to `~/.cache/hogd-ptsan`; `scripts/ptsan/env.sh` lists
the variables that move them. Then build hogd, or some of its targets, in
`build/ptsan`, and run tests as usual:

```sh
./scripts/ptsan/build.sh                      # everything
./scripts/ptsan/build.sh base_test hog-devnode
ctest --test-dir build/ptsan --output-on-failure
```

`build.sh` takes the options of `scripts/build.sh`. Compiling with PTSan takes
about 2.5 times as long as without, and the pass is slower still on large
coroutine code: `hog_devnode_node.cc` takes 12 minutes and 5 GB of memory.
The large test files need about 3.5 GB each, with or without PTSan, so choose
`-j` to fit. Building everything is about 11 hours of compile time, a little
under four hours with `-j3`, and 7 GB of disk.

A PTSan binary reports a bad access and exits with status 1:

```text
Found bad POINT access: #0. Function ID: 0x9133dff3fcddeffe, Ptr ID: 0x4a37
		Base: 0x559f062ee2d0, Bound: 0x559f062ee2e0 (Alloc size  0x10)
		Min:  0x559f062ee2e0, Max:   0x559f062ee2e1 (Access size 0x1),
		Min-Base = 16, Span-Size = 15
```

`Base` and `Bound` delimit the object the pointer belongs to, `Min` and `Max`
the access. An `Alloc size` of 0 means the object was already freed. The
report names the function only by a hash and has no stack trace, so rerun the
program under `scripts/ptsan/backtrace.sh`, which stops in gdb at the report:

```sh
./scripts/ptsan/backtrace.sh build/ptsan/hogd/base/base_test --gtest_filter='Rc.*'
```

The same script shows where a `SIGSEGV` comes from. Under PTSan that is
usually not a wild pointer in hogd but a valid, tagged pointer that reached
code PTSan did not instrument; see the next section.

## What `HOGD_PTSAN` changes

`cmake/ptsan.cmake` holds the build changes, each with its reason. In short:

- Everything is compiled and linked with `--config=ptsan-glibc.cfg`, which the
  toolchain build generates. It turns on `-fsanitize=ptsan`, selects the PTSan
  libc++, and links the system's glibc behind PTSan's wrapper functions.
- Debug builds use `-O1`, because PTSan does not support `-O0`.
- Interprocedural optimization is off. For clang that is ThinLTO, which PTSan
  does not support.
- BLAKE3 uses its C intrinsics backend and ML-DSA its portable C code rather
  than assembly. RocksDB is built without jemalloc, liburing, and compression.
  The indexer therefore stores its database uncompressed. A PTSan binary has
  not been tried on a database that a regular build wrote; RocksDB without LZ4
  should refuse it.

Code that the PTSan compiler did not build cannot be handed a tagged pointer,
and memory it allocates must not come back tagged. hogd calls three such
bodies of code, each through shims in `hogd/ptsan`; `shim.h` there explains
the mechanism.

| Uninstrumented code | Shims | Covers |
|---|---|---|
| Rust crypto crate | `rust_shims.cc` | every exported function |
| System libcrypto | `openssl_shims.cc` | the functions hogd calls |
| glibc functions PTSan does not wrap | `libc_shims.cc` | the ones a hogd binary calls with a pointer |

A call into uninstrumented code that has no shim still links. At run time it
faults inside the library, or, for a system call, fails with `EFAULT`. When
hogd starts calling a new libcrypto function, or a libc function PTSan does
not know, add a shim. `libc_shims.cc` says how to list the libc candidates.

## Limits

With 16-bit IDs PTSan tracks at most 65,535 live objects. Beyond that, new
objects share one fallback ID and are not checked. An idle `hog-devnode` that
has run a handful of transactions holds about 23,000; a node under load has
not been measured.

PTSan's 32-bit IDs lift that limit, but an object of 2 GiB or more stops the
program (`PTSan ID32 cannot represent objects of 2 GiB or larger`), and
`hog-devnode` maps its ramdb arena, 15 GiB by default, as one object. Of a
build with `-DHOGD_PTSAN_CONFIG=ptsan-glibc-id32.cfg`, only `base_test`,
`crypto_test` and `ramdb_test` have been tried; they pass.

`hogd::TaggedPointer` keeps its tag in the pointer bits PTSan uses, so the two
cannot be combined. Nothing but the class's own test uses it, and that test
is skipped under PTSan.

The test FFI library (`ENABLE_TEST_FFI`) and the benchmarks have not been
built with PTSan.

## PTSan 0.5.1 defects

hogd runs into these with the system's glibc, and works around each in the
tree. PTSan 0.5 deprecates that configuration, so they are not expected to be
fixed there; the instrumented glibc of the next section has none but the last.

- A `thread_local` object with a destructor crashes at first use, because
  glibc's `__cxa_thread_atexit_impl` gets tagged memory from PTSan's
  allocator. `fdopendir` fails the same way, and with it
  `std::filesystem::remove_all`. (`libc_shims.cc`)
- `fchmodat`, `symlink`, `faccessat`, `fread_unlocked`, `madvise`, `msync`,
  `posix_madvise`, `sched_setscheduler`, `wcscasecmp`, and `CPU_COUNT` reach
  glibc with their pointers still tagged. So `std::filesystem::permissions`
  and `create_symlink` fail with `EFAULT`, RocksDB cannot read its files, and
  GoogleTest crashes when it compares wide strings. (`libc_shims.cc`)
- Memory from `aligned_alloc` has no object ID, and PTSan checks no access to
  it. The C++ runtime implements over-aligned `operator new` with it, so that
  covers every heap object of an `alignas(64)` type. `libc_shims.cc` replaces
  those operators with ones that allocate through `posix_memalign`. Memory
  from a direct `aligned_alloc` call stays unchecked: the runtime allocates
  exceptions that way too, and the system unwinder has to be able to read
  them.
- A ThinLTO compile of a coroutine stops in the PTSan pass with `Unhandled
  pointer-manipulating intrinsic`, which is why interprocedural optimization
  is off. This one does not depend on the C library.

## The instrumented glibc

PTSan can also compile glibc itself. A program then links that glibc instead
of the system's: libc takes PTSan's pointers as they are, with no wrappers in
between, and accesses inside libc are checked as well. PTSan 0.5 recommends
this configuration and deprecates the other. The libc defects above do not
occur in it, but PTSan 0.5.1 has other defects there, listed below, so
`build/ptsan` still uses the system's glibc.

A hogd build against the instrumented glibc takes three steps on top of the
toolchain build, the first two only once:

```sh
# glibc 2.43, compiled with PTSan. Needs gcc, GNU make, gawk and bison.
HOGD_PTSAN_GLIBC_SRC=~/src/glibc-2.43 ./scripts/ptsan/build-toolchain.sh
# OpenSSL 3, compiled with PTSan against that glibc.
./scripts/ptsan/build-openssl.sh ~/src/openssl-3.0.13
# hogd, in a build directory of its own.
./scripts/ptsan/build.sh -d build/ptsan-glibc \
  -x -DHOGD_PTSAN_CONFIG=ptsan-glibc-nonstrict-shared.cfg \
  -x -DOPENSSL_ROOT_DIR="$HOME/.cache/hogd-ptsan/openssl-nonstrict-shared"
```

Both arguments are unpacked release tarballs. The glibc build adds 20 minutes
and 1.6 GB to the toolchain, the OpenSSL build two minutes.

Such a build differs from the default one as follows:

- `libc_shims.cc` and `openssl_shims.cc` are not built. glibc needs no shims,
  and OpenSSL is instrumented like hogd's own code: PTSan reports, for
  example, a digest buffer that is too small for `SHA256_Final`. The system's
  libcrypto cannot be used here, because this glibc hands its callers pointers
  in PTSan's encoding, the address of `errno` among them.
- The Rust crypto crate is still uninstrumented and stays behind
  `rust_shims.cc`. That is why the configuration is a `nonstrict` one: a
  strict glibc rejects the plain pointers the crate passes to it. PTSan does
  not support uninstrumented code on top of this glibc. It works for the crate
  because the crate asks little of libc: memory, and random numbers.
- GoogleTest forks the child of a death test instead of calling `clone()`.

These are the PTSan 0.5.1 defects hogd has met in this configuration:

- `dlsym()` faults in the dynamic loader. The Rust crate looks up
  `getrandom()` with it. (`hogd/ptsan/instrumented_libc_shims.cc`)
- `clone()` faults when the caller supplies the child's stack, which is how
  GoogleTest starts the child of a death test. (`cmake/ptsan.cmake`)
- A lookup for which glibc has to load a name-service module faults, because
  glibc loads the module with `dlopen()`. `getaddrinfo()` with a service name
  does that where `nsswitch.conf` lists `db` for services; with a port number
  it works. One of x23's 69 tests, `event_edges`, fails for this reason.
- A link line that names `-lc` fails with a duplicate `__scalbn`, because
  PTSan's `libc.so` is a linker script that lists an object file. The Rust
  crate's link interface names `-lc`. (`hogd/ptsan/CMakeLists.txt`)
- The glibc build fails on a host that has the libselinux development
  package. (`scripts/ptsan/build-toolchain.sh`)
- A strict glibc (tried with 32-bit IDs) reports valid accesses of its own,
  in `getaddrinfo()` with a host name, `dladdr()`, and `backtrace_symbols()`.

The configuration above has 16-bit IDs because the 2 GiB object limit of
32-bit IDs, described under Limits, holds with this glibc as well. The 32-bit
mode is `id32-nonstrict-shared`.

What has been run this way is less than the default build's full test suite:
64 test programs, with `nonstrict-shared`. They are all of x23's, hogd's
base, container, crypto, ramdb, event, auth, metrics, HTTP, indexer and load
generator tests, and the devnode tests. 1,581 tests pass and two fail: x23's
`event_edges`, as described above, and the devnode test that needs IPv6,
which the machine they ran on does not have. `hog-devnode` itself starts,
commits its first block, and shuts down cleanly. With `id32-nonstrict-shared`,
61 of these programs were built, all but the indexer and devnode tests. There
1,312 tests pass, and `event_edges` fails.
