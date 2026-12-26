#!/usr/bin/env bash
set -euo pipefail

SCRIPT_REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"

fresh_index() {
    python3 -S - "$@" <<'PY'
import os, sys, time
stamp = int(time.time()) + 1
for index in sys.argv[1:]:
    os.utime(index, (stamp, stamp))
PY
}

assert_clean_worktree() {
    local wt="$1"
    local label="$2"
    local st
    st="$(git -C "$wt" status --porcelain)"
    if [ -n "$st" ]; then
        printf "Unexpected git status in %s:\n%s\n" "$wt" "$st" >&2
        fail "$label: dirty git status"
    fi
    git -C "$wt" fsck --no-progress >/dev/null 2>&1 || fail "$label: git fsck failed"
}

REPO="$TMP_ROOT/repo"
git init -q -b main "$REPO"

mkdir -p "$REPO/src/core"
printf "hello world\n" > "$REPO/README.md"
printf "int main(void) { return 0; }\n" > "$REPO/src/core/main.c"
git -C "$REPO" add -A
git -C "$REPO" commit -q -m "commit 1"

printf "final main v3\n" > "$REPO/src/core/main.c"
git -C "$REPO" add -A
git -C "$REPO" commit -q -m "commit 2"

printf "added in c3\n" > "$REPO/c3.txt"
printf "node_modules/\n" > "$REPO/.gitignore"
git -C "$REPO" add -A
git -C "$REPO" commit -q -m "commit 3"

OFFLINE="$TMP_ROOT/offline"
git -C "$REPO" worktree add -q --detach "$OFFLINE" HEAD
printf 'staged only\n' > "$OFFLINE/README.md"
git -C "$OFFLINE" add README.md
printf 'unstaged\n' > "$OFFLINE/README.md"
mv "$OFFLINE" "$TMP_ROOT/unmounted"
python3 -B "$SCRIPT_REPO_DIR/bench/bench.py" --repo "$REPO" --in-place --scratch "$TMP_ROOT" --src "$SRC_BIN" --runs 1 >/dev/null
mv "$TMP_ROOT/unmounted" "$OFFLINE"
assert_eq "$(git -C "$OFFLINE" show :README.md)" "staged only" "offline worktree index"
assert_eq "$(cat "$OFFLINE/README.md")" "unstaged" "offline working file"
FAIL_CREATOR="$TMP_ROOT/fail-creator.sh"
cat > "$FAIL_CREATOR" <<'SH'
#!/bin/sh
set -eu
if [ "$1" = doctor ]; then
    exec "$REAL_SRC" "$@"
fi
git worktree "$@"
dest="$4"
rm "$dest/.git"
: > "${0}.interrupted"
exit 1
SH
chmod +x "$FAIL_CREATOR"
BEFORE_WT="$(git -C "$REPO" worktree list --porcelain)"
mv "$OFFLINE" "$TMP_ROOT/unmounted"
if REAL_SRC="$SRC_BIN" python3 -B "$SCRIPT_REPO_DIR/bench/bench.py" --repo "$REPO" --in-place --scratch "$TMP_ROOT" --src "$FAIL_CREATOR" --runs 1 >/dev/null 2>&1; then
  fail "in-place benchmark should fail when creator exits nonzero"
fi
[ -f "$FAIL_CREATOR.interrupted" ] || fail "creator never interrupted a registered checkout"
mv "$TMP_ROOT/unmounted" "$OFFLINE"
AFTER_WT="$(git -C "$REPO" worktree list --porcelain)"
assert_eq "$AFTER_WT" "$BEFORE_WT" "worktree registrations after failed creator"
assert_eq "$(git -C "$OFFLINE" show :README.md)" "staged only" "offline worktree index after failed creator"
assert_eq "$(cat "$OFFLINE/README.md")" "unstaged" "offline working file after failed creator"
git -C "$REPO" worktree remove --force "$OFFLINE"

git -C "$REPO" gc --quiet
git -C "$REPO" multi-pack-index write
expected_tree="$(git -C "$REPO" rev-parse HEAD~1^{tree})"
git clone -q --shared "$REPO" "$TMP_ROOT/alternate"
git clone -q --shared "$TMP_ROOT/alternate" "$TMP_ROOT/alternate-clone"
"$SRC_BIN" -C "$TMP_ROOT/alternate-clone" add -q -d "$TMP_ROOT/shared" HEAD~1
assert_eq "$(git -C "$TMP_ROOT/shared" write-tree)" "$expected_tree" "alternate object store"
git -C "$TMP_ROOT/alternate-clone" replace HEAD HEAD~1
for storage in loose packed; do
    if [ "$storage" = packed ]; then
        git -C "$TMP_ROOT/alternate-clone" pack-refs --all --prune
    fi
    "$SRC_BIN" -C "$TMP_ROOT/alternate-clone" add -q -d "$TMP_ROOT/replaced-$storage" HEAD
    assert_eq "$(git -C "$TMP_ROOT/replaced-$storage" write-tree)" "$expected_tree" "ignored $storage replacement"
done

fresh_index "$REPO/.git/index"
(cd "$REPO" && "$SRC_BIN" add -q "$TMP_ROOT/wt_head")
assert_eq "$(git -C "$TMP_ROOT/wt_head" write-tree)" "$(git -C "$REPO" rev-parse HEAD^{tree})" "HEAD write-tree"

JSON_PREV="$(cd "$REPO" && "$SRC_BIN" add --json -d "$TMP_ROOT/wt_prev" HEAD~1)"
python3 - "$JSON_PREV" "$(git -C "$TMP_ROOT/wt_prev" rev-parse HEAD)" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["checkout"] == {"head": sys.argv[2], "algorithm": "sha1"}, d
PY

git -C "$REPO" branch feat-prev2 HEAD~2
if (cd "$REPO" && "$SRC_BIN" add -b feat-prev2 "$TMP_ROOT/wt_dup_branch" HEAD 2>/dev/null); then
    fail "04 duplicate -b should fail"
fi
assert_eq "$(git -C "$REPO" rev-parse feat-prev2)" "$(git -C "$REPO" rev-parse HEAD~2)" "duplicate -b reset existing branch"

if (cd "$REPO" && "$SRC_BIN" add "$TMP_ROOT/wt_main_fail" main 2>/dev/null); then
    fail "06 checking out already-used branch without -f should fail"
fi

printf "DIRTY UNCOMMITTED SECRET\n" > "$REPO/README.md"
printf "untracked leak test\n" > "$REPO/untracked.tmp"
mkdir -p "$REPO/node_modules/pkg"
printf "module.exports = 42;\n" > "$REPO/node_modules/pkg/index.js"
printf "staged edit\n" > "$REPO/c3.txt"
git -C "$REPO" add c3.txt
(cd "$REPO" && "$SRC_BIN" add -q -d "$TMP_ROOT/wt_dirty_iso" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_dirty_iso" "dirty isolation"
assert_eq "$(cat "$TMP_ROOT/wt_dirty_iso/README.md")" "hello world" "dirty tracked file did not leak"
assert_eq "$(cat "$TMP_ROOT/wt_dirty_iso/c3.txt")" "added in c3" "staged edit did not leak"
[ ! -e "$TMP_ROOT/wt_dirty_iso/untracked.tmp" ] || fail "untracked file leaked"
[ ! -e "$TMP_ROOT/wt_dirty_iso/node_modules" ] || fail "ignored dir leaked without --include"
git -C "$REPO" reset -q HEAD c3.txt
git -C "$REPO" checkout -q -- README.md c3.txt
rm -f "$REPO/untracked.tmp"

printf "node_modules/\n" > "$REPO/.worktreeinclude"
(cd "$REPO" && "$SRC_BIN" add -q -d --no-include "$TMP_ROOT/wt_inc_no" HEAD)
[ ! -e "$TMP_ROOT/wt_inc_no/node_modules" ] || fail "--no-include should disable auto-include"
git -C "$REPO" config source.autoInclude false
(cd "$REPO" && "$SRC_BIN" add -q -d "$TMP_ROOT/wt_inc_cfg_off" HEAD)
[ ! -e "$TMP_ROOT/wt_inc_cfg_off/node_modules" ] || fail "source.autoInclude=false should disable auto-include"
git -C "$REPO" config --unset source.autoInclude
(cd "$REPO" && GIT_CONFIG_PARAMETERS="'source.autoInclude=false'" "$SRC_BIN" add -q -d "$TMP_ROOT/wt_inc_env_off" HEAD)
[ ! -e "$TMP_ROOT/wt_inc_env_off/node_modules" ] || fail "quoted source.autoInclude=false should disable auto-include"
assert_refused "GIT_CONFIG_COUNT without GIT_CONFIG_VALUE_0" env -u GIT_CONFIG_VALUE_0 GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=source.autoInclude "$SRC_BIN" -C "$REPO" add -q -d "$TMP_ROOT/wt_cnt_noval" HEAD
cp "$REPO/.git/config" "$TMP_ROOT/config.orig"
for header in '[core' '[core ]' '[remote "x"'; do
    printf '%s\n' "$header" >> "$REPO/.git/config"
    assert_refused "malformed config header $header" "$SRC_BIN" -C "$REPO" add -q -d "$TMP_ROOT/wt_bad_header" HEAD
    cp "$TMP_ROOT/config.orig" "$REPO/.git/config"
done
rm -rf "$REPO/node_modules" "$REPO/.worktreeinclude"

mkdir -p "$REPO/.custom-hooks"
HOOK_LOG="$TMP_ROOT/hook.log"
cat > "$REPO/.custom-hooks/post-checkout" <<EOF
#!/bin/sh
printf "%s %s %s %s\n" "\$1" "\$2" "\$3" "\$(pwd)" > "$HOOK_LOG"
EOF
chmod +x "$REPO/.custom-hooks/post-checkout"
git -C "$REPO" config core.hooksPath .custom-hooks
(cd "$REPO" && "$SRC_BIN" add -q -d "$TMP_ROOT/wt_hook" HEAD)
[ -f "$HOOK_LOG" ] || fail "post-checkout hook did not run"
grep -q "$(git -C "$REPO" rev-parse HEAD) 1" "$HOOK_LOG" || fail "post-checkout hook args mismatch"
rm "$HOOK_LOG"
GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.hooksPath GIT_CONFIG_VALUE_0= "$SRC_BIN" -C "$REPO" add -q -d "$TMP_ROOT/wt_hook_empty" HEAD
[ ! -e "$HOOK_LOG" ] || fail "empty hooksPath ran the superseded hook"
git -C "$REPO" config --unset core.hooksPath
rm -rf "$REPO/.custom-hooks"

REPO_SUB="$TMP_ROOT/repo_sub"
git init -q -b main "$REPO_SUB"
git -C "$REPO_SUB" -c protocol.file.allow=always submodule add -q "$REPO" libs/sub
git -C "$REPO_SUB" commit -q -m "add submodule"
fresh_index "$REPO_SUB/.git/index"
(cd "$REPO_SUB" && "$SRC_BIN" add -q -d "$TMP_ROOT/wt_sub" HEAD)
git -C "$REPO_SUB" worktree add -q -d "$TMP_ROOT/ref_sub" HEAD
assert_eq "$(git -C "$TMP_ROOT/wt_sub" ls-files -s libs/sub)" "$(git -C "$TMP_ROOT/ref_sub" ls-files -s libs/sub)" "gitlink index mode and oid"

REPO_SPARSE="$TMP_ROOT/repo_sparse"
mkdir -p "$REPO_SPARSE/a/sub" "$REPO_SPARSE/b/sub"
git -C "$REPO_SPARSE" init -b main -q
printf "a1\n" > "$REPO_SPARSE/a/sub/f1.txt"
printf "b1\n" > "$REPO_SPARSE/b/sub/f2.txt"
git -C "$REPO_SPARSE" add -A
git -C "$REPO_SPARSE" commit -q -m "sparse init"
git -C "$REPO_SPARSE" sparse-checkout init --cone
git -C "$REPO_SPARSE" sparse-checkout set a
fresh_index "$REPO_SPARSE/.git/index"
(cd "$REPO_SPARSE" && "$SRC_BIN" add -q -d "$TMP_ROOT/wt_sparse_cone" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_sparse_cone" "sparse cone"
[ ! -e "$TMP_ROOT/wt_sparse_cone/b/sub/f2.txt" ] || fail "sparse cone leaked b/sub/f2.txt"
git -C "$TMP_ROOT/wt_sparse_cone" ls-files -v | grep -q "^S b/sub/f2.txt$" || fail "sparse skip-worktree flag missing"

REPO_LOCAL="$TMP_ROOT/local-filters"
git init -q -b main "$REPO_LOCAL"
git -C "$REPO_LOCAL" config filter.lower.clean 'tr A-Z a-z'
mkdir -p "$REPO_LOCAL/sub/deep"
printf 'file filter=lower\n' > "$REPO_LOCAL/sub/.gitattributes"
printf 'HELLO\n' > "$REPO_LOCAL/sub/deep/file"
touch -t 202001010000 "$REPO_LOCAL/sub/deep/file"
git -C "$REPO_LOCAL" add sub/deep/file
git -C "$REPO_LOCAL" commit -qm clean
"$SRC_BIN" -C "$REPO_LOCAL" add -q -d "$TMP_ROOT/local-copy" HEAD
assert_eq "$(cat "$TMP_ROOT/local-copy/sub/deep/file")" hello "untracked filter copied donor bytes instead of the committed blob"
rm "$REPO_LOCAL/sub/.gitattributes"
git -C "$REPO_LOCAL" config core.autocrlf input
"$SRC_BIN" -C "$REPO_LOCAL" add -q -d "$TMP_ROOT/removed-rule" HEAD
assert_eq "$(cat "$TMP_ROOT/removed-rule/sub/deep/file")" hello "removed filter copied stale donor bytes"

REPO_SMUDGE="$TMP_ROOT/checkout-filter"
git init -q -b main "$REPO_SMUDGE"
git -C "$REPO_SMUDGE" config filter.local.smudge 'sed s/prod/test/'
printf 'prod\n' > "$REPO_SMUDGE/env"
git -C "$REPO_SMUDGE" add env
git -C "$REPO_SMUDGE" commit -qm base
printf 'env filter=local\n' > "$REPO_SMUDGE/.gitattributes"
rm "$REPO_SMUDGE/env"
git -C "$REPO_SMUDGE" checkout-index -u env
rm "$REPO_SMUDGE/.gitattributes"
assert_eq "$(cat "$REPO_SMUDGE/env")" test "local checkout rule did not run"
fresh_index "$REPO_SMUDGE/.git/index"
"$SRC_BIN" -C "$REPO_SMUDGE" add -q -d "$TMP_ROOT/smudge-result" HEAD
assert_eq "$(cat "$TMP_ROOT/smudge-result/env")" prod "checkout reused previously filtered bytes"

RETRY="$TMP_ROOT/reset-failure"
git init -q -b main "$RETRY"
git -C "$RETRY" commit --allow-empty -qm base
printf '*.dat filter=required\n' > "$RETRY/.gitattributes"
printf 'data\n' > "$RETRY/f.dat"
git -C "$RETRY" add .
git -C "$RETRY" commit -qm target
git -C "$RETRY" commit -q --allow-empty -m tip
git -C "$RETRY" branch retry
git -C "$RETRY" config filter.required.smudge false
git -C "$RETRY" config filter.required.required true
if "$SRC_BIN" -C "$RETRY" add -q -B retry "$TMP_ROOT/retried" retry~1 2>/dev/null; then
    fail "required filter failure checked out another revision"
fi
assert_eq "$(git -C "$RETRY" rev-parse retry)" "$(git -C "$RETRY" rev-parse main~1)" "branch reset twice"
[ ! -e "$TMP_ROOT/retried" ] || fail "required filter left a partial worktree"
git -C "$RETRY" config filter.required.smudge 'if mkdir "$ONCE"; then git update-ref refs/heads/raced main; exit 1; fi; cat'
if ONCE="$TMP_ROOT/advanced" "$SRC_BIN" -C "$RETRY" add -q -B raced "$TMP_ROOT/raced" main~1 2>/dev/null; then
    fail "retried -B after concurrent branch update"
fi
assert_eq "$(git -C "$RETRY" rev-parse raced)" "$(git -C "$RETRY" rev-parse main)" "fallback reset a concurrent branch update"
for branch in moved unchanged; do
    filter='kill -TERM "$ADD_PID" && cat'
    if [ "$branch" = moved ]; then
        filter='git update-ref -m advanced refs/heads/moved main && '"$filter"
    fi
    git -C "$RETRY" config filter.required.smudge "$filter"
    rc=0
    sh -c 'export ADD_PID=$$; exec "$@"' sh "$SRC_BIN" -C "$RETRY" add -q -b "$branch" "$TMP_ROOT/cancelled" main~1 || rc=$?
    assert_eq "$rc" 143 "SIGTERM during attribute checkout"
    [ ! -e "$TMP_ROOT/cancelled" ] && [ ! -e "$RETRY/.git/worktrees/cancelled" ] || fail "partial checkout after SIGTERM"
done
assert_eq "$(git -C "$RETRY" rev-parse moved)" "$(git -C "$RETRY" rev-parse main)" "rollback lost branch update"
assert_eq "$(git -C "$RETRY" reflog show -1 --format=%gs moved)" advanced "rollback lost reflog"
if git -C "$RETRY" show-ref --verify --quiet refs/heads/unchanged; then
    fail "rollback left the new branch"
fi

REPO_SHA256="$TMP_ROOT/repo_sha256"
mkdir -p "$REPO_SHA256"
git -C "$REPO_SHA256" init --object-format=sha256 -b main -q
printf "sha256 content\n" > "$REPO_SHA256/s.txt"
git -C "$REPO_SHA256" add s.txt
git -C "$REPO_SHA256" commit -q -m "sha256 init"
fresh_index "$REPO_SHA256/.git/index"
JSON_SHA256="$("$SRC_BIN" -C "$REPO_SHA256" add --json -d "$TMP_ROOT/wt_sha256" HEAD)"
python3 - "$JSON_SHA256" "$(git -C "$TMP_ROOT/wt_sha256" rev-parse HEAD)" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["checkout"] == {"head": sys.argv[2], "algorithm": "sha256"}, d
PY
"$SRC_BIN" -C "$REPO_SHA256" add --json --orphan -b orphan-br "$TMP_ROOT/wt_sha256_orphan" |
    python3 -c 'import json, sys; d = json.load(sys.stdin); assert d["ok"] and d["commit"] == "0" * 64 and "checkout" not in d, d'

python3 - "$SRC_BIN" "$TMP_ROOT" <<'PY'
import fcntl, os, pathlib, subprocess, sys

binary, root = sys.argv[1:]
repo = pathlib.Path(root) / "prune"
subprocess.run(["git", "init", "-q", repo], check=True)
common = repo / ".git"
admins = common / "worktrees"

def prune(*args):
    subprocess.run([binary, "-C", repo, "prune", *args], check=True)

for name, reason in {"empty": b"", "user": b"on removable drive", "prefix": b"initializing build",
                     "nul": b"initializing\0extra", "existing": b"initializing",
                     "spaces": b" initializing ", "incomplete": b"initializing\n",
                     "fresh": b"initializing", "old": b"initializing\n"}.items():
    admin = admins / name
    admin.mkdir(parents=True)
    if name != "incomplete":
        (admin / "gitdir").write_text(str(repo / name / ".git") + "\n")
    lock = admin / "locked"
    lock.write_bytes(reason)
    if name not in {"fresh", "incomplete"}:
        os.utime(lock, (1, 1))
(repo / "existing").mkdir()
for name in ("linked", "damaged"):
    admin = admins / name
    admin.mkdir()
    (admin / "locked").write_bytes(b"initializing\n")
(admins / "linked" / "gitdir").symlink_to("missing")
(admins / "damaged" / "index").write_bytes(b"staged")
(admins / "linklock").mkdir()
(admins / "linklock" / "locked").symlink_to("../damaged/locked")
with (common / "source-worktree.lock").open("w") as guard:
    fcntl.flock(guard, fcntl.LOCK_EX)
    prune("--expire=now")
    assert (admins / "old").exists()
for expiry in ("never", "false"):
    prune("--expire=" + expiry)
    assert (admins / "old" / "locked").exists(), expiry
incomplete = admins / "incomplete"
prune()
assert (incomplete / "locked").read_bytes() == b"initializing\n"
assert not (admins / "old").exists()
os.utime(incomplete / "locked", (1, 1))
prune("-n")
assert incomplete.exists()
prune()
assert not incomplete.exists()
assert (admins / "fresh" / "locked").exists()
prune("--expire=now")
assert {p.name for p in admins.iterdir()} == {"empty", "user", "prefix", "nul", "spaces", "existing", "linked", "damaged", "linklock"}
assert all((p / "locked").exists() for p in admins.iterdir())
PY

if git lfs version >/dev/null 2>&1; then
    (
        EDGE="$TMP_ROOT/edge"
        git clone -q --no-local "$REPO" "$EDGE"
        cd "$EDGE"
        git lfs install --local >/dev/null
        git lfs track '*.lfs' >/dev/null
        echo 'offline lfs payload' > asset.lfs
        git add .gitattributes asset.lfs
        git commit -qm lfs
        git branch filtered-tip
        git rm -q .gitattributes
        git commit -qm unfiltered
        git checkout -q filtered-tip
        git show HEAD:asset.lfs > ../expected-pointer
        "$SRC_BIN" add -q -d ../unfiltered main
        cmp ../expected-pointer ../unfiltered/asset.lfs
        echo modified > asset.lfs
        "$SRC_BIN" add -q -d ../lfs-dirty HEAD
        assert_eq "$(cat "../lfs-dirty/asset.lfs")" 'offline lfs payload' "LFS dirty donor"
        assert_clean_worktree "../lfs-dirty" "LFS dirty donor"
        GIT_LFS_SKIP_SMUDGE=1 "$SRC_BIN" add -q -d ../skip-smudge HEAD
        git show HEAD:asset.lfs | cmp - ../skip-smudge/asset.lfs
    )
fi

(
    WT_ADD_HELP="$(git -C "$REPO" worktree add -h 2>&1 || true)"
    if printf '%s\n' "$WT_ADD_HELP" | grep -qE -- "--(\[no-\])?relative-paths"; then
        (cd "$REPO" && "$SRC_BIN" add -q -d --relative-paths "$TMP_ROOT/wt_rel" HEAD)
        cd "$TMP_ROOT/wt_rel/src"
    else
        (cd "$REPO" && "$SRC_BIN" add -q -d "$TMP_ROOT/wt_linked" HEAD)
        cd "$TMP_ROOT/wt_linked/src"
    fi
    git checkout -q --detach HEAD~1
    mkdir -p "$TMP_ROOT/physical/child" "$TMP_ROOT/empty-dir"
    ln -s "$TMP_ROOT/physical/child" "$TMP_ROOT/alias"
    ln -s "$TMP_ROOT/empty-dir" "$TMP_ROOT/leaf"
    for dest in ../../alias/../physical-wt ../../alias/child-wt ../../leaf; do
        git worktree add -q -d "$dest" HEAD~1
        git worktree list --porcelain > "$TMP_ROOT/expected-list"
        git worktree remove "$dest"
        mkdir -p "$TMP_ROOT/empty-dir"
        "$SRC_BIN" add -q -d "$dest" HEAD~1
        git worktree list --porcelain | cmp - "$TMP_ROOT/expected-list"
        assert_eq "$(git -C "$dest" rev-parse --path-format=absolute --git-common-dir)" "$(git -C "$REPO" rev-parse --path-format=absolute --git-common-dir)" "linked common directory"
        assert_clean_worktree "$dest" "linked caller $dest"
        git worktree remove "$dest"
    done
)

(
    cd "$TMP_ROOT"
    git clone -q "$REPO" swarm
    cd swarm
    for i in {1..16}; do
        git worktree add -qb "branch-$i" "../worker-$i/shared" HEAD
    done
    git worktree list --porcelain > ../native-list
    for i in {1..16}; do
        git worktree remove "../worker-$i/shared"
        git branch -D "branch-$i" >/dev/null
    done
    pids=()
    for i in {1..16}; do
        "$SRC_BIN" add -q -b "branch-$i" "../worker-$i/shared" HEAD &
        pids+=("$!")
    done
    for pid in "${pids[@]}"; do wait "$pid"; done
    git worktree list --porcelain | cmp - ../native-list
    for i in {1..16}; do
        assert_clean_worktree "../worker-$i/shared" "worker $i"
    done
)

BARE="$TMP_ROOT/bare.git"
git clone -q --bare "$REPO" "$BARE"
"$SRC_BIN" -C "$BARE" add -q -d "$TMP_ROOT/wt_bare_nodonor" HEAD
printf "node_modules/\n" > "$TMP_ROOT/wt_bare_nodonor/.worktreeinclude"
mkdir -p "$TMP_ROOT/wt_bare_nodonor/node_modules/pkg"
printf "donor-only\n" > "$TMP_ROOT/wt_bare_nodonor/node_modules/pkg/a.js"
fresh_index "$BARE/worktrees/wt_bare_nodonor/index"
"$SRC_BIN" -C "$BARE" add -q -d "$TMP_ROOT/wt_bare_cow" HEAD
[ ! -e "$TMP_ROOT/wt_bare_cow/node_modules" ] || fail "bare repo must never read .worktreeinclude from linked donor"

"$SRC_BIN" -C "$BARE" add -q "$TMP_ROOT/wt_bare_main" main
if "$SRC_BIN" -C "$BARE" add "$TMP_ROOT/wt_bare_main_dup" main 2>/dev/null; then
    fail "bare repo must refuse checking out branch already used by linked worktree"
fi

REPO_INC="$TMP_ROOT/repo_inc"
mkdir -p "$REPO_INC/packages/secret" "$REPO_INC/packages/deep/sub"
git -C "$REPO_INC" init -b main -q
cat > "$REPO_INC/.gitignore" <<'EOF'
node_modules/
**/.env.local
cache/
EOF
printf "tracked in c1\n" > "$REPO_INC/tracked_only_c1.env.local"
git -C "$REPO_INC" add -f .gitignore tracked_only_c1.env.local
git -C "$REPO_INC" commit -q -m "inc c1"

git -C "$REPO_INC" rm -q tracked_only_c1.env.local
printf "tracked_only_c1.env.local\n" >> "$REPO_INC/.gitignore"
cat > "$REPO_INC/.worktreeinclude" <<'EOF'
node_modules/
**/.env.local
!packages/secret/.env.local
!node_modules/skip.txt
cache/
tracked_only_c1.env.local
untracked_not_ignored.txt
.git
EOF
git -C "$REPO_INC" add .gitignore .worktreeinclude
git -C "$REPO_INC" commit -q -m "inc c2"

mkdir -p "$REPO_INC/node_modules/pkg"
mkdir -p "$REPO_INC/cache/nested_repo/.git" "$REPO_INC/cache/nested_wt"
git init --bare -q "$REPO_INC/cache/nested.git"
printf "root nm\n" > "$REPO_INC/node_modules/pkg/a.js"
printf "skip me\n" > "$REPO_INC/node_modules/skip.txt"
printf "deep env\n" > "$REPO_INC/packages/deep/sub/.env.local"
printf "secret env\n" > "$REPO_INC/packages/secret/.env.local"
printf "ignored in c2\n" > "$REPO_INC/tracked_only_c1.env.local"
printf "not ignored\n" > "$REPO_INC/untracked_not_ignored.txt"
printf "nested git content\n" > "$REPO_INC/cache/nested_repo/inside.txt"
printf "gitdir: /tmp/fake\n" > "$REPO_INC/cache/nested_wt/.git"
printf "nested wt content\n" > "$REPO_INC/cache/nested_wt/inside.txt"
printf "cache ok\n" > "$REPO_INC/cache/ok.txt"
ln -s "/etc/passwd" "$REPO_INC/cache/bad_abs_link"
ln -s "../../../etc/passwd" "$REPO_INC/cache/bad_rel_link"
mkfifo "$REPO_INC/cache/test_fifo"
python3 - "$REPO_INC/cache/test_sock" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(sys.argv[1])
s.close()
PY

fresh_index "$REPO_INC/.git/index"

"$SRC_BIN" -C "$REPO_INC" add -q -d "$TMP_ROOT/wt_inc_hard" HEAD
assert_clean_worktree "$TMP_ROOT/wt_inc_hard" "hardened recursive include"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/node_modules/pkg/a.js")" "root nm" "root node_modules cloned"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/packages/deep/sub/.env.local")" "deep env" "nested **/.env.local with missing parent dirs cloned"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/cache/ok.txt")" "cache ok" "cache/ normal file cloned"
[ ! -e "$TMP_ROOT/wt_inc_hard/node_modules/skip.txt" ] || fail "!node_modules/skip.txt negation violated"
[ ! -e "$TMP_ROOT/wt_inc_hard/packages/secret/.env.local" ] || fail "!packages/secret/.env.local negation violated"
[ ! -e "$TMP_ROOT/wt_inc_hard/untracked_not_ignored.txt" ] || fail "non-ignored untracked file must not be cloned"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/nested_repo" ] || fail "nested git repo must be skipped"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/nested.git" ] || fail "nested bare repo must be skipped by .worktreeinclude"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/nested_wt" ] || fail "nested worktree must be skipped"
[ ! -L "$TMP_ROOT/wt_inc_hard/cache/bad_abs_link" ] && [ ! -e "$TMP_ROOT/wt_inc_hard/cache/bad_abs_link" ] || fail "absolute escaping symlink must be blocked"
[ ! -L "$TMP_ROOT/wt_inc_hard/cache/bad_rel_link" ] && [ ! -e "$TMP_ROOT/wt_inc_hard/cache/bad_rel_link" ] || fail "relative escaping symlink must be blocked"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/test_fifo" ] || fail "FIFO must be skipped"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/test_sock" ] || fail "socket must be skipped"

"$SRC_BIN" -C "$REPO_INC" add -q -d "$TMP_ROOT/wt_inc_c1" HEAD~1
assert_clean_worktree "$TMP_ROOT/wt_inc_c1" "include does not overwrite dest-tracked file"
assert_eq "$(cat "$TMP_ROOT/wt_inc_c1/tracked_only_c1.env.local")" "tracked in c1" "dest tracked file preserved"

REPO_BR="$TMP_ROOT/repo_br"
git init -q -b main "$REPO_BR"
printf "v1\n" > "$REPO_BR/a.txt"
git -C "$REPO_BR" add a.txt
git -C "$REPO_BR" commit -q -m "c1"
printf "v2\n" > "$REPO_BR/a.txt"
git -C "$REPO_BR" add a.txt
git -C "$REPO_BR" commit -q -m "c2"
MAIN_BEFORE="$(git -C "$REPO_BR" rev-parse main)"
if "$SRC_BIN" -C "$REPO_BR" add -q -f -B main "$TMP_ROOT/wt_fb_active" HEAD~1 2>/dev/null; then
    fail "-f -B must refuse resetting a branch checked out in another worktree"
fi
assert_eq "$(git -C "$REPO_BR" rev-parse main)" "$MAIN_BEFORE" "main ref unchanged after refused -f -B"

if [ "$REPO_BR/.git/refs/heads/main" -ef "$REPO_BR/.git/refs/heads/Main" ]; then
    for storage in loose packed; do
        if [ "$storage" = packed ]; then
            git -C "$REPO_BR" pack-refs --all --prune
        fi
        if "$SRC_BIN" -C "$REPO_BR" add -q -B Main "$TMP_ROOT/wt_case_alias" HEAD~1 2>/dev/null; then
            fail "reset through an alias of the active $storage branch"
        fi
        assert_eq "$(git -C "$REPO_BR" rev-parse HEAD)" "$MAIN_BEFORE" "active branch moved through alias"
    done
fi

git -C "$REPO_BR" branch hid HEAD
"$SRC_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/.hidden_wt" hid
if "$SRC_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_hid_dup" hid 2>/dev/null; then
    fail "must refuse checking out branch already used by hidden dot-prefixed worktree"
fi
HID_HEAD="$(git -C "$TMP_ROOT/.hidden_wt" rev-parse --absolute-git-dir)/HEAD"
HID_BEFORE="$(git -C "$REPO_BR" rev-parse hid)"
ln -sf refs/heads/hid "$HID_HEAD"
assert_refused "branch held by a symlink HEAD" "$SRC_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_hid_link" hid
assert_refused "reset of a branch held by a symlink HEAD" "$SRC_BIN" -C "$REPO_BR" add -q -B hid "$TMP_ROOT/wt_hid_link" HEAD~1
assert_eq "$(git -C "$REPO_BR" rev-parse hid)" "$HID_BEFORE" "held branch moved"
rm "$HID_HEAD"
printf 'ref: refs/heads/hid\n' > "$HID_HEAD"
git -C "$REPO_BR" branch rebb HEAD
mkdir -p "$REPO_BR/.git/rebase-merge"
printf "refs/heads/rebb\n" > "$REPO_BR/.git/rebase-merge/head-name"
if "$SRC_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_rebb_dup" rebb 2>/dev/null; then
    fail "must refuse checking out branch under active rebase"
fi
rm -rf "$REPO_BR/.git/rebase-merge"

git -C "$REPO_BR" branch race_b HEAD
"$SRC_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_race_1" race_b >/dev/null 2>&1 &
PID_R1=$!
"$SRC_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_race_2" race_b >/dev/null 2>&1 &
PID_R2=$!
RC_R1=0; wait "$PID_R1" || RC_R1=$?
RC_R2=0; wait "$PID_R2" || RC_R2=$?
if [ "$RC_R1" -eq 0 ] && [ "$RC_R2" -eq 0 ]; then
    fail "parallel src add for the same branch must not both succeed"
fi
if [ "$RC_R1" -ne 0 ] && [ "$RC_R2" -ne 0 ]; then
    fail "one of the parallel src add calls must succeed (rc1=$RC_R1 rc2=$RC_R2)"
fi

"$SRC_BIN" -C "$REPO_BR" add -q --lock --reason "keep-slot" -d "$TMP_ROOT/wt_miss_lock" HEAD
rm -rf "$TMP_ROOT/wt_miss_lock"
if "$SRC_BIN" -C "$REPO_BR" add -q -d "$TMP_ROOT/wt_miss_lock" HEAD 2>/dev/null; then
    fail "must refuse re-registering missing-but-locked worktree"
fi
if "$SRC_BIN" -C "$REPO_BR" add -q -f -d "$TMP_ROOT/wt_miss_lock" HEAD 2>/dev/null; then
    fail "single -f must refuse re-registering missing-but-locked worktree"
fi

git -C "$REPO_BR" branch df_feat/review HEAD
git -C "$REPO_BR" pack-refs --all --prune
if "$SRC_BIN" -C "$REPO_BR" add -q -b df_feat "$TMP_ROOT/wt_df_conflict" HEAD 2>/dev/null; then
    fail "must reject branch colliding D/F with packed ref"
fi

REPO_DEL="$TMP_ROOT/repo_del_fail"
git init -q -b main "$REPO_DEL"
printf "ok\n" > "$REPO_DEL/ok.txt"
git -C "$REPO_DEL" add ok.txt
git -C "$REPO_DEL" commit -q -m "c1"
printf "missing-blob\n" > "$REPO_DEL/bad.txt"
git -C "$REPO_DEL" add bad.txt
git -C "$REPO_DEL" commit -q -m "c2"
BAD_BLOB="$(git -C "$REPO_DEL" rev-parse HEAD:bad.txt)"
rm -f "$REPO_DEL/bad.txt"
rm -f "$REPO_DEL/.git/objects/${BAD_BLOB:0:2}/${BAD_BLOB:2}"
git -C "$REPO_DEL" config worktree.useRelativePaths true
if "$SRC_BIN" -C "$REPO_DEL" add -q -b orphan_branch "$TMP_ROOT/wt_del_fail" HEAD 2>/dev/null; then
    fail "materialization with missing ODB blob must fail"
fi
if git -C "$REPO_DEL" show-ref --verify --quiet refs/heads/orphan_branch; then
    fail "failed materialization after delegated registration leaked branch orphan_branch"
fi
if [ -d "$REPO_DEL/.git/worktrees" ] && [ -n "$(ls -A "$REPO_DEL/.git/worktrees" 2>/dev/null)" ]; then
    fail "failed materialization after delegated registration leaked worktree admin dir"
fi
[ ! -e "$TMP_ROOT/wt_del_fail" ] || fail "failed materialization leaked destination dir"

REPO_WC2="$TMP_ROOT/repo_wc2"
git init -q -b main "$REPO_WC2"
printf "wc2\n" > "$REPO_WC2/f.txt"
git -C "$REPO_WC2" add f.txt
git -C "$REPO_WC2" commit -q -m "init"
git -C "$REPO_WC2" config extensions.worktreeConfig true
git -C "$REPO_WC2" config --worktree core.worktree "$REPO_WC2"
LONG_REASON="$(python3 -c 'print("R"*1200)')"
"$SRC_BIN" -C "$REPO_WC2" add -q --lock --reason "$LONG_REASON" -d "$TMP_ROOT/wt_wc2" HEAD
if git -C "$TMP_ROOT/wt_wc2" config --worktree --get core.worktree >/dev/null 2>&1; then
    fail "core.worktree must be stripped when copying config.worktree"
fi
LOCK_FILE_LONG="$(find "$REPO_WC2/.git/worktrees" -name locked | head -n1)"
python3 - "$LOCK_FILE_LONG" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
assert data == b"R" * 1200 + b"\n", (len(data), data[:16], data[-16:])
PY

REPO_CTIME="$TMP_ROOT/repo_ctime"
git init -q -b main "$REPO_CTIME"
git -C "$REPO_CTIME" config core.trustctime false
printf 'clean\n' > "$REPO_CTIME/file"
touch -t 200101010000 "$REPO_CTIME/file"
git -C "$REPO_CTIME" add file
git -C "$REPO_CTIME" commit -q -m "clean"
fresh_index "$REPO_CTIME/.git/index"
printf 'dirty\n' > "$REPO_CTIME/file"
touch -t 200101010000 "$REPO_CTIME/file"
"$SRC_BIN" -C "$REPO_CTIME" add -q -d "$TMP_ROOT/wt_ctime" HEAD
git -C "$REPO_CTIME" show HEAD:file | cmp - "$TMP_ROOT/wt_ctime/file"
assert_clean_worktree "$TMP_ROOT/wt_ctime" "restored donor mtime"

REPO_APFS="$TMP_ROOT/repo_apfs_edge"
mkdir -p "$REPO_APFS/sub/ro"
git -C "$REPO_APFS" init -b main -q
for i in $(seq 1 32); do
    printf "keep %d\n" "$i" > "$REPO_APFS/sub/ro/k${i}.txt"
done
printf "extra-to-remove\n" > "$REPO_APFS/sub/ro/extra.txt"
git -C "$REPO_APFS" add sub
git -C "$REPO_APFS" commit -q -m "c1"
git -C "$REPO_APFS" branch with_extra HEAD
git -C "$REPO_APFS" rm -q sub/ro/extra.txt
git -C "$REPO_APFS" commit -q -m "c2"
git -C "$REPO_APFS" checkout -q with_extra
chmod 0555 "$REPO_APFS/sub/ro"
fresh_index "$REPO_APFS/.git/index"

"$SRC_BIN" -C "$REPO_APFS" add -q -d "$TMP_ROOT/wt_ro_hybrid" main
[ ! -e "$TMP_ROOT/wt_ro_hybrid/sub/ro/extra.txt" ] || fail "extra file retained inside 0555 hybrid-cloned dir"
assert_clean_worktree "$TMP_ROOT/wt_ro_hybrid" "hybrid 0555 dir cleanup"
chmod 0755 "$REPO_APFS/sub/ro"

(umask 077 && "$SRC_BIN" -C "$REPO_APFS" add -q -d "$TMP_ROOT/wt_umask077" main)
assert_clean_worktree "$TMP_ROOT/wt_umask077" "restrictive umask 077"
if [ "$(uname -s)" = "Darwin" ]; then
    assert_eq "$(stat -f %Lp "$TMP_ROOT/wt_umask077/sub/ro")" "700" "umask 077 dir mode"
    assert_eq "$(stat -f %Lp "$TMP_ROOT/wt_umask077/sub/ro/k1.txt")" "600" "umask 077 file mode"
fi

rm -f "$REPO_APFS/sub/ro/k1.txt"
mkfifo "$REPO_APFS/sub/ro/k1.txt"
"$SRC_BIN" -C "$REPO_APFS" add -q --verify=hash -d "$TMP_ROOT/wt_fifo_donor" main
assert_clean_worktree "$TMP_ROOT/wt_fifo_donor" "FIFO donor replacement"
assert_eq "$(cat "$TMP_ROOT/wt_fifo_donor/sub/ro/k1.txt")" "keep 1" "FIFO donor replaced with blob"
rm -f "$REPO_APFS/sub/ro/k1.txt"

REPO_BIU="$TMP_ROOT/repo_biu"
git init -q -b main "$REPO_BIU"
printf "1\n" > "$REPO_BIU/x"
git -C "$REPO_BIU" add x && git -C "$REPO_BIU" commit -q -m "c1"
printf "2\n" > "$REPO_BIU/x"
git -C "$REPO_BIU" add x && git -C "$REPO_BIU" commit -q -m "c2"
git -C "$REPO_BIU" branch sub HEAD
printf "3\n" > "$REPO_BIU/x"
git -C "$REPO_BIU" add x && git -C "$REPO_BIU" commit -q -m "c3"
git -C "$REPO_BIU" worktree add -q -d "$TMP_ROOT/wt_biu_donor" HEAD

BIU_RC=0
(cd "$REPO_BIU/.git" && "$SRC_BIN" add -B main "$TMP_ROOT/wt_biu_gitdir" HEAD 2>/dev/null) || BIU_RC=$?
assert_eq "$BIU_RC" "128" "branch-in-use from .git/ cwd must refuse -B main"

git -C "$REPO_BIU" bisect start HEAD HEAD~2 >/dev/null 2>&1
BIU_RC=0
"$SRC_BIN" -C "$REPO_BIU" add "$TMP_ROOT/wt_biu_bisect" main 2>/dev/null || BIU_RC=$?
assert_eq "$BIU_RC" "128" "branch-in-use during git bisect must refuse main"
git -C "$REPO_BIU" bisect reset >/dev/null 2>&1

if (git rebase -h 2>&1 || true) | grep -q -- "--update-refs"; then
    GIT_SEQUENCE_EDITOR='sed -i.bak "1s/^pick/edit/"' git -C "$REPO_BIU" rebase -i --update-refs HEAD~2 >/dev/null 2>&1
    BIU_RC=0
    "$SRC_BIN" -C "$REPO_BIU" add -B sub "$TMP_ROOT/wt_biu_ur" HEAD 2>/dev/null || BIU_RC=$?
    assert_eq "$BIU_RC" "128" "branch-in-use during git rebase --update-refs must refuse -B sub"
    git -C "$REPO_BIU" rebase --abort >/dev/null 2>&1
fi
if [ "$EUID" -ne 0 ]; then
    git -C "$REPO_BIU" worktree add -q "$TMP_ROOT/wt_biu_sub" sub
    for target in wt_biu_sub wt_biu_sub/HEAD; do
        (
            admin="$REPO_BIU/.git/worktrees/$target"
            trap 'chmod u+rwX "$admin"' EXIT
            chmod 000 "$admin"
            BIU_RC=0
            "$SRC_BIN" -C "$REPO_BIU" add -B sub "$TMP_ROOT/wt_biu_duplicate" HEAD 2>/dev/null || BIU_RC=$?
            assert_eq "$BIU_RC" "128" "add -B with unreadable $target"
            assert_eq "$(git -C "$REPO_BIU" rev-parse sub)" "$(git -C "$REPO_BIU" rev-parse HEAD~1)" "sub must not move"
            [ ! -e "$TMP_ROOT/wt_biu_duplicate" ] && [ ! -e "$REPO_BIU/.git/worktrees/wt_biu_duplicate" ] || fail "duplicate worktree for sub"
        )
    done
fi

REPO_HK="$TMP_ROOT/repo_hk"
REPO_HK_OTHER="$TMP_ROOT/repo_hk_other"
mkdir -p "$REPO_HK" "$REPO_HK_OTHER"
git -C "$REPO_HK" init -b main -q
printf "1\n" > "$REPO_HK/a"
git -C "$REPO_HK" add a && git -C "$REPO_HK" commit -q -m "c1"
printf "2\n" > "$REPO_HK/a"
git -C "$REPO_HK" add a && git -C "$REPO_HK" commit -q -m "c2"
git -C "$REPO_HK_OTHER" init -b otherbr -q
printf "o\n" > "$REPO_HK_OTHER/o"
git -C "$REPO_HK_OTHER" add o && git -C "$REPO_HK_OTHER" commit -q -m "o1"

mkdir -p "$REPO_HK/.git/hooks"
cat > "$REPO_HK/.git/hooks/post-checkout" <<EOF
#!/bin/sh
echo "HOOK_OUT GIT_DIR=\${GIT_DIR:-unset} GIT_WORK_TREE=\${GIT_WORK_TREE:-unset} OTHER=\$(git -C "$REPO_HK_OTHER" symbolic-ref --short HEAD)"
git update-ref HEAD HEAD~1
EOF
chmod +x "$REPO_HK/.git/hooks/post-checkout"
J_HK_OK="$("$SRC_BIN" -C "$REPO_HK" add --json -d "$TMP_ROOT/wt_hk_ok" HEAD 2>"$TMP_ROOT/hk_ok.err")"
python3 - "$J_HK_OK" "$(git -C "$TMP_ROOT/wt_hk_ok" rev-parse HEAD)" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["checkout"]["head"] == sys.argv[2] != d["commit"], d
PY
grep -q "GIT_DIR=unset GIT_WORK_TREE=unset OTHER=otherbr" "$TMP_ROOT/hk_ok.err" || fail "post-checkout hook leaked GIT_DIR/GIT_WORK_TREE or stdout"

rm -f "$REPO_HK/.git/hooks/post-checkout"

HK_C1="$(git -C "$REPO_HK" rev-parse HEAD~1)"
J_GITDIR="$(GIT_DIR="$REPO_HK/.git" "$SRC_BIN" add --json -d "$TMP_ROOT/wt_hk_gitdir" HEAD~1)"
python3 - "$J_GITDIR" "$HK_C1" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["checkout"] == {"head": sys.argv[2], "algorithm": "sha1"}, d
PY
cat > "$REPO_HK/.git/hooks/post-checkout" <<'EOF'
#!/bin/sh
git update-ref refs/tags/HEAD HEAD && git symbolic-ref HEAD refs/heads/unborn
EOF
chmod +x "$REPO_HK/.git/hooks/post-checkout"
"$SRC_BIN" -C "$REPO_HK" add --json -d "$TMP_ROOT/wt_hk_unborn" HEAD |
    python3 -c 'import json, sys; d = json.load(sys.stdin); assert d["ok"] and "checkout" not in d, d'

REPO_RF="$TMP_ROOT/repo_rf"
git clone -q "$REPO" "$REPO_RF"

git -C "$REPO_RF" worktree add -q -b wt_orig "$TMP_ROOT/wt_rf_orig" HEAD~1
git -C "$REPO_RF" reset --hard HEAD~1 >/dev/null
git -C "$TMP_ROOT/wt_rf_orig" reset --hard HEAD~1 >/dev/null
WT_ORIG_OID="$(git -C "$TMP_ROOT/wt_rf_orig" rev-parse ORIG_HEAD)"
"$SRC_BIN" -C "$TMP_ROOT/wt_rf_orig" add -q -d "$TMP_ROOT/wt_rf_from_orig" ORIG_HEAD
assert_eq "$(git -C "$TMP_ROOT/wt_rf_from_orig" rev-parse HEAD)" "$WT_ORIG_OID" "per-worktree ORIG_HEAD must resolve from worktree git_dir"

REPO_R50="$TMP_ROOT/repo_r50"
git init -q -b main "$REPO_R50"
printf "one\n" > "$REPO_R50/marker.txt"
git -C "$REPO_R50" add marker.txt && git -C "$REPO_R50" commit -q -m "one"
git -C "$REPO_R50" branch topic HEAD
printf "two\n" > "$REPO_R50/marker.txt"
git -C "$REPO_R50" add marker.txt && git -C "$REPO_R50" commit -q -m "two"
printf "three\n" > "$REPO_R50/marker.txt"
git -C "$REPO_R50" add marker.txt && git -C "$REPO_R50" commit -q -m "three"

python3 - "$SRC_BIN" "$REPO_R50" "$TMP_ROOT/wt_r50_race" <<'PY'
import fcntl, os, subprocess, sys, time
src, repo, dest = sys.argv[1:]
path = os.path.realpath(repo) + "/.git/source-worktree.lock"
with open(path, "w") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    print(f"pid={os.getpid()} started={int(time.time())}", file=lock, flush=True)
    blocked = subprocess.run([src, "-C", repo, "add", "-q", dest, "topic"],
                             capture_output=True, text=True, timeout=15)
    assert blocked.returncode == 128 and not os.path.exists(dest), blocked
    lock.seek(0)
    lock.truncate()
    stale = subprocess.Popen(["true"])
    stale.wait()
    print(stale.pid, file=lock, flush=True)
    add = subprocess.Popen([src, "-C", repo, "add", "-q", dest, "topic"])
    try:
        add.wait(timeout=0.25)
        raise AssertionError("add completed under the registration lock")
    except subprocess.TimeoutExpired:
        assert not os.path.exists(dest)
    subprocess.check_call(["git", "-C", repo, "branch", "-f", "topic", "main"])
    fcntl.flock(lock, fcntl.LOCK_UN)
    assert add.wait(timeout=10) == 0
    assert os.path.samestat(os.fstat(lock.fileno()), os.stat(path))
PY
assert_clean_worktree "$TMP_ROOT/wt_r50_race" "concurrent branch update must yield clean worktree"
assert_eq "$(git -C "$TMP_ROOT/wt_r50_race" log -1 --format=%s HEAD)" "three" "concurrent branch update HEAD"
assert_eq "$(cat "$TMP_ROOT/wt_r50_race/marker.txt")" "three" "concurrent branch update working tree"

git -C "$REPO_R50" branch release HEAD
git -C "$REPO_R50" tag release HEAD~1
git -C "$REPO_R50" branch hotfix HEAD~1
HOTFIX_OID="$(git -C "$REPO_R50" rev-parse hotfix)"
set +e
"$SRC_BIN" -C "$REPO_R50" add -q -B hotfix "$TMP_ROOT/wt_r50_amb_B" release 2>/dev/null
RC_AMB_B=$?
set -e
[ "$RC_AMB_B" -ne 0 ] || fail "ambiguous -B start point must fail"
assert_eq "$(git -C "$REPO_R50" rev-parse hotfix)" "$HOTFIX_OID" "ambiguous -B must not reset existing branch"
[ ! -e "$TMP_ROOT/wt_r50_amb_B" ] || fail "ambiguous -B left worktree behind"

git -C "$REPO_R50" reset --hard HEAD~1 >/dev/null
git -C "$REPO_R50" worktree add -q -b wt50 "$TMP_ROOT/wt_r50_linked" HEAD
rm -f "$REPO_R50/.git/worktrees/wt_r50_linked/ORIG_HEAD"
set +e
"$SRC_BIN" -C "$TMP_ROOT/wt_r50_linked" add -q -d "$TMP_ROOT/wt_r50_orig" ORIG_HEAD 2>/dev/null
RC_ORIG_MISS=$?
set -e
assert_eq "$RC_ORIG_MISS" "128" "missing linked ORIG_HEAD must exit 128"
[ ! -e "$TMP_ROOT/wt_r50_orig" ] || fail "missing linked ORIG_HEAD created worktree"

REPO_TRK="$TMP_ROOT/repo_trk"
git init -q -b main "$REPO_TRK"
printf "t1\n" > "$REPO_TRK/a.txt"
git -C "$REPO_TRK" add a.txt
git -C "$REPO_TRK" commit -q -m "c1"
mkdir -p "$TMP_ROOT/r51_hooks_main" "$TMP_ROOT/r51_hooks_topic"
printf '#!/bin/sh\necho MAIN >> "%s"\n' "$TMP_ROOT/r51_hook.log" > "$TMP_ROOT/r51_hooks_main/post-checkout"
printf '#!/bin/sh\necho TOPIC >> "%s"\n' "$TMP_ROOT/r51_hook.log" > "$TMP_ROOT/r51_hooks_topic/post-checkout"
chmod +x "$TMP_ROOT/r51_hooks_main/post-checkout" "$TMP_ROOT/r51_hooks_topic/post-checkout"
cat > "$TMP_ROOT/r51_onmain.cfg" <<EOF
[core]
	hooksPath = $TMP_ROOT/r51_hooks_main
EOF
printf '[core]\n\thooksPath = %s\n' "$TMP_ROOT/r51_hooks_topic" > "$TMP_ROOT/r51_ontopic.cfg"
cat > "$TMP_ROOT/r51_global.cfg" <<EOF
[includeIf "onbranch:main"]
	path = $TMP_ROOT/r51_onmain.cfg
[includeIf "onbranch:topic"]
	path = $TMP_ROOT/r51_ontopic.cfg
EOF
git -C "$REPO_TRK" branch topic
GIT_CONFIG_GLOBAL="$TMP_ROOT/r51_global.cfg" "$SRC_BIN" -C "$REPO_TRK" add -q "$TMP_ROOT/r51_topic" topic
assert_eq "$(cat "$TMP_ROOT/r51_hook.log")" "MAIN" "post-checkout uses source branch hooksPath"

REPO_R54="$TMP_ROOT/repo_r54"
git init -q -b main "$REPO_R54"
printf "1\n" > "$REPO_R54/a.txt"
git -C "$REPO_R54" add a.txt && git -C "$REPO_R54" commit -q -m "c1"
printf "2\n" > "$REPO_R54/b.txt"
git -C "$REPO_R54" add b.txt && git -C "$REPO_R54" commit -q -m "c2"

git -C "$REPO_R54" branch release HEAD~1
git -C "$REPO_R54" symbolic-ref refs/heads/stable refs/heads/release
git -C "$REPO_R54" worktree add -q "$TMP_ROOT/wt_r54_hold" stable
set +e
"$SRC_BIN" -C "$REPO_R54" add -q -B release "$TMP_ROOT/wt_r54_fail" HEAD 2>/dev/null
RC_R54_HOLD=$?
set -e
assert_eq "$RC_R54_HOLD" "128" "alias-holder must refuse -B release when stable->release is checked out"
git -C "$TMP_ROOT/wt_r54_hold" symbolic-ref refs/worktree/current refs/heads/release
git -C "$TMP_ROOT/wt_r54_hold" symbolic-ref HEAD refs/worktree/current
RC_R54_HOLD=0
"$SRC_BIN" -C "$REPO_R54" add -q -B release "$TMP_ROOT/wt_r54_fail" HEAD 2>/dev/null || RC_R54_HOLD=$?
assert_eq "$RC_R54_HOLD" "128" "linked worktree symref must block -B release"
assert_eq "$(git -C "$REPO_R54" rev-parse release)" "$(git -C "$REPO_R54" rev-parse HEAD~1)" "held branch moved"
git -C "$REPO_R54" worktree remove --force "$TMP_ROOT/wt_r54_hold"

"$SRC_BIN" -C "$REPO_R54" add -q -B stable "$TMP_ROOT/wt_r54_reset" HEAD
assert_eq "$(git -C "$REPO_R54" symbolic-ref refs/heads/stable)" "refs/heads/release" "alias-reset preserves symref"
assert_eq "$(git -C "$REPO_R54" rev-parse refs/heads/release)" "$(git -C "$REPO_R54" rev-parse HEAD)" "alias-reset updates target"
assert_eq "$(git -C "$TMP_ROOT/wt_r54_reset" symbolic-ref HEAD)" "refs/heads/release" "alias-reset attaches target"

mkdir -p "$REPO_R54/nested_child"
git init --bare -q "$TMP_ROOT/r54_child.git"
ln -s "$TMP_ROOT/r54_child.git" "$REPO_R54/nested_child/.git"
git -C "$REPO_R54/nested_child" config core.bare false
printf "child\n" > "$REPO_R54/nested_child/c.txt"
git -C "$REPO_R54/nested_child" add c.txt && git -C "$REPO_R54/nested_child" commit -q -m "child1"
"$SRC_BIN" -C "$REPO_R54/nested_child" add -q -b cb "$TMP_ROOT/wt_r54_nested" HEAD
assert_eq "$(git -C "$TMP_ROOT/wt_r54_nested" log -1 --format=%s)" "child1" "symlinked .git dir discovers nested repo"

mkdir -p "$REPO_R54/sub/deep"
set +e
GIT_CEILING_DIRECTORIES="$REPO_R54/sub" "$SRC_BIN" -C "$REPO_R54/sub/deep" add -q -b ceil1 "$TMP_ROOT/wt_r55_ceil" HEAD 2>/dev/null
RC_R55_CEIL=$?
set -e
assert_eq "$RC_R55_CEIL" "128" "GIT_CEILING_DIRECTORIES must stop upward discovery"

REPO_R56="$TMP_ROOT/repo_r56"
git init -q -b main "$REPO_R56"
printf "hello\nworld\n" > "$REPO_R56/a.txt"
git -C "$REPO_R56" add a.txt && git -C "$REPO_R56" commit -q -m "c1"

git -C "$REPO_R56" checkout -q -b withhook
mkdir -p "$REPO_R56/.hooks"
printf '#!/bin/sh\necho "T:$1:$2" > "%s"\n' "$TMP_ROOT/r56_pic.log" > "$REPO_R56/.hooks/post-index-change"
chmod +x "$REPO_R56/.hooks/post-index-change"
git -C "$REPO_R56" add .hooks/post-index-change && git -C "$REPO_R56" commit -q -m "hook"
git -C "$REPO_R56" checkout -q main
git -C "$REPO_R56" config core.hooksPath .hooks
"$SRC_BIN" -C "$REPO_R56" add -q "$TMP_ROOT/wt_r56_thook" withhook
assert_eq "$(cat "$TMP_ROOT/r56_pic.log")" "T:1:0" "target-index-hook must run from target commit"
git -C "$REPO_R56" config --unset core.hooksPath

printf 'd=$(cat)\necho "ok:$d" > "%s"\n' "$TMP_ROOT/r56_pc.log" > "$REPO_R56/.git/hooks/post-checkout"
chmod +x "$REPO_R56/.git/hooks/post-checkout"
printf "leaked" | "$SRC_BIN" -C "$REPO_R56" add -q -b pc56 "$TMP_ROOT/wt_r56_pc" HEAD
assert_eq "$(cat "$TMP_ROOT/r56_pc.log")" "ok:" "shebangless post-checkout runs via /bin/sh with /dev/null stdin"
rm -f "$REPO_R56/.git/hooks/post-checkout"

assert_eq "$(cat "$REPO_R56/.git/worktrees/wt_r56_pc/ORIG_HEAD")" "$(git -C "$REPO_R56" rev-parse HEAD)" "ORIG_HEAD initialized on checkout"

printf '#!/bin/sh\nwhile read -r l; do echo "$1 $l" >> "%s"; done\n' "$TMP_ROOT/r56_rt.log" > "$REPO_R56/.git/hooks/reference-transaction"
chmod +x "$REPO_R56/.git/hooks/reference-transaction"
"$SRC_BIN" -C "$REPO_R56" add -q -b rt56 "$TMP_ROOT/wt_r56_rt" HEAD
grep -q 'ORIG_HEAD' "$TMP_ROOT/r56_rt.log" || fail "reference-transaction must fire checkout-time transactions"
rm -f "$REPO_R56/.git/hooks/reference-transaction"

REPO_R56_PAR="$TMP_ROOT/repo_r56_par"
mkdir -p "$REPO_R56_PAR" "$TMP_ROOT/r56_p1" "$TMP_ROOT/r56_p2"
git -C "$REPO_R56_PAR" init -b main -q
printf "hi\nthere\n" > "$REPO_R56_PAR/a.txt"
git -C "$REPO_R56_PAR" add a.txt && git -C "$REPO_R56_PAR" commit -q -m "c1"
printf '[core]\n\tautocrlf = true\n' > "$TMP_ROOT/r56_slot1.cfg"
git -C "$REPO_R56_PAR" config "includeIf.gitdir:worktrees/slot1.path" "$TMP_ROOT/r56_slot1.cfg"
"$SRC_BIN" -C "$REPO_R56_PAR" add -q -b pa "$TMP_ROOT/r56_p1/slot" HEAD &
PID_A=$!
"$SRC_BIN" -C "$REPO_R56_PAR" add -q -b pb "$TMP_ROOT/r56_p2/slot" HEAD &
PID_B=$!
wait "$PID_A" && wait "$PID_B"
python3 - "$TMP_ROOT/r56_p1/slot" "$TMP_ROOT/r56_p2/slot" <<'PY'
import os, sys
for wt in sys.argv[1:]:
    gd = open(os.path.join(wt, ".git")).read().strip().split("gitdir:", 1)[1].strip()
    base = os.path.basename(gd)
    data = open(os.path.join(wt, "a.txt"), "rb").read()
    if base == "slot1":
        assert b"\r\n" in data, (wt, base, data)
    else:
        assert b"\r\n" not in data, (wt, base, data)
PY

if [ "$(id -u)" -ne 0 ]; then
    git -C "$REPO_R54" branch locklog58 HEAD~1
    OLD_R58_LL="$(git -C "$REPO_R54" rev-parse locklog58)"
    chmod 444 "$REPO_R54/.git/logs/refs/heads/locklog58"
    set +e
    "$SRC_BIN" -C "$REPO_R54" add -q -B locklog58 "$TMP_ROOT/wt_r58_ll" main 2>/dev/null
    RC_R58_LL=$?
    set -e
    chmod 644 "$REPO_R54/.git/logs/refs/heads/locklog58"
    [ "$RC_R58_LL" -ne 0 ] || fail "unwritable branch reflog must fail -B"
    assert_eq "$(git -C "$REPO_R54" rev-parse locklog58)" "$OLD_R58_LL" "unwritable reflog must not move branch"
    [ ! -e "$TMP_ROOT/wt_r58_ll" ] || fail "unwritable reflog must not leave worktree behind"
fi

CLONE_R58="$TMP_ROOT/clone_r58"
git clone -q "$REPO_R54" "$CLONE_R58"
touch "$CLONE_R58/.git/config.lock"
set +e
"$SRC_BIN" -C "$CLONE_R58" add -q -b locked58 "$TMP_ROOT/wt_r58_cfglock" origin/main 2>/dev/null
RC_R58_CL=$?
set -e
rm -f "$CLONE_R58/.git/config.lock"
[ "$RC_R58_CL" -ne 0 ] || fail "config.lock during upstream setup must fail"
[ ! -e "$TMP_ROOT/wt_r58_cfglock" ] || fail "config.lock failure must not leave worktree behind"

REPO_DD="$TMP_ROOT/repo_dedupe"
WT_DD2="$TMP_ROOT/wt_dedupe2"
git init -q -b main "$REPO_DD"
git -C "$REPO_DD" config core.trustctime false
python3 - "$REPO_DD" <<'PY'
from pathlib import Path
import sys
for name in ("dup1", "dup2", "dirty", "hard", "racy", "tampered"):
    (Path(sys.argv[1]) / name).write_bytes(b"A" * 16384)
PY
git -C "$REPO_DD" add -A
git -C "$REPO_DD" commit -qm init
git -C "$REPO_DD" worktree add -q -b wt-dd2 "$WT_DD2" main
ln "$WT_DD2/hard" "$TMP_ROOT/hardlink"
printf X >> "$WT_DD2/dirty"
if [ "$(uname -s)" = Darwin ]; then
    xattr -w user.source_keep yes "$WT_DD2/dup2"
fi
fresh_index "$REPO_DD/.git/index" "$WT_DD2/racy"
git -C "$WT_DD2" add racy
touch -r "$WT_DD2/racy" "$REPO_DD/.git/worktrees/wt_dedupe2/index"
python3 - "$WT_DD2" <<'PY'
import os, sys
from pathlib import Path
for name in ("racy", "tampered"):
    path = Path(sys.argv[1]) / name
    stamp = path.stat().st_mtime_ns
    with path.open("r+b") as f:
        f.seek(2048)
        f.write(b"Z")
    os.utime(path, ns=(stamp, stamp))
PY
cp "$WT_DD2/dirty" "$WT_DD2/racy" "$WT_DD2/tampered" "$TMP_ROOT"

if [ "$COW_SUPPORTED" = 0 ]; then
    assert_refused "dedupe on unsupported filesystem" "$SRC_BIN" -C "$REPO_DD" dedupe --apply
else
    "$SRC_BIN" -C "$REPO_DD" dedupe --apply --json |
        python3 -c 'import json, sys; assert json.load(sys.stdin)["deduped_files"] > 0'
    assert_clean_worktree "$REPO_DD" "dedupe main worktree after apply"
    cmp "$REPO_DD/dup1" "$WT_DD2/dup1"
    cmp "$REPO_DD/dup2" "$WT_DD2/dup2"
    if [ "$(uname -s)" = Darwin ]; then
        assert_eq "$(xattr -p user.source_keep "$WT_DD2/dup2")" yes "dedupe lost user attribute"
    fi
fi
[ "$WT_DD2/hard" -ef "$TMP_ROOT/hardlink" ] || fail "dedupe replaced a hard link"
for name in dirty racy tampered; do
    cmp "$TMP_ROOT/$name" "$WT_DD2/$name"
done

DD_EDGE="$TMP_ROOT/repo_dedupe_edge"
git init -q -b main "$DD_EDGE"
mkdir -p "$DD_EDGE/nested"
python3 - "$DD_EDGE" <<'PY'
import os, sys
root = sys.argv[1]
open(os.path.join(root, "a.bin"), "wb").write(b"E" * 16384)
open(os.path.join(root, "nested", "b.bin"), "wb").write(b"E" * 16384)
PY
git -C "$DD_EDGE" add -A
git -C "$DD_EDGE" commit -q -m init

mv "$DD_EDGE/nested" "$TMP_ROOT/dd_outside_nested"
ln -s "$TMP_ROOT/dd_outside_nested" "$DD_EDGE/nested"
fresh_index "$DD_EDGE/.git/index"

"$SRC_BIN" -C "$DD_EDGE" dedupe --json |
    python3 -c 'import json, sys; d = json.load(sys.stdin); assert d["candidate_files"] == 0, d'
rm "$DD_EDGE/nested"
mv "$TMP_ROOT/dd_outside_nested" "$DD_EDGE/nested"

DD_OTHER="$TMP_ROOT/repo_dedupe_other"
git init -q -b main "$DD_OTHER"
printf "only-one
" > "$DD_OTHER/one.txt"
git -C "$DD_OTHER" add one.txt
git -C "$DD_OTHER" commit -q -m init
fresh_index "$DD_OTHER/.git/index"

(cd "$DD_EDGE" && GIT_DIR="$DD_OTHER/.git" GIT_WORK_TREE="$DD_OTHER" "$SRC_BIN" dedupe --json) |
    python3 -c 'import json, sys; d = json.load(sys.stdin); assert d["candidate_files"] == 0, d'

DD_EMPTY_IDX="$TMP_ROOT/dd_empty.idx"
GIT_INDEX_FILE="$DD_EMPTY_IDX" git -C "$DD_EDGE" read-tree --empty
GIT_INDEX_FILE="$DD_EMPTY_IDX" "$SRC_BIN" -C "$DD_EDGE" dedupe --json |
    python3 -c 'import json, sys; d = json.load(sys.stdin); assert d["candidate_files"] == 0, d'

DD_SEP_GD="$TMP_ROOT/dd_sep.git"
DD_SEP_MAIN="$TMP_ROOT/dd_sep_main"
git init -q -b main --separate-git-dir "$DD_SEP_GD" "$DD_SEP_MAIN"
git -C "$DD_SEP_MAIN" config core.worktree "$DD_SEP_MAIN"
dd if=/dev/urandom of="$DD_SEP_MAIN/data.bin" bs=16384 count=1 2>/dev/null
git -C "$DD_SEP_MAIN" add data.bin
git -C "$DD_SEP_MAIN" commit -qm init
git -C "$DD_SEP_MAIN" update-index --split-index
assert_refused "split index" "$SRC_BIN" -C "$DD_SEP_MAIN" dedupe
git -C "$DD_SEP_MAIN" update-index --no-split-index

if [ "$(id -u)" != "0" ]; then
    chmod 000 "$DD_SEP_GD/index"
    assert_refused "unreadable index" "$SRC_BIN" -C "$DD_SEP_MAIN" dedupe
    chmod 644 "$DD_SEP_GD/index"
fi

DD_OV="$TMP_ROOT/repo_r3_overlong"
git init -q -b main "$DD_OV"
printf "hi\n" > "$DD_OV/f"
git -C "$DD_OV" add f
git -C "$DD_OV" commit -q -m init
mkdir -p "$DD_OV/sub"
python3 - "$DD_OV/sub" <<'PY'
import os, sys
p = os.path.abspath(sys.argv[1])
r = "../inner-admin"
while len(p) + 1 + len(r) < 4100:
    r = "./" + r
open(os.path.join(p, ".git"), "w").write("gitdir: " + r + "\n")
PY
set +e
"$SRC_BIN" -C "$DD_OV/sub" add -d "$TMP_ROOT/wt_r3_overlong" HEAD >/dev/null 2>&1
RC_OV=$?
set -e
assert_eq "$RC_OV" "128" "overlong .git gitfile must fail with exit 128 without escaping to parent repo"
[ ! -e "$TMP_ROOT/wt_r3_overlong" ] || fail "61: overlong .git gitfile mutated enclosing parent repo"

python3 - "$DD_OV/sub" "$DD_OV/.git" <<'PY'
import os, sys
base = os.path.abspath(sys.argv[2])
pad = "/." * ((4100 - len(base)) // 2)
open(os.path.join(sys.argv[1], ".git"), "w").write("gitdir: " + base + pad + "/missing\n")
PY
set +e
"$SRC_BIN" -C "$DD_OV/sub" add -d "$TMP_ROOT/wt_r4_overlong" HEAD >/dev/null 2>&1
RC_OV4=$?
set -e
assert_eq "$RC_OV4" "128" "overlong absolute .git gitfile must fail with exit 128"
[ ! -e "$TMP_ROOT/wt_r4_overlong" ] || fail "61: overlong absolute .git gitfile created worktree"

R6_CRLF_OID="$(git -C "$DD_OV" cat-file commit HEAD | python3 -c 'import sys; d=sys.stdin.buffer.read(); i=d.index(b"\n"); sys.stdout.buffer.write(d[:i]+b"\r"+d[i:])' | git -C "$DD_OV" hash-object --literally -w -t commit --stdin)"
set +e
"$SRC_BIN" -C "$DD_OV" add -q -d "$TMP_ROOT/wt_r6_crlf" "$R6_CRLF_OID" >/dev/null 2>&1
RC_CRLF=$?
set -e
assert_eq "$RC_CRLF" "128" "CRLF commit tree header must fail with exit 128"
[ ! -e "$TMP_ROOT/wt_r6_crlf" ] || fail "61: CRLF commit created corrupt worktree"
