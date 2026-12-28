// Auth server throughput benchmarks.
//
// Every benchmark verifies single-signature transactions (Ed25519, or
// ML-DSA-65 with --auth_bench_scheme=mldsa65) against a mock DB, so the
// numbers cover the auth server alone: cache lookups, DB fetches on a miss,
// and signature checks. The sweep is set by the --auth_bench_* flags below;
// the --benchmark_* flags work as usual.
//
//   --auth_bench_batch_sizes=64,512,4096   transactions per verify call
//   --auth_bench_parallelism=1,2,0         max_parallelism of in-process
//                                          verify calls (0 = all cores, as
//                                          the AuthMempool1 handler uses)
//   --auth_bench_in_flight=1,4,16          concurrent AuthMempool1 calls on
//                                          one connection
//   --auth_bench_txs_per_account=1,4       transactions sharing an account in
//                                          a cold-cache batch (1..4)
//   --auth_bench_cache_buckets=65536       AuthDataCache buckets (16 entries
//                                          each) for the warm benchmarks
//   --auth_bench_saturated_batch_sizes=64,512
//                                          transactions per call in the
//                                          saturated benchmarks
//   --auth_bench_saturated_in_flight=1024  concurrent AuthMempool1 calls in
//                                          the saturated benchmarks
//   --auth_bench_saturated_connections=1   connections those calls share
//   --auth_bench_scheme=ed25519            the corpus's signature scheme:
//                                          ed25519 or mldsa65
//
// verify_warm and verify_saturated also report this process's CPU cost;
// verify_saturated runs its client in a child process to keep it out.
//
// scripts/ci/auth_bench.sh runs the CI sweep.

#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <ratio>
#include <span>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef __linux__
#include <sched.h>
#endif

#include "address_auth.hh"
#include "auth_claim.hh"
#include "auth_rpc.hh"
#include "hogd/auth_claim/signature_preimage.h"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/mldsa_signer.h"
#include "hogd/hog_auth/auth_server.h"
#include "hogd/hog_auth/dbauth_client.h"
#include "hogd/hog_auth/mock_dbauth_rpc.h"
#include "hogd/init.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/progname.h"
#include "x23/sockio.h"
#include "x23/x23.h"

// For posix_spawn: the load client inherits this process's environment.
extern char **environ; // NOLINT(readability-redundant-declaration)

namespace hogd {

namespace {

constexpr size_t kAccounts = 16384;
// Distinct transactions (by nonce) signed for each account.
constexpr size_t kTxsPerAccount = 4;
constexpr size_t kCalldataBytes = 64;
// The mock DB and every auth server sit at this height.
constexpr BlockHeight kHeight = 1;
// Non-zero, so a preimage that dropped the network hash would fail to verify.
constexpr NetworkHash kNetworkHash{0x5a};
// Cold-cache servers are rebuilt every iteration; 65536 entries hold every
// account without allocating the production-sized cache each time.
constexpr int kColdCacheBuckets = 4096;
// Sequential calls each in-flight worker makes per benchmark iteration.
constexpr size_t kCallsPerWorker = 4;

// Selects the load client mode (see LoadClient); its value is the port of the
// AuthMempool1 server to load, the number of connections to open and the
// signature scheme's --auth_bench_scheme name, as "port,connections,scheme".
constexpr std::string_view kLoadClientFlag = "--auth_bench_load_client=";

struct Params {
  std::vector<int64_t> batch_sizes{64, 512, 4096};
  std::vector<int64_t> parallelism{1, 2, 0};
  std::vector<int64_t> in_flight{1, 4, 16};
  std::vector<int64_t> txs_per_account{1, 4};
  int64_t cache_buckets = 65536;
  // Far more calls than pool threads, so each thread always has a call
  // waiting however a call is split.
  std::vector<int64_t> saturated_batch_sizes{64, 512};
  std::vector<int64_t> saturated_in_flight{1024};
  int64_t saturated_connections = 1;
  CryptographicScheme scheme = CryptographicScheme::Ed25519;
};

ContractAddress
account_address(size_t account)
{
  ContractAddress address{};
  static_assert(sizeof(account) <= sizeof(address));
  std::memcpy(address.data(), &account, sizeof(account));
  return address;
}

// One key per account, at public key id 0, of the corpus's scheme (Ed25519
// or ML-DSA-65), deterministic so every run signs the same transactions.
struct Corpus {
  CryptographicScheme scheme = CryptographicScheme::Ed25519;
  std::vector<AddressAuthData> auth_data;
  // txs[copy * kAccounts + account] is [account]'s [copy]th transaction.
  std::vector<SignedTransaction> txs;

  const SignedTransaction &tx(size_t account, size_t copy) const
  {
    return txs[(copy * kAccounts) + account];
  }
};

// AccountKey is the account's seed-derived key in one scheme. ML-DSA signs
// with zero rnd (the deterministic variant of FIPS 204), so every run and
// every load client verifies the same bytes.
class AccountKey {
public:
  // scheme_name is the --auth_bench_scheme name of a scheme the bench signs
  // with, or "" for any other value.
  static std::string_view scheme_name(CryptographicScheme scheme)
  {
    switch (scheme) {
    case CryptographicScheme::Ed25519:
      return "ed25519";
    case CryptographicScheme::MlDsa65:
      return "mldsa65";
    }
    return "";
  }

  // parse_scheme is the scheme named name by scheme_name, if any.
  static std::optional<CryptographicScheme> parse_scheme(std::string_view name)
  {
    for (auto scheme :
         {CryptographicScheme::Ed25519, CryptographicScheme::MlDsa65}) {
      if (name == scheme_name(scheme)) {
        return scheme;
      }
    }
    return std::nullopt;
  }

  AccountKey(CryptographicScheme scheme, size_t account)
  {
    if (scheme == CryptographicScheme::MlDsa65) {
      MlDsaSeed seed{};
      std::memcpy(seed.data(), &account, sizeof(account));
      mldsa_.emplace(MlDsa65SigningKey::from_seed(seed));
    }
    else {
      std::array<std::byte, 32> seed{};
      std::memcpy(seed.data(), &account, sizeof(account));
      ed25519_ = ed25519_keygen_from_seed(seed);
    }
  }

  PublicKey public_key() const
  {
    PublicKey key(mldsa_ ? CryptographicScheme::MlDsa65
                         : CryptographicScheme::Ed25519);
    if (mldsa_) {
      key.mldsa65() = mldsa_->public_key();
    }
    else {
      key.ed25519() = ed25519_.first;
    }
    return key;
  }

  Signature sign(const Transaction &tx) const
  {
    const auto preimage = transaction_signature_preimage(kNetworkHash, tx);
    if (mldsa_) {
      auto sig = mldsa_->sign_with_rnd(preimage, {}, MlDsaRnd{});
      if (!sig) {
        panic("auth bench: signing failed");
      }
      Signature signature(CryptographicScheme::MlDsa65);
      signature.mldsa65() = std::move(*sig);
      return signature;
    }
    auto sig = ed25519_sign(ed25519_.second, preimage);
    if (!sig) {
      panic("auth bench: signing failed");
    }
    Signature signature(CryptographicScheme::Ed25519);
    signature.ed25519() = *sig;
    return signature;
  }

private:
  std::optional<MlDsa65SigningKey> mldsa_;
  std::pair<Ed25519PublicKey, Ed25519SecretKey> ed25519_{};
};

void
sign_accounts(Corpus &corpus, size_t begin, size_t end)
{
  for (size_t account = begin; account < end; ++account) {
    const AccountKey key(corpus.scheme, account);
    AddressAuthData &auth_data = corpus.auth_data[account];
    auth_data.public_keys[0] = x23::Ptr<PublicKeyConfig>(
        new PublicKeyConfig{.key = key.public_key(), .max_weight = 100});
    auth_data.required_weight = 1;

    for (size_t copy = 0; copy < kTxsPerAccount; ++copy) {
      Transaction tx{};
      tx.invocation.invoked_address = account_address(account);
      tx.invocation.calldata.resize(kCalldataBytes);
      tx.uniquifier.block_expiry_height = kHeight + 1'000;
      tx.uniquifier.nonce = copy;
      tx.auth_claim = AuthClaim(AuthClaimType::kSourceAddressAuthData);
      tx.auth_claim.source_address_claim().allowed_keys = 1;
      tx.auth_claim.source_address_claim().required_weight = 1;

      DecoratedSignature signature;
      signature.public_key_id = 0;
      signature.signature = key.sign(tx);

      SignedTransaction &stx = corpus.txs[(copy * kAccounts) + account];
      stx.tx = std::move(tx);
      stx.signatures.push_back(std::move(signature));
    }
  }
}

Corpus
make_corpus(CryptographicScheme scheme)
{
  Corpus corpus;
  corpus.scheme = scheme;
  corpus.auth_data.resize(kAccounts);
  corpus.txs.resize(kAccounts * kTxsPerAccount);
  const size_t threads = std::max<size_t>(1, available_parallelism());
  const size_t per_thread = (kAccounts + threads - 1) / threads;
  std::vector<std::jthread> workers;
  for (size_t begin = 0; begin < kAccounts; begin += per_thread) {
    workers.emplace_back(sign_accounts, std::ref(corpus), begin,
                         std::min(kAccounts, begin + per_thread));
  }
  // Join before returning: without copy elision the return moves [corpus]
  // out from under threads still writing to it.
  workers.clear();
  return corpus;
}

// [batch_size] transactions spread over [batch_size / txs_per_account]
// accounts, each account's transactions adjacent.
SignedTransactionBatch
make_batch(const Corpus &corpus, size_t batch_size, size_t txs_per_account)
{
  CHECK_GE(txs_per_account, 1UL);
  CHECK_LE(txs_per_account, kTxsPerAccount);
  SignedTransactionBatch batch;
  batch.reserve(batch_size);
  for (size_t i = 0; i < batch_size; ++i) {
    const size_t account = (i / txs_per_account) % kAccounts;
    const size_t copy =
        ((i % txs_per_account) + (i / (txs_per_account * kAccounts))) %
        kTxsPerAccount;
    batch.push_back(corpus.tx(account, copy));
  }
  return batch;
}

bool
all_succeeded(const AuthErrorCodeBatch &results, size_t expected)
{
  return results.size() == expected &&
         std::ranges::all_of(results, [](AuthErrorCode code) {
           return code == AuthErrorCode::kAuthSuccess;
         });
}

using AuthMempoolClient = rpc_client_t<AuthMempool1>;

std::optional<std::vector<int64_t>> parse_list(std::string_view value);

// CPU time this process has used, summed over all of its threads.
double
process_cpu_seconds()
{
  timespec now{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now) != 0) {
    panic("auth bench: clock_gettime: {}", std::strerror(errno));
  }
  return static_cast<double>(now.tv_sec) +
         (static_cast<double>(now.tv_nsec) * 1e-9);
}

// This process's CPU time and the wall time since construction.
class CpuStopwatch {
public:
  double cpu_seconds() const { return process_cpu_seconds() - cpu_start_; }
  double wall_seconds() const
  {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                         wall_start_)
        .count();
  }

private:
  double cpu_start_ = process_cpu_seconds();
  std::chrono::steady_clock::time_point wall_start_ =
      std::chrono::steady_clock::now();
};

// One line from [file], without its newline; nullopt at EOF.
std::optional<std::string>
read_line(FILE *file)
{
  std::string line;
  for (;;) {
    const int c = std::fgetc(file);
    if (c == '\n') {
      return line;
    }
    if (c == EOF) {
      return std::nullopt;
    }
    line.push_back(static_cast<char>(c));
  }
}

// An AuthMempool1 client in a child process: this binary, rerun with
// --auth_bench_load_client.
//
// The child reads one command per line on its stdin and answers each with
// one line on its stdout:
//   "run B,N,K"  N concurrent workers each make K calls of B transactions,
//                spread over the child's connections; answers "ok", or
//                "failed" if any transaction failed to verify
//   "latency"    answers "P50,P99", the call latency percentiles in
//                nanoseconds over every call since the last "latency"
// It answers "ready" once connected, and exits at EOF.
class LoadClient {
public:
  LoadClient(uint16_t port, size_t connections, CryptographicScheme scheme)
  {
    std::array<int, 2> to_child{};
    std::array<int, 2> from_child{};
    if (pipe(to_child.data()) != 0 || pipe(from_child.data()) != 0) {
      panic("auth bench: pipe: {}", std::strerror(errno));
    }
    // Only the dup2()ed copies below may reach the child.
    for (int fd : {to_child[0], to_child[1], from_child[0], from_child[1]}) {
      if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        panic("auth bench: fcntl: {}", std::strerror(errno));
      }
    }

    const std::string &exe = x23::getprogpath();
    std::string exe_arg = exe;
    std::string flag =
        std::format("{}{},{},{}", kLoadClientFlag, port, connections,
                    AccountKey::scheme_name(scheme));
    std::array<char *, 3> argv{exe_arg.data(), flag.data(), nullptr};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, to_child[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
    const int err = posix_spawn(&pid_, exe.c_str(), &actions,
                                /*attrp=*/nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(to_child[0]);
    close(from_child[1]);
    if (err != 0) {
      panic("auth bench: starting the load client {}: {}", exe,
            std::strerror(err));
    }

    to_child_ = fdopen(to_child[1], "w");
    from_child_ = fdopen(from_child[0], "r");
    if (to_child_ == nullptr || from_child_ == nullptr) {
      panic("auth bench: fdopen: {}", std::strerror(errno));
    }
    if (read_reply() != "ready") {
      panic("auth bench: the load client did not start");
    }
  }

  LoadClient(const LoadClient &) = delete;
  LoadClient &operator=(const LoadClient &) = delete;

  ~LoadClient()
  {
    // EOF on its stdin tells the child to close its connections and exit.
    std::fclose(to_child_);
    std::fclose(from_child_);
    int status = 0;
    while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
    }
  }

  // [in_flight] concurrent workers each make [calls_per_worker] calls of
  // [batch_size] transactions. Returns false if a transaction failed to
  // verify.
  bool run(size_t batch_size, size_t in_flight, size_t calls_per_worker)
  {
    return request(std::format("run {},{},{}", batch_size, in_flight,
                               calls_per_worker)) == "ok";
  }

  // The p50 and p99 call latency in microseconds over every call since the
  // last take_latency_us().
  std::pair<double, double> take_latency_us()
  {
    const std::string reply = request("latency");
    const auto values = parse_list(reply);
    if (!values || values->size() != 2) {
      panic("auth bench: bad latency reply from the load client: {}", reply);
    }
    return {static_cast<double>((*values)[0]) / 1000,
            static_cast<double>((*values)[1]) / 1000};
  }

private:
  pid_t pid_ = -1;
  FILE *to_child_ = nullptr;
  FILE *from_child_ = nullptr;

  std::string request(std::string_view command)
  {
    std::println(to_child_, "{}", command);
    if (std::fflush(to_child_) != 0) {
      panic("auth bench: the load client exited");
    }
    return read_reply();
  }

  std::string read_reply()
  {
    std::optional<std::string> line = read_line(from_child_);
    if (!line) {
      panic("auth bench: the load client exited");
    }
    return std::move(*line);
  }
};

// The mock DB and an auth server with a warm cache, both serving over
// loopback, plus an AuthMempool1 client: the mempool's view of hog-auth.
class BenchEnv {
public:
  BenchEnv(const Corpus &corpus, int cache_buckets, size_t load_connections)
    : corpus_(corpus), load_connections_(load_connections)
  {
    db_port_ = db_server_.start_server(0);
    MockDBAuthRpc &db = *db_server_.impl();
    for (size_t account = 0; account < kAccounts; ++account) {
      db.set(account_address(account), corpus_.auth_data[account]);
    }
    db.increment_height();
    CHECK_EQ(db.get_current_height(), kHeight);

    warm_server_ = make_server(cache_buckets);
    // Every account into the cache, then a second pass to prove they all
    // stayed: a cache too small for the corpus evicts, and the "warm"
    // benchmarks would quietly measure DB lookups.
    const SignedTransactionBatch all =
        make_batch(corpus_, kAccounts, /*txs_per_account=*/1);
    for (int pass = 0; pass < 2; ++pass) {
      const size_t lookups_before = db_lookups();
      CHECK(all_succeeded(warm_server_->verify_transactions(
                              kHeight, std::span(all.data(), all.size()),
                              available_parallelism())(),
                          all.size()));
      if (pass == 1 && db_lookups() != lookups_before) {
        panic("auth bench: {} cache buckets cannot hold all {} accounts "
              "({} DB lookups on a warm pass); raise "
              "--auth_bench_cache_buckets",
              cache_buckets, kAccounts, db_lookups() - lookups_before);
      }
    }

    mempool_rpc_->max_message_size_ = kBulkRpcMaxMessageSize;
    mempool_rpc_->impl()->set_auth_server(*warm_server_);
    mempool_port_ = mempool_rpc_.start_server(0);
    x23::HostPort host_port;
    CHECK(host_port.parse(std::format("localhost:{}", mempool_port_)));
    auto client = make_rpc_client<AuthMempool1>(host_port, /*retry=*/false,
                                                kBulkRpcMaxMessageSize)();
    if (!client) {
      panic("auth bench: connecting to the auth server failed");
    }
    mempool_client_ = std::make_unique<AuthMempoolClient>(std::move(*client));
  }

  // A fresh auth server at [kHeight] with nothing cached.
  std::unique_ptr<AuthServer> make_server(int cache_buckets)
  {
    auto dbauth_client =
        make_dbauth_client(std::format("localhost:{}", db_port_))();
    if (!dbauth_client) {
      panic("auth bench: connecting to the mock DB failed");
    }
    auto server = std::make_unique<AuthServer>(std::move(*dbauth_client),
                                               kNetworkHash, cache_buckets);
    server->register_auth_data_updates(kHeight,
                                       ChunkedVector<KeyChangeBatch>{})();
    return server;
  }

  const Corpus &corpus() const { return corpus_; }
  size_t db_lookups() { return db_server_.impl()->lookup_count(); }
  AuthServer &warm_server() { return *warm_server_; }
  AuthMempoolClient &mempool_client() { return *mempool_client_; }
  // Started on first use, so a run that filters out the saturated benchmarks
  // never signs a second corpus.
  LoadClient &load_client()
  {
    if (!load_client_) {
      load_client_ =
          std::make_unique<LoadClient>(mempool_port_, load_connections_,
                                       corpus_.scheme);
    }
    return *load_client_;
  }

private:
  // Destroyed in reverse: the clients close their connections before the
  // servers they talk to wait out theirs, and the default CoroPoll's
  // destructor stalls exit on any connection still open.
  const Corpus &corpus_;
  MockDBAuthServer db_server_;
  uint16_t db_port_ = 0;
  std::unique_ptr<AuthServer> warm_server_;
  RpcServer<AuthMempoolRpc> mempool_rpc_;
  uint16_t mempool_port_ = 0;
  std::unique_ptr<AuthMempoolClient> mempool_client_;
  size_t load_connections_;
  std::unique_ptr<LoadClient> load_client_;
};

BenchEnv *g_env = nullptr;

// Reports throughput, and the DB lookups per iteration since [lookups_before]
// so a "warm" result that reached the DB shows it.
void
report_txs(benchmark::State &state, size_t txs_per_iteration,
           size_t lookups_before)
{
  if (state.iterations() > 0) {
    state.counters["db_lookups_per_iter"] =
        static_cast<double>(g_env->db_lookups() - lookups_before) /
        static_cast<double>(state.iterations());
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) *
                          static_cast<int64_t>(txs_per_iteration));
  state.counters["txs_per_s"] =
      benchmark::Counter(static_cast<double>(state.iterations()) *
                             static_cast<double>(txs_per_iteration),
                         benchmark::Counter::kIsRate);
}

// Reports the CPU cost of the [txs] transactions verified since [stopwatch]
// started: this process's CPU time per transaction, transactions per
// CPU-second, and the CPUs busy on average.
void
report_cpu(benchmark::State &state, size_t txs, const CpuStopwatch &stopwatch)
{
  const double cpu_seconds = stopwatch.cpu_seconds();
  const double wall_seconds = stopwatch.wall_seconds();
  if (txs == 0 || cpu_seconds <= 0 || wall_seconds <= 0) {
    return;
  }
  const auto count = static_cast<double>(txs);
  state.counters["cpu_us_per_tx"] = cpu_seconds * 1e6 / count;
  state.counters["txs_per_cpu_s"] = count / cpu_seconds;
  state.counters["cpus_busy"] = cpu_seconds / wall_seconds;
}

#ifdef __linux__
bool g_pin_warm_batch64 = false;

std::vector<pid_t>
auth_bench_threads()
{
  std::vector<pid_t> threads;
  for (const auto &task :
       std::filesystem::directory_iterator("/proc/self/task")) {
    threads.push_back(
        static_cast<pid_t>(std::stoi(task.path().filename().string())));
  }
  std::ranges::sort(threads);
  return threads;
}

// All workers already exist at this point. Set and restore their affinity
// outside the timed loop, leaving the worker count and later cases alone.
class WarmBatchAffinity {
public:
  WarmBatchAffinity() : threads_(auth_bench_threads())
  {
    if (sched_getaffinity(0, sizeof(inherited_), &inherited_) != 0 ||
        CPU_COUNT(&inherited_) < 3) {
      fail("could not determine the inherited CPUs");
    }

    std::vector<int> cpus;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
      if (CPU_ISSET(cpu, &inherited_)) {
        cpus.push_back(cpu);
      }
    }
    if (threads_.size() < cpus.size()) {
      fail("the initialized workers cannot cover the inherited CPUs");
    }
    for (pid_t tid : threads_) {
      if (!has_mask(tid, inherited_)) {
        fail("a thread already has a different mask");
      }
    }
    for (size_t i = 0; i < threads_.size(); ++i) {
      cpu_set_t pinned;
      CPU_ZERO(&pinned);
      CPU_SET(cpus[i % cpus.size()], &pinned);
      if (sched_setaffinity(threads_[i], sizeof(pinned), &pinned) != 0 ||
          !has_mask(threads_[i], pinned)) {
        const bool restored = restore();
        fail(restored ? "could not pin all workers"
                      : "could not pin or restore all workers");
      }
    }
    if (auth_bench_threads() != threads_) {
      const bool restored = restore();
      fail(restored ? "the thread set changed during pinning"
                    : "could not restore the changed thread set");
    }
  }

  ~WarmBatchAffinity()
  {
    if (!restore()) {
      fail("could not restore every worker to its inherited mask");
    }
  }

  WarmBatchAffinity(const WarmBatchAffinity &) = delete;
  WarmBatchAffinity &operator=(const WarmBatchAffinity &) = delete;

private:
  [[noreturn]] static void fail(const char *reason)
  {
    std::println(stderr, "Auth warm batch-64 affinity: {}", reason);
    std::exit(EXIT_FAILURE);
  }

  static bool has_mask(pid_t tid, const cpu_set_t &mask)
  {
    cpu_set_t current;
    return sched_getaffinity(tid, sizeof(current), &current) == 0 &&
           CPU_EQUAL(&mask, &current);
  }

  bool restore() const
  {
    bool ok = true;
    for (pid_t tid : threads_) {
      if (!has_mask(tid, inherited_) &&
          (sched_setaffinity(tid, sizeof(inherited_), &inherited_) != 0 ||
           !has_mask(tid, inherited_))) {
        ok = false;
      }
    }
    return auth_bench_threads() == threads_ && ok;
  }

  std::vector<pid_t> threads_;
  cpu_set_t inherited_;
};
#endif

bool
configure_warm_batch_affinity()
{
  const char *option = std::getenv("AUTH_BENCH_PIN_WARM_BATCH64");
  if (!option || !*option) {
    return true;
  }
#ifdef __linux__
  const auto matches = [](const char *key, std::string_view expected) {
    const char *actual = std::getenv(key);
    return actual && actual == expected;
  };
  if (option == std::string_view("1") && matches("HOGD_CI_CONTAINER", "1") &&
      matches("HOGD_CI_OFFLINE", "1") && matches("HOG_HOST", "hog9")) {
    g_pin_warm_batch64 = true;
    return true;
  }
#endif
  std::println(
      stderr,
      "Auth warm batch-64 affinity requires the offline hog9 benchmark");
  return false;
}

// AuthServer::verify_transactions called directly, every account cached:
// signature checks plus cache lookups, no RPC.
void
bm_verify_warm(benchmark::State &state, size_t batch_size, size_t parallelism)
{
#ifdef __linux__
  std::optional<WarmBatchAffinity> affinity;
  if (g_pin_warm_batch64 && batch_size == 64 &&
      (parallelism == 1 || parallelism == 2)) {
    affinity.emplace();
    state.SetLabel("affinity=round-robin");
  }
#endif
  const SignedTransactionBatch batch =
      make_batch(g_env->corpus(), batch_size, /*txs_per_account=*/1);
  const std::span<const SignedTransaction> txs(batch.data(), batch.size());
  const size_t lookups_before = g_env->db_lookups();
  const CpuStopwatch stopwatch;
  for (auto _ : state) {
    AuthErrorCodeBatch results =
        g_env->warm_server().verify_transactions(kHeight, txs, parallelism)();
    if (!all_succeeded(results, batch_size)) {
      state.SkipWithError("verification failed");
      return;
    }
    benchmark::DoNotOptimize(results);
  }
  report_cpu(state, batch_size * static_cast<size_t>(state.iterations()),
             stopwatch);
  report_txs(state, batch_size, lookups_before);
}

// As bm_verify_warm, but each iteration starts from an empty cache, so every
// distinct account costs one DB lookup before its signatures are checked.
void
bm_verify_cold(benchmark::State &state, size_t batch_size,
               size_t txs_per_account)
{
  const SignedTransactionBatch batch =
      make_batch(g_env->corpus(), batch_size, txs_per_account);
  const std::span<const SignedTransaction> txs(batch.data(), batch.size());
  const size_t lookups_before = g_env->db_lookups();
  for (auto _ : state) {
    state.PauseTiming();
    std::unique_ptr<AuthServer> server = g_env->make_server(kColdCacheBuckets);
    state.ResumeTiming();
    AuthErrorCodeBatch results =
        server->verify_transactions(kHeight, txs, available_parallelism())();
    state.PauseTiming();
    const bool ok = all_succeeded(results, batch_size);
    server.reset();
    state.ResumeTiming();
    if (!ok) {
      state.SkipWithError("verification failed");
      return;
    }
  }
  report_txs(state, batch_size, lookups_before);
  state.counters["accounts"] = static_cast<double>(
      std::min(kAccounts,
               (batch_size + txs_per_account - 1) / txs_per_account));
}

// Issues [calls] verify calls back to back, recording each call's latency.
x23::Async<void>
rpc_worker(AuthMempoolClient &client, const SignedTransactionBatch &batch,
           size_t calls, std::vector<double> &latencies_us,
           std::atomic<bool> &failed)
{
  for (size_t i = 0; i < calls; ++i) {
    // A reply resumes this coroutine on the connection's reader thread; hop
    // off it before serializing the next call.
    co_await default_coropoll().pool_.bg();
    const auto start = std::chrono::steady_clock::now();
    AuthErrorCodeBatch results =
        co_await client.authmempool_verify_transactions(kHeight, batch);
    latencies_us.push_back(std::chrono::duration<double, std::micro>(
                               std::chrono::steady_clock::now() - start)
                               .count());
    if (!all_succeeded(results, batch.size())) {
      failed.store(true, std::memory_order_relaxed);
    }
  }
}

// One rpc_worker per element of [latencies_us], each making
// [calls_per_worker] calls, dealt round-robin over [clients].
x23::Async<void>
run_in_flight(std::span<AuthMempoolClient *const> clients,
              const SignedTransactionBatch &batch, size_t calls_per_worker,
              std::vector<std::vector<double>> &latencies_us,
              std::atomic<bool> &failed)
{
  std::vector<x23::Async<void>> workers;
  workers.reserve(latencies_us.size());
  for (size_t i = 0; i < latencies_us.size(); ++i) {
    workers.push_back(rpc_worker(*clients[i % clients.size()], batch,
                                 calls_per_worker, latencies_us[i], failed));
  }
  for (x23::Async<void> &worker : workers) {
    co_await worker;
  }
}

double
percentile(std::vector<double> &values, double p)
{
  if (values.empty()) {
    return 0;
  }
  const auto rank =
      static_cast<size_t>(p * static_cast<double>(values.size() - 1));
  std::ranges::nth_element(values,
                           values.begin() + static_cast<ptrdiff_t>(rank));
  return values[rank];
}

// The AuthMempool1 verify call over loopback, as the mempool makes it, with
// [in_flight] calls outstanding on the one connection. The handler verifies
// with every core, against a warm cache.
void
bm_verify_rpc(benchmark::State &state, size_t batch_size, size_t in_flight)
{
  const SignedTransactionBatch batch =
      make_batch(g_env->corpus(), batch_size, /*txs_per_account=*/1);
  std::vector<std::vector<double>> latencies_us(in_flight);
  std::atomic<bool> failed{false};
  const size_t lookups_before = g_env->db_lookups();
  AuthMempoolClient *const client = &g_env->mempool_client();
  for (auto _ : state) {
    run_in_flight(std::span(&client, 1), batch, kCallsPerWorker, latencies_us,
                  failed)();
    if (failed.load(std::memory_order_relaxed)) {
      state.SkipWithError("verification failed");
      return;
    }
  }
  report_txs(state, batch_size * in_flight * kCallsPerWorker, lookups_before);

  std::vector<double> all;
  for (const std::vector<double> &worker_latencies : latencies_us) {
    all.insert(all.end(), worker_latencies.begin(), worker_latencies.end());
  }
  state.counters["call_p50_us"] = percentile(all, 0.50);
  state.counters["call_p99_us"] = percentile(all, 0.99);
}

// Verify over RPC with [in_flight] calls outstanding from the load client,
// against a warm cache; CPU per transaction is the figure of interest.
void
bm_verify_saturated(benchmark::State &state, size_t batch_size,
                    size_t in_flight)
{
  LoadClient &client = g_env->load_client();
  // Forget the calls of earlier runs.
  client.take_latency_us();
  const size_t lookups_before = g_env->db_lookups();
  const CpuStopwatch stopwatch;
  for (auto _ : state) {
    if (!client.run(batch_size, in_flight, kCallsPerWorker)) {
      state.SkipWithError("verification failed");
      return;
    }
  }
  const size_t txs_per_iteration = batch_size * in_flight * kCallsPerWorker;
  report_cpu(state, txs_per_iteration * static_cast<size_t>(state.iterations()),
             stopwatch);
  report_txs(state, txs_per_iteration, lookups_before);
  const auto [p50_us, p99_us] = client.take_latency_us();
  state.counters["call_p50_us"] = p50_us;
  state.counters["call_p99_us"] = p99_us;
}

// The child side of LoadClient. [config] is "port,connections,scheme".
int
run_load_client(const char *argv0, std::string_view config)
{
  const size_t comma = config.rfind(',');
  const auto values = comma == std::string_view::npos
                          ? std::nullopt
                          : parse_list(config.substr(0, comma));
  const auto scheme = comma == std::string_view::npos
                          ? std::nullopt
                          : AccountKey::parse_scheme(config.substr(comma + 1));
  if (!values || !scheme || values->size() != 2 || (*values)[0] == 0 ||
      (*values)[0] > std::numeric_limits<uint16_t>::max() ||
      (*values)[1] == 0) {
    std::println(stderr, "invalid value in {}{}", kLoadClientFlag, config);
    return EXIT_FAILURE;
  }
  const auto port = static_cast<uint16_t>((*values)[0]);
  const auto connections = static_cast<size_t>((*values)[1]);

  std::string argv0_copy = argv0;
  std::array<char *, 2> init_argv{argv0_copy.data(), nullptr};
  if (hogd_init(1, init_argv.data(), /*do_print_version=*/false,
                LogLevel::kError) != 0) {
    return EXIT_FAILURE;
  }

  const Corpus corpus = make_corpus(*scheme);
  x23::HostPort host_port;
  CHECK(host_port.parse(std::format("localhost:{}", port)));
  std::vector<std::unique_ptr<AuthMempoolClient>> clients;
  std::vector<AuthMempoolClient *> client_ptrs;
  for (size_t i = 0; i < connections; ++i) {
    auto client = make_rpc_client<AuthMempool1>(host_port, /*retry=*/false,
                                                kBulkRpcMaxMessageSize)();
    if (!client) {
      std::println(stderr,
                   "auth bench load client: connecting to port {} "
                   "failed",
                   port);
      return EXIT_FAILURE;
    }
    clients.push_back(std::make_unique<AuthMempoolClient>(std::move(*client)));
    client_ptrs.push_back(clients.back().get());
  }
  std::println(stdout, "ready");
  std::fflush(stdout);

  std::map<size_t, SignedTransactionBatch> batches;
  std::vector<double> latencies_us;
  constexpr std::string_view kRun = "run ";
  while (const std::optional<std::string> line = read_line(stdin)) {
    std::string reply;
    if (*line == "latency") {
      reply = std::format(
          "{},{}", static_cast<int64_t>(percentile(latencies_us, 0.50) * 1000),
          static_cast<int64_t>(percentile(latencies_us, 0.99) * 1000));
      latencies_us.clear();
    }
    else if (line->starts_with(kRun)) {
      const auto args = parse_list(std::string_view(*line).substr(kRun.size()));
      if (!args || args->size() != 3 ||
          std::ranges::find(*args, 0) != args->end()) {
        std::println(stderr, "auth bench load client: bad command {}", *line);
        return EXIT_FAILURE;
      }
      const auto batch_size = static_cast<size_t>((*args)[0]);
      auto batch = batches.find(batch_size);
      if (batch == batches.end()) {
        batch = batches
                    .emplace(batch_size, make_batch(corpus, batch_size,
                                                    /*txs_per_account=*/1))
                    .first;
      }
      std::vector<std::vector<double>> worker_latencies(
          static_cast<size_t>((*args)[1]));
      std::atomic<bool> failed{false};
      run_in_flight(client_ptrs, batch->second, static_cast<size_t>((*args)[2]),
                    worker_latencies, failed)();
      for (const std::vector<double> &worker : worker_latencies) {
        latencies_us.insert(latencies_us.end(), worker.begin(), worker.end());
      }
      reply = failed.load(std::memory_order_relaxed) ? "failed" : "ok";
    }
    else {
      std::println(stderr, "auth bench load client: unknown command {}", *line);
      return EXIT_FAILURE;
    }
    std::println(stdout, "{}", reply);
    std::fflush(stdout);
  }
  return EXIT_SUCCESS;
}

std::optional<std::vector<int64_t>>
parse_list(std::string_view value)
{
  std::vector<int64_t> out;
  while (!value.empty()) {
    const size_t comma = value.find(',');
    const std::string_view item = value.substr(0, comma);
    int64_t parsed = 0;
    const auto [end, ec] =
        std::from_chars(item.data(), item.data() + item.size(), parsed);
    if (item.empty() || ec != std::errc{} || end != item.data() + item.size() ||
        parsed < 0) {
      return std::nullopt;
    }
    out.push_back(parsed);
    value = comma == std::string_view::npos ? std::string_view{}
                                            : value.substr(comma + 1);
  }
  if (out.empty()) {
    return std::nullopt;
  }
  return out;
}

// Removes the --auth_bench_* flags from argv, leaving the rest for
// benchmark::Initialize.
bool
parse_params(int &argc, char *argv[], Params &params)
{
  struct ListFlag {
    std::string_view name;
    std::vector<int64_t> *values;
  };
  const std::array<ListFlag, 6> list_flags{{
      {.name = "--auth_bench_batch_sizes=", .values = &params.batch_sizes},
      {.name = "--auth_bench_parallelism=", .values = &params.parallelism},
      {.name = "--auth_bench_in_flight=", .values = &params.in_flight},
      {.name = "--auth_bench_txs_per_account=",
       .values = &params.txs_per_account},
      {.name = "--auth_bench_saturated_batch_sizes=",
       .values = &params.saturated_batch_sizes},
      {.name = "--auth_bench_saturated_in_flight=",
       .values = &params.saturated_in_flight},
  }};
  constexpr std::string_view kBucketsFlag = "--auth_bench_cache_buckets=";
  constexpr std::string_view kConnectionsFlag =
      "--auth_bench_saturated_connections=";
  constexpr std::string_view kSchemeFlag = "--auth_bench_scheme=";

  int kept = 1;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (!arg.starts_with("--auth_bench_")) {
      argv[kept++] = argv[i];
      continue;
    }
    bool matched = false;
    for (const ListFlag &flag : list_flags) {
      if (arg.starts_with(flag.name)) {
        auto values = parse_list(arg.substr(flag.name.size()));
        if (!values) {
          std::println(stderr, "invalid list in {}", arg);
          return false;
        }
        *flag.values = std::move(*values);
        matched = true;
      }
    }
    if (arg.starts_with(kBucketsFlag)) {
      auto values = parse_list(arg.substr(kBucketsFlag.size()));
      if (!values || values->size() != 1 || values->front() == 0 ||
          values->front() > std::numeric_limits<int>::max()) {
        std::println(stderr, "invalid value in {}", arg);
        return false;
      }
      params.cache_buckets = values->front();
      matched = true;
    }
    if (arg.starts_with(kConnectionsFlag)) {
      auto values = parse_list(arg.substr(kConnectionsFlag.size()));
      if (!values || values->size() != 1 || values->front() == 0 ||
          values->front() > std::numeric_limits<int>::max()) {
        std::println(stderr, "invalid value in {}", arg);
        return false;
      }
      params.saturated_connections = values->front();
      matched = true;
    }
    if (arg.starts_with(kSchemeFlag)) {
      const auto scheme =
          AccountKey::parse_scheme(arg.substr(kSchemeFlag.size()));
      if (!scheme) {
        std::println(stderr, "invalid value in {}", arg);
        return false;
      }
      params.scheme = *scheme;
      matched = true;
    }
    if (!matched) {
      std::println(stderr, "unknown flag {}", arg);
      return false;
    }
  }
  argc = kept;
  argv[argc] = nullptr;

  const auto positive = [](int64_t value) { return value > 0; };
  if (!std::ranges::all_of(params.batch_sizes, positive)) {
    std::println(stderr, "--auth_bench_batch_sizes must be positive");
    return false;
  }
  if (!std::ranges::all_of(params.in_flight, positive)) {
    std::println(stderr, "--auth_bench_in_flight must be positive");
    return false;
  }
  if (!std::ranges::all_of(params.saturated_batch_sizes, positive)) {
    std::println(stderr, "--auth_bench_saturated_batch_sizes must be positive");
    return false;
  }
  if (!std::ranges::all_of(params.saturated_in_flight, positive)) {
    std::println(stderr, "--auth_bench_saturated_in_flight must be positive");
    return false;
  }
  if (!std::ranges::all_of(params.txs_per_account, [](int64_t value) {
        return value >= 1 && std::cmp_less_equal(value, kTxsPerAccount);
      })) {
    std::println(stderr, "--auth_bench_txs_per_account must be in [1, {}]",
                 kTxsPerAccount);
    return false;
  }
  return true;
}

void
register_benchmarks(const Params &params)
{
  for (int64_t batch : params.batch_sizes) {
    const auto batch_size = static_cast<size_t>(batch);
    for (int64_t requested : params.parallelism) {
      const size_t parallelism = requested == 0
                                     ? available_parallelism()
                                     : static_cast<size_t>(requested);
      benchmark::RegisterBenchmark(
          std::format("verify_warm/batch:{}/parallelism:{}", batch_size,
                      parallelism),
          bm_verify_warm, batch_size, parallelism)
          ->Unit(benchmark::kMillisecond)
          ->UseRealTime();
    }
  }
  for (int64_t batch : params.batch_sizes) {
    for (int64_t txs_per_account : params.txs_per_account) {
      benchmark::RegisterBenchmark(
          std::format("verify_cold/batch:{}/txs_per_account:{}", batch,
                      txs_per_account),
          bm_verify_cold, static_cast<size_t>(batch),
          static_cast<size_t>(txs_per_account))
          ->Unit(benchmark::kMillisecond)
          ->UseRealTime();
    }
  }
  for (int64_t batch : params.batch_sizes) {
    for (int64_t in_flight : params.in_flight) {
      benchmark::RegisterBenchmark(
          std::format("verify_rpc/batch:{}/in_flight:{}", batch, in_flight),
          bm_verify_rpc, static_cast<size_t>(batch),
          static_cast<size_t>(in_flight))
          ->Unit(benchmark::kMillisecond)
          ->UseRealTime();
    }
  }
  for (int64_t batch : params.saturated_batch_sizes) {
    for (int64_t in_flight : params.saturated_in_flight) {
      benchmark::RegisterBenchmark(
          std::format("verify_saturated/batch:{}/in_flight:{}", batch,
                      in_flight),
          bm_verify_saturated, static_cast<size_t>(batch),
          static_cast<size_t>(in_flight))
          ->Unit(benchmark::kMillisecond)
          ->UseRealTime();
    }
  }
}

} // namespace

} // namespace hogd

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  if (argc == 2 &&
      std::string_view(argv[1]).starts_with(hogd::kLoadClientFlag)) {
    return hogd::run_load_client(argv[0], std::string_view(argv[1]).substr(
                                              hogd::kLoadClientFlag.size()));
  }

  hogd::Params params;
  if (!hogd::parse_params(argc, argv, params) ||
      !hogd::configure_warm_batch_affinity()) {
    return EXIT_FAILURE;
  }
  int ret = hogd::hogd_init(argc, argv, /*do_print_version=*/false,
                            hogd::LogLevel::kError);
  if (ret != 0) {
    return EXIT_FAILURE;
  }
  benchmark::Initialize(&argc, argv);
  if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
    return EXIT_FAILURE;
  }

  const hogd::Corpus corpus = hogd::make_corpus(params.scheme);
  auto env = std::make_unique<hogd::BenchEnv>(
      corpus, static_cast<int>(params.cache_buckets),
      static_cast<size_t>(params.saturated_connections));
  hogd::g_env = env.get();
  hogd::register_benchmarks(params);
  benchmark::AddCustomContext("auth_bench_cores",
                              std::to_string(hogd::available_parallelism()));
  benchmark::AddCustomContext("auth_bench_scheme",
                              std::string(hogd::AccountKey::scheme_name(
                                  params.scheme)));
  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  hogd::g_env = nullptr;
  env.reset();
  return EXIT_SUCCESS;
}
