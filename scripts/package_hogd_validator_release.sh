#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 2 || $# -gt 5 ]]; then
  echo "usage: $0 <build-dir> <output-dir> [flavor] [architecture] [cpu-profile]" >&2
  exit 1
fi

build_dir=$1
output_dir=$2
flavor=${3:-release}
architecture=${4:-x86_64}
cpu_profile=${5:-portable}
OBJCOPY=${OBJCOPY:-objcopy}
READELF=${READELF:-readelf}

case "$cpu_profile:$architecture:$flavor" in
portable:*) ;;
znver5:x86_64:release) ;;
*)
  echo "error: unsupported CPU profile/architecture/flavor" >&2
  exit 1
  ;;
esac

case "$architecture" in
x86_64 | arm64) ;;
*)
  echo "error: unsupported architecture: $architecture" >&2
  exit 1
  ;;
esac

case "$flavor" in
release)
  validator_package="hogd-validator-linux-$architecture"
  hog_devnode_package="hog-devnode-linux-$architecture"
  ;;
debug)
  validator_package="hogd-validator-debug-linux-$architecture"
  hog_devnode_package="hog-devnode-debug-linux-$architecture"
  ;;
*)
  echo "error: unsupported flavor: $flavor" >&2
  exit 1
  ;;
esac

if [[ "$cpu_profile" != portable ]]; then
  validator_package="$validator_package-$cpu_profile"
fi

# HOGD_MLDSA_NATIVE builds AVX2 ML-DSA verification into every daemon. It is
# for benchmarks only: every validator must run the portable code.
if grep -qx 'HOGD_MLDSA_NATIVE:BOOL=ON' "$build_dir/CMakeCache.txt" 2>/dev/null; then
  echo "error: $build_dir is configured with HOGD_MLDSA_NATIVE=ON (benchmarks only)" >&2
  exit 1
fi

copy_exec() {
  local src=$1
  local dest=$2

  if [[ ! -x "$src" ]]; then
    echo "error: missing executable: $src" >&2
    exit 1
  fi

  cp "$src" "$dest"
  chmod +x "$dest"
  "$OBJCOPY" --only-keep-debug "$dest" "$dest.debug"
  "$OBJCOPY" --strip-debug --add-gnu-debuglink="$dest.debug" "$dest"

  local notes build_id debug_dir
  notes=$(LC_ALL=C "$READELF" -n "$dest")
  build_id=$(awk '/Build ID:/ {print $3}' <<<"$notes")
  if [[ ! "$build_id" =~ ^[[:xdigit:]]{3,}$ ]]; then
    echo "error: missing or invalid GNU build-id: $dest" >&2
    exit 1
  fi
  debug_dir="${dest%/*}-debuginfo/usr/lib/debug/.build-id/${build_id:0:2}"
  mkdir -p "$debug_dir"
  mv "$dest.debug" "$debug_dir/${build_id:2}.debug"
}

copy_file() {
  local src=$1
  local dest=$2

  if [[ ! -f "$src" ]]; then
    echo "error: missing file: $src" >&2
    exit 1
  fi

  cp "$src" "$dest"
}

mkdir -p "$output_dir"
staging_dir=$(mktemp -d)
trap 'rm -rf "$staging_dir"' EXIT

validator_dir="$staging_dir/$validator_package"
hog_devnode_dir="$staging_dir/$hog_devnode_package"
mkdir -p "$validator_dir/contracts" "$hog_devnode_dir/contracts"

copy_exec "$build_dir/hogd/hog_db/hog-db" "$validator_dir/hog-db"
copy_exec "$build_dir/hogd/hog_exec/hog-exec" "$validator_dir/hog-exec"
copy_exec "$build_dir/hogd/hog_mempool/hog-mempool" "$validator_dir/hog-mempool"
copy_exec "$build_dir/hogd/hog_auth/hog-auth" "$validator_dir/hog-auth"
copy_exec "$build_dir/hogd/hog_event/hog-event" "$validator_dir/hog-event"
copy_exec "$build_dir/hogd/hog_indexer/hog-indexer" "$validator_dir/hog-indexer"
copy_exec "$build_dir/hogd/devnode/hog-devnode" "$validator_dir/hog-devnode"
copy_exec "$build_dir/hogd/devnode/hog-hosted-bootstrap" \
  "$validator_dir/hog-hosted-bootstrap"
copy_exec "$build_dir/hogd/devnode/hog-devnode" "$hog_devnode_dir/hog-devnode"
copy_file "$build_dir/built_contracts/genesis_root.rv32a" \
  "$validator_dir/contracts/genesis_root.rv32a"
copy_file "$build_dir/built_contracts/genesis_root.rv32a" \
  "$hog_devnode_dir/contracts/genesis_root.rv32a"

tar -C "$validator_dir" -czf "$output_dir/$validator_package.tar.gz" \
  contracts/genesis_root.rv32a \
  hog-auth \
  hog-db \
  hog-devnode \
  hog-event \
  hog-exec \
  hog-hosted-bootstrap \
  hog-indexer \
  hog-mempool

tar -C "$validator_dir-debuginfo" -czf "$output_dir/$validator_package-debuginfo.tar.gz" usr/lib/debug/.build-id

if [[ "$cpu_profile" != portable ]]; then
  exit 0
fi

tar -C "$hog_devnode_dir" -czf "$output_dir/$hog_devnode_package.tar.gz" \
  contracts/genesis_root.rv32a \
  hog-devnode

tar -C "$hog_devnode_dir-debuginfo" -czf "$output_dir/$hog_devnode_package-debuginfo.tar.gz" usr/lib/debug/.build-id
