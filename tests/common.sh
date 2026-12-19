SRC_BIN="${1:-./bin/src}"
SRC_BIN="$(cd "$(dirname "$SRC_BIN")" && pwd)/$(basename "$SRC_BIN")"

TMP_BASE="${TMPDIR:-/tmp}"
TMP_BASE="${TMP_BASE%/}"
TMP_ROOT="$(mktemp -d "$TMP_BASE/source-test-XXXXXX")"
trap 'rm -rf "$TMP_ROOT"' EXIT

fail() {
    printf "  FAIL: %s\n" "$1" >&2
    exit 1
}

assert_eq() {
    if [ "$1" != "$2" ]; then
        fail "$3 (got '$1', want '$2')"
    fi
}

assert_refused() {
    local label="$1" rc=0
    shift
    "$@" >/dev/null 2>&1 || rc=$?
    assert_eq "$rc" 128 "$label"
}

probe="$(cd "$TMP_ROOT" && "$SRC_BIN" doctor --json | python3 -c '
import json, sys
d = json.load(sys.stdin)
print(int(d["cow_supported"]), d["filesystem"])')"
read -r COW_SUPPORTED FS_TYPE <<< "$probe"
printf "Running %s on filesystem=%s cow_supported=%s\n" "$0" "$FS_TYPE" "$COW_SUPPORTED"

if [ "$COW_SUPPORTED" = "0" ]; then
    export SOURCE_ALLOW_COPY_FALLBACK=1
fi

export GIT_AUTHOR_NAME="Test Author"
export GIT_AUTHOR_EMAIL="test@example.invalid"
export GIT_COMMITTER_NAME="Test Author"
export GIT_COMMITTER_EMAIL="test@example.invalid"
