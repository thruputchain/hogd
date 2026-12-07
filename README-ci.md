# CI Debug information

- Core dumps are saved to `../core_dumps`
	- On the hogN machines: this is `$WORK_DIR/hogd/core_dumps`.  Usually `$WORK_DIR=/home/hogci/actions-runner/_work`, although on `hog11` this is `/home/hogci/general_runner/_work`

# CI runner setup instructions

## Portable C/C++ compilation cache

`scripts/build.sh` configures a persistent compiler launcher when ccache is
available. Reconfigure existing build trees once with the wrapper to enable it;
subsequent Ninja, Make, IDE, and `cmake --build` invocations use it automatically.
Pass `-h` to the wrapper to remove the cache launcher from a build tree.

The launcher creates `.hogd-cache/source` and `.hogd-cache/build` symlinks in each
compilation directory. Source and include arguments use these stable relative
paths, so checkout location, build location, directory depth, and spaces do not
partition the cache. `-ffile-prefix-map` also normalizes the compilation directory
in debug information. Dependency files retain paths relative to their original
working directory, including when a cached object is reused on another machine.
Builds can run concurrently in separate build trees.

CMake adds `-fno-canonical-system-headers` to GCC C/C++ compilations so system
headers, including GoogleTest, retain these aliases. Otherwise GCC can resolve
them to absolute paths in short CI checkouts, causing misses in longer developer
checkouts. CMake selects this option by compiler ID; Clang does not accept it.

The launcher sets `CCACHE_COMPILERCHECK=content` unless explicitly overridden and
clears `CCACHE_BASEDIR` because the compiler arguments already use stable paths.
Generic `cc`/`c++` drivers use the corresponding `gcc`/`g++` or `clang`/`clang++`
name when it is the same executable in the same directory. This lets default
CMake builds share cache entries with explicitly selected compilers while
preserving distinct wrappers and C++ driver behavior.
Other ccache configuration, including remote storage and namespaces, is retained.
On Linux, the launcher gives ccache and the compiler a consistent `C.UTF-8` locale by
setting `LANG` and `LC_ALL` and removing inherited `LANGUAGE` and other `LC_*`
variables. This keeps diagnostics and cache keys consistent between developer
shells and CI without changing the calling shell's locale.
Compiler/toolchain, flags, architecture, and file contents still distinguish cache
entries. Absolute paths intentionally embedded in generated code, including
`kBuildRoot`, still cause misses for affected translation units.

Scheduled cache warmup uses the host's default `gcc`/`g++`. It overrides the
compiler selection in `prepare_env.sh` with `HOGD_CI_GCC_CC` and
`HOGD_CI_GCC_CXX`; benchmark jobs retain their default GCC 15 pin.
Every warmup run sets `CCACHE_RESHARE=1` so results used by the build are uploaded
to remote storage even on local cache hits. This also backfills entries whose
earlier remote uploads failed.
Warmup and developer builds must use matching compiler versions to share
entries. GCC 15 and GCC 16 still have separate entries. After changing the
launcher or cache-related compiler flags, warm the desired toolchain again;
builds can reuse their own local entries before consulting shared storage, so
local hits need not increase the remote hit counter.

Diagnostics and `__FILE__` use the relative aliases. To locate sources when
debugging from elsewhere, GDB can map them with
`set substitute-path .hogd-cache/source /absolute/path/to/checkout` and
`set substitute-path .hogd-cache/build /absolute/path/to/build`.

Run `python3 scripts/test_ccache_launcher.py` for isolated GCC/Clang cache and
dependency checks, including Ninja and Make integration when installed.

## Source access

Every submodule and Rust dependency hogd builds from is public, so CI jobs
check out and fetch without credentials. Checkouts still use
`persist-credentials: false`. Release publication and workflow dispatch keep
their own write credentials.

The repository secrets and variables that the removed
`.github/actions/private-sources` action used (`READ_ACCESS_PAT`,
`COMPONENT_READER_APP_ID`, `COMPONENT_READER_PRIVATE_KEY` and
`HOGD_TO_METRICS_HISTORY_KEY`) are no longer referenced by any workflow here.
The metrics scripts in `scripts/` still clone `groundhogchain/metrics_history`;
they run only from `thruputchain/benchmarks`, which supplies its own
credentials.

## Dependency and workflow checks

hogd builds three Rust workspaces with their own lockfiles: `hogd/rust`,
`built_contracts` and `x23/tests/rust_check`. `rust-dependencies.yml` checks
all three, and every workflow that builds Rust (the C++ CI, macOS, tidy,
test_bindings, mldsa_diff, x23c_rust_check) calls it and waits for it before
building anything:

- `dependency-policy` runs cargo-deny against each workspace's `deny.toml`
  (advisories, licenses, sources, bans). `audit.yml` repeats the advisory
  check daily and files a tracking issue when it fails.
- `cooldown` fails when a lockfile takes a crate release younger than the 8
  days in the workspace's `.cargo/cooldown.toml`. To take a release sooner (a
  security fix), add an `[[allow.exact]]` entry with a removal date to its
  `.cargo/cooldown-allowlist.toml`. First-party `thruput-*` crates are exempt,
  as in thruput-sdk-rs; a new one the SDK starts depending on needs an
  `[[allow.package]]` entry. Reproduce locally with
  `cargo install --locked --git https://github.com/NomicFoundation/cargo-cooldown-check --rev <rev in .github/actions/cooldown-check>`
  and `cargo cooldown-check` in the workspace.

`built_contracts` needs its `integration_test_contracts` submodule and its
nightly toolchain for either check.

Dependabot proposes grouped weekly updates for `hogd/rust` and the Actions
used here, after the same cooldown. `built_contracts` and
`x23/tests/rust_check` follow the SDK and x23c versions, so they are updated
with those, not by Dependabot.

`workflow-lint.yml` runs actionlint (with shellcheck), pyflakes and zizmor.
Every external action is pinned to a commit SHA. Exceptions go in
`.github/actionlint.yaml`, `.github/zizmor.yml`, or an inline
`# zizmor: ignore[<audit>]` comment that says why.

## Cluster workflows

Nothing in this repository runs on the self-hosted hog runners. Everything
that did, the hog_sched workflows and their `scripts/schedules/*.toml`, lives
in the private `thruputchain/benchmarks` repository: one `hogd-<name>.yml` and
one `hogd/<name>.toml` per job, with hogd's triggers. The nightly ones run on
that repository's schedule against hogd `main`. Combined Metrics and the
ccache warmup are dispatched by `.github/workflows/benchmarks.yml` here on
each push to `main`. The rest are dispatched there by hand for a hogd commit:

```sh
gh workflow run hogd-<name>.yml -R thruputchain/benchmarks \
  -f sha=<hogd commit> -f branch=<hogd branch containing it>
```

The suites, build and publish scripts the schedules run stay here
(`scripts/ci/`, `scripts/commit_metrics.sh`, ...), so they change with the
code they exercise. Credential handling for the schedules lives in benchmarks,
never in the commit being run; benchmarks' `hogd/README.md` covers the setup
and `hogd/launch.sh` for manual launches.

## Containerized cluster jobs

The cluster implementation in `thruputchain/benchmarks` uses a dedicated pinned
image and an encrypted, internal Swarm overlay per run. Job containers have no
LAN or internet access, SSH credentials, host home directories, or Docker socket.
Source and dependency downloads are staged by the trusted controller before
execution; peer commands and file copies use run-scoped mTLS HTTPS. The controller
publishes collected metrics after execution. Namespace jobs are unchanged.

Cluster setup, image qualification and recovery are documented in
[`hogd/containers/README.md`](https://github.com/thruputchain/benchmarks/blob/main/hogd/containers/README.md).
The requested hogd revision must include the `HOGD_CI_OFFLINE` branches in the
shared scripts. These branches use image toolchains and staged caches; ordinary
host and Namespace calls retain their existing behavior. Run
`python3 -m unittest discover -s scripts/ci -p test_offline_env.py` to check them.

## Runner provisioning
- Create the hogci home directory on the machine in question. You should create it at `/home/local/hogci` and then create a symlink from `/home/hogci` to `/home/local/hogci`: `ln -s /home/hogci /home/local/hogci`.
- Log in as the `hogci` user before completing the remaining steps in this file. You should add you SSH public key to `~hogci/.ssh/authorized_keys` and then ssh in as `hogci`.
- Follow the instructions to clone and register the runner as they appear on Github.
	- Make sure to add the runner overall to the thruputchain organization, not an individual repository
	- Make sure that when you register the runner, register it with any tags you want to add (this can be done later
	by deregistering and re-adding the runner).  Probably should at least add the machine name as a tag.
- Copy the svc_nosudo.sh script from an existing runner, and edit the filenames/machine names at the top of that file
to the appropriate values for that machine.
- Edit the `bin/actions.runner.service.template` file: At the bottom, replate `multi-user.target` with `default.target`.
  This makes the machine relaunch the service after rebooting.
- `./svc_nosudo.sh install` (may need to mkdir the appropriate ~/config subdirectories) 
- Add github to the ssh known-hosts (otherwise the runner will fail to clone anything from github). You can do this by running `ssh git@github.com` and then choosing to trust the remote host.
- Create a rust installation for the hogci account (much of the config for rust is kept locally)
	- `curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh`
	- Follow the default instructions there
	- `cargo install --force cbindgen`
	- You do not need to add the ./cargo/env to a .bashrc for the runner; the CI scripts add, if necessary, .cargo/bin to the path
	- The CI scripts will, where relevant, fetch any dependencies or toolchain components
- Allow services to run after the shell closes.  From a sudoer account, `sudo loginctl enable-linger hogci`
- `./svc_nosudo.sh start`

## Hackathon workload: one validator

The manual **Hackathon workload (single validator)** workflow
(`hogd-hackathon.yml` in `thruputchain/benchmarks`) runs the existing
single-validator topology on hog4–hog11. It adds the public JSON-RPC gateway on
hog4 and a concurrent replay client on hog7. The schedule fetches a pinned
`thruput-tools` revision on hog4 and compiles `hog-gateway` in Release mode,
with heap profiling enabled, before building hogd. Its Rust toolchain and Cargo
lockfile come from that source checkout. No preinstalled gateway or gateway
workflow inputs are required. The pins live beside the build commands in
`hogd/hackathon.toml` in `thruputchain/benchmarks`, which needs Contents: read
on thruput-tools as well to build the gateway.
Use exclusively allocated benchmark hosts with matching control servers.
Launch it from benchmarks' **Actions → hogd Hackathon workload (single
validator) → Run workflow**, giving the hogd commit and branch.
The job prints reports in its logs and uploads a `hackathon-results-<attempt>`
artifact to the GitHub Actions run. It contains `hackathon-results.tar.gz`, with
results and signed corpora retained even after a replay fails. A copy also stays
under `WORK_DIR` and, when set, the worker's `HOG_DUMP_DIR`; the exact paths
appear in the job log.
This job does not publish to `metrics_history`.
The trusted controller stages public sources and dependencies before execution.
The workload containers receive no deploy key or SSH access.
The gateway source and qualified hogd protocol revision are pinned together.
The schedule fails before building if the protocol pin no longer matches hogd;
update both pins after checking wire compatibility. The qualified pin uses
`thruput-xdr` 0.55.0 bindings, whose wire definitions match this checkout. CI
supplies hogd's protocol fingerprint to the gateway automatically, and normal
backend handshakes still run. The results retain `gateway-build.json` with the
source revision, binary and Cargo lockfile checksums, Rust compiler, build
profile, features, and protocol fingerprint. Each replay also verifies the
actual gateway binary's checksum and records the fingerprint in its identity.

The CI workload is synthetic: 1,000 signed users, 500 distinct application artifacts,
five wallet artifacts, one/two-signature accounts, deployments, and auth-data
updates. Application families exercise token-like distributions, counters,
records, hashing, and cross-contract calls/events. These are benchmark fixtures,
not implementations of complete production applications. 400 apps are deployed
before measurement; 100 arrive during traffic. Unready deployment dependencies
are counted as blocked arrivals. The shared-code control retains the application
families and arrival schedule but reuses five app artifacts and one wallet
artifact; variant-specific operation costs can differ, so this control alone
cannot prove a cache effect.

Compilation and signing happen before replay. The saved corpus contains the
wallet-only genesis ceremony, setup transactions, contract identities, signed
transactions, and a deterministic arrival schedule. Fixture keys are disposable
and deterministically derived, never devnet keys. The corpus is for a **fresh**
benchmark chain; replaying it on an existing chain is unsupported.

The CI schedule warms up for 30 seconds at 1,000 calls/second, then runs
60-second stages at 1,000, 5,000, 10,000 and 25,000 calls/second. Each stage
contains a five-second fivefold burst (up to 125,000 calls/second). Deployments
are additional traffic. The client allows 16,384 concurrent submissions and uses
16 receipt-polling workers. The harness writes and retains `gateway.toml`,
setting the gateway connection cap to submission slots + receipt workers + 128
(16,528 by default), so its default 2,000-connection cap does not stop the
load before ingestion. HTTP errors are counted separately from transport errors;
HTTP 429 rejections are not repeatedly polled for nonexistent receipts.
It records arrivals more than 100 ms late and drains
receipts for 120 seconds.
It does not automatically retry ambiguous submissions. Each corpus runs through
the RPC gateway three times, with fresh state. The workflow repeats those runs
for the shared-code control, giving six measured runs in total.

Workflow inputs `users`, `rate_multiplier`, `outstanding`, `receipt_workers`,
and `repeats` override these defaults. The shell wrapper accepts the corresponding
`HACKATHON_USERS`, `HACKATHON_RATE_MULTIPLIER`, `HACKATHON_OUTSTANDING`,
`HACKATHON_RECEIPT_WORKERS`, and `HACKATHON_REPEATS` environment variables.
Use `users=100` and `rate_multiplier=1` for the earlier low-load corpus; the
standalone corpus builder retains these lower defaults for local use. The
multiplier applies before `--rate-divisor` and is saved in the manifest.

Reports show offered, submitted, admitted and observed-successful TX/s separately,
plus client drops and admitted transactions without observed receipts at each
stage boundary. Completion throughput includes receipts for earlier-stage
transactions. A plateau with missed arrivals or exhausted submission slots can
be a client limit; a run that keeps up with all offered traffic does not establish
maximum capacity. Inspect service metrics and receipt lag alongside throughput.

The benchmark implementation lives in `hogd/loadgen/hackathon`: the corpus builder,
contract fixtures, Python harness and reports, tests, and standalone Go replay tool.
The CI launcher stays in `scripts/ci`; the host schedule is `hogd/hackathon.toml`
in `thruputchain/benchmarks`.
The standalone `hackathon-replay` tool lives in `hogd/loadgen/hackathon/replay`.
Its `bootstrap` command supplies only the saved genesis configuration and ceremony
over chuckd's existing loadgen interface, keeping the internal work stream open
without supplying application transactions. The stock `bench coordinator_loadgen`
command runs consensus. The tool's `run` command submits all application setup,
deployments, calls, and authentication updates through the RPC gateway. Setup
batches must commit successfully before the measured arrival clock starts.
This requires no chuckd changes or submodule updates.

Run with the schedule’s CI services and gateway already built and their control
servers ready (the gateway build metadata is read from hog4):

```sh
export BUILD_DIR=/absolute/path/to/release
export WORK_DIR=/absolute/path/to/new-work-directory
scripts/ci/hackathon_bench.sh
```

For a local correctness smoke, build the normal service targets with
`scripts/build.sh`, build `chuckd.dev` and `scpd.dev` using the repository scripts,
and build the standalone replay tool and a smaller corpus:

```sh
GOWORK=off go -C hogd/loadgen/hackathon/replay build -o /tmp/codex-build/hackathon-replay .
python3 hogd/loadgen/hackathon/build_contracts.py --output /tmp/hackathon-artifacts --apps 5 --wallets 5
scripts/build.sh -d /tmp/codex-build -t Release \
  -x -DHACKATHON_ARTIFACT_DIR=/tmp/hackathon-artifacts hackathon_corpus
/tmp/codex-build/hogd/loadgen/hackathon/hackathon_corpus \
  --artifacts /tmp/hackathon-artifacts --out /tmp/hackathon-corpus \
  --apps 5 --users 10 --wallets 5 --stage-seconds 2 --warmup-seconds 1 --rate-divisor 100
python3 hogd/loadgen/hackathon/cluster.py --local --build /tmp/codex-build \
  --scpd /absolute/path/to/scpd.dev --gateway /absolute/path/to/hog-gateway \
  --gateway-sha256 <expected-sha256> --corpus /tmp/hackathon-corpus \
  --output /tmp/hackathon-results --repeats 1
```

The corpus builder requires the same installed Thruput CLI (0.42.0), Rust
compiler and cached Cargo dependencies as `built_contracts/build_risc.sh`.
It creates its build workspace beneath `--output`, never in the source tree.
Normal builds do not compile the synthetic corpus. `--shared-code 1` on the C++
generator selects the control; preserve the same seed and schedule options.
Local mode still runs coordinator/SCP and the individual services with exactly
one validator; it is a correctness smoke, not a capacity comparison with CI.
Ports match the single-validator CI setup, so they must be available locally.

Each `gateway-N` repeat directory retains service logs, `replay/results.jsonl`,
metric snapshots, generator resource use, `summary.json`, and `report.md`.
`replay/setup.jsonl` records application setup submissions through the gateway.
The full signed corpus remains in the input directory. Results distinguish
admission, execution outcomes, dependency-blocked work, missed arrivals, and unresolved
transactions. Receipt latency includes polling and indexer delay.
Service exits, setup faults, committed execution faults, and missing required
diagnostics fail the run; overload outcomes remain recorded benchmark data.

Lock wait/hold histograms, authentication timings, and sampled same-host
ingestion/block intervals are always enabled. Logging and measurement have a cost.
A single validator may not exercise validation RPCs, which the report marks as
unexercised. Block overlap is correlation: inspect auth duration/retries and
commit/scheduler lock wait distributions before attributing latency to locks.
No latency regression threshold or automatic recurring schedule is installed.

Focused checks:

```sh
HACKATHON_CORPUS_BINARY=/tmp/codex-build/hogd/loadgen/hackathon/hackathon_corpus \
HACKATHON_ARTIFACTS=/tmp/hackathon-artifacts \
python3 -m unittest discover -s hogd/loadgen/hackathon -p 'test_*.py'
GOWORK=off go -C hogd/loadgen/hackathon/replay test -race ./...
```
