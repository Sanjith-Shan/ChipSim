# Shared helpers for the boot-chain build scripts (sourced, not executed).
# shellcheck shell=bash

BOOT_REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=../scripts/versions.env
. "$BOOT_REPO_ROOT/scripts/versions.env"

export CHIPSIM_WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}
SRC=$CHIPSIM_WORK/src
BUILD=$CHIPSIM_WORK/build
OUT=$CHIPSIM_WORK/out
LOGS=$BUILD/logs
mkdir -p "$SRC" "$BUILD" "$OUT" "$LOGS"

# Parallelism and niceness: the build host is shared. Override with CHIPSIM_JOBS.
JOBS=${CHIPSIM_JOBS:-3}
NICE="nice -n ${CHIPSIM_NICE:-10}"
export CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}

if command -v ccache >/dev/null 2>&1; then
  CCACHE=ccache
else
  CCACHE=
fi

log() { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*" >&2; }
die() { log "ERROR: $*"; exit 1; }

# fetch <dir-name> <repo> <tag>: shallow clone of exactly <tag> into $SRC/<dir-name>.
# Idempotent: if the checkout is already at <tag>, does nothing; if it is at another tag,
# fetches the new tag shallowly and checks it out.
fetch() {
  local name=$1 repo=$2 tag=$3 dir=$SRC/$1
  if [ -d "$dir/.git" ]; then
    if [ "$(git -C "$dir" describe --tags --exact-match 2>/dev/null)" = "$tag" ] &&
       ! git -C "$dir" submodule status 2>/dev/null | grep -q '^-'; then
      return 0
    fi
    log "$name: switching to $tag"
    git -C "$dir" fetch --depth 1 origin "refs/tags/$tag:refs/tags/$tag"
    git -C "$dir" checkout -q --force "$tag"
  else
    log "$name: cloning $tag"
    rm -rf "$dir.tmp"
    git clone -q --depth 1 --branch "$tag" -c advice.detachedHead=false "$repo" "$dir.tmp"
    mv "$dir.tmp" "$dir"
  fi
  # Submodules (TF-A: contrib/dtc, contrib/libtl, ...), shallow, at the commits the tag pins.
  if [ -f "$dir/.gitmodules" ]; then
    git -C "$dir" submodule update --init --depth 1 --recursive -q
  fi
}
