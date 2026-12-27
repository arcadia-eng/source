#!/usr/bin/env bash
set -euo pipefail

source "$(dirname "${BASH_SOURCE[0]}")/common.sh"

if [[ $OSTYPE == darwin* ]]; then
    atos=$(command -v atos)
    export ASAN_SYMBOLIZER_PATH="${ASAN_SYMBOLIZER_PATH:-$atos}"
    export UBSAN_SYMBOLIZER_PATH="${UBSAN_SYMBOLIZER_PATH:-$atos}"
fi

base_repo() {
    git init -q -b main "$1"
    printf 'base\n' > "$1/base.txt"
    printf '.source.lock\n' > "$1/.gitignore"
    git -C "$1" add -A
    git -C "$1" commit -qm base
}

snapshot() {
    "$SRC_BIN" -C "$1" gc --attic --older-than 0 --json | python3 -c 'import json, sys; print(json.load(sys.stdin)["worktrees"][0]["attic_id"])'
}

REPO1="$TMP_ROOT/repo1"
git init -q -b main "$REPO1"
printf "alpha base\n" > "$REPO1/tracked_a.txt"
printf "beta base\n" > "$REPO1/tracked_b.txt"
git -C "$REPO1" add -A
git -C "$REPO1" commit -q -m "initial commit"

WT1_DIRTY="$TMP_ROOT/wt1_dirty"
git -C "$REPO1" worktree add -q -b feat-dirty "$WT1_DIRTY" main
printf "alpha unstaged edit\n" > "$WT1_DIRTY/tracked_a.txt"
printf "beta staged edit\n" > "$WT1_DIRTY/tracked_b.txt"
git -C "$WT1_DIRTY" add tracked_b.txt
printf "brand new untracked note\n" > "$WT1_DIRTY/untracked_note.txt"

WT1_MERGE="$TMP_ROOT/wt1_inprog"
git -C "$REPO1" worktree add -q -b feat-inprog "$WT1_MERGE" main
WT1_MERGE_ADMIN="$(git -C "$WT1_MERGE" rev-parse --absolute-git-dir)"
git -C "$WT1_MERGE" rev-parse HEAD > "$WT1_MERGE_ADMIN/MERGE_HEAD"

"$SRC_BIN" -C "$REPO1" gc --older-than 0 >/dev/null
assert_eq "$(cat "$WT1_DIRTY/tracked_a.txt")" "alpha unstaged edit" "G1: unstaged edit preserved"
assert_eq "$(cat "$WT1_DIRTY/tracked_b.txt")" "beta staged edit" "G1: staged edit preserved"
assert_eq "$(cat "$WT1_DIRTY/untracked_note.txt")" "brand new untracked note" "G1: untracked file preserved"
[ -d "$WT1_MERGE" ] || fail "G1: in-progress merge worktree must not be deleted"
git -C "$REPO1" worktree list --porcelain | grep -q "wt1_dirty" || fail "G1: dirty worktree registration missing"

WT_UNBORN="$TMP_ROOT/first-commit"
git -C "$REPO1" worktree add -q --detach "$WT_UNBORN" main
git -C "$WT_UNBORN" checkout -q --orphan draft
printf "draft\n" > "$WT_UNBORN/notes"
git -C "$WT_UNBORN" add notes
printf "edited\n" > "$WT_UNBORN/notes"

"$SRC_BIN" -C "$REPO1" gc --dry-run --attic --older-than 0 >/dev/null
[ -d "$WT1_DIRTY" ] || fail "G1: --dry-run --attic must not delete dirty worktree"
[ ! -d "$REPO1/.git/source-attic" ] || [ -z "$(ls -A "$REPO1/.git/source-attic" 2>/dev/null)" ] || fail "G1: --dry-run --attic must not create snapshot"
"$SRC_BIN" -C "$REPO1" gc --attic --older-than 0 >/dev/null
assert_eq "$(git -C "$WT_UNBORN" show :notes)" draft "unborn branch lost staged contents"
assert_eq "$(cat "$WT_UNBORN/notes")" edited "unborn branch lost edits"
[ -d "$WT1_MERGE" ] || fail "G1: attic deleted an in-progress merge"

REPO3="$TMP_ROOT/repo3"
base_repo "$REPO3"

WT3_CLEAN="$TMP_ROOT/wt3_locked_clean"
git -C "$REPO3" worktree add -q -b feat-locked-clean "$WT3_CLEAN" main
git -C "$REPO3" worktree lock --reason "pinned build" "$WT3_CLEAN"

WT3_DIRTY="$TMP_ROOT/wt3_locked_dirty"
git -C "$REPO3" worktree add -q -b feat-locked-dirty "$WT3_DIRTY" main
printf "wip\n" > "$WT3_DIRTY/wip.txt"
git -C "$REPO3" worktree lock "$WT3_DIRTY"

"$SRC_BIN" -C "$REPO3" gc --attic --older-than 0 >/dev/null
[ -d "$WT3_CLEAN" ] || fail "G3: locked clean worktree deleted"
[ -d "$WT3_DIRTY" ] || fail "G3: locked dirty worktree deleted"
assert_eq "$(cat "$WT3_DIRTY/wip.txt")" "wip" "G3: locked dirty file changed"
[ ! -d "$REPO3/.git/source-attic" ] || [ -z "$(ls -A "$REPO3/.git/source-attic" 2>/dev/null)" ] || fail "G3: locked worktree snapshotted"

WT_CLOSED="$TMP_ROOT/closed"
git -C "$REPO3" worktree add -q -d "$WT_CLOSED" HEAD
printf 'local\n' > "$WT_CLOSED/local"
"$SRC_BIN" -C "$REPO3" gc --attic --older-than 0 >&-
CLOSED_ID="$("$SRC_BIN" -C "$REPO3" attic list --json | python3 -c 'import json,sys; print(json.load(sys.stdin)["snapshots"][0]["id"])')"
"$SRC_BIN" -C "$REPO3" attic restore "$CLOSED_ID" >/dev/null
assert_eq "$(cat "$WT_CLOSED/local")" local "GC with closed stdout lost an untracked file"

WT_PARENT="$TMP_ROOT/parent"
git -C "$REPO3" worktree add -q -d "$WT_PARENT" HEAD
printf '.source-worktrees/\n' >> "$REPO3/.git/info/exclude"
WT_CHILD="$WT_PARENT/.source-worktrees/child"
git -C "$REPO1" worktree add -q -d --lock "$WT_CHILD" HEAD
printf 'keep\n' > "$WT_CHILD/notes"
"$SRC_BIN" -C "$REPO3" gc --older-than 0 >/dev/null
assert_eq "$(cat "$WT_CHILD/notes")" keep "GC removed a locked nested checkout"
printf 'edit\n' > "$WT_PARENT/edit"
"$SRC_BIN" -C "$REPO3" gc --attic --older-than 0 >/dev/null
assert_eq "$(cat "$WT_CHILD/notes")" keep "attic removed a locked nested checkout"

WT_HIDDEN="$TMP_ROOT/hidden-edits"
git -C "$REPO3" worktree add -q -d "$WT_HIDDEN" HEAD
hidden_file=base.txt
printf 'local edit\n' > "$WT_HIDDEN/$hidden_file"
for flag in --assume-unchanged --skip-worktree; do
    git -C "$WT_HIDDEN" update-index --no-assume-unchanged "$hidden_file"
    git -C "$WT_HIDDEN" update-index "$flag" "$hidden_file"
    "$SRC_BIN" -C "$REPO3" gc --attic --older-than 0 >/dev/null
    assert_eq "$(cat "$WT_HIDDEN/$hidden_file")" "local edit" "cleanup lost edits hidden by $flag"
done

REPO4="$TMP_ROOT/repo4"
base_repo "$REPO4"
WT4_CWD="$TMP_ROOT/wt4_cwd"
git -C "$REPO4" worktree add -q -b feat-cwd "$WT4_CWD" main
mkdir -p "$WT4_CWD/nested/sub"
WT4_LIVE="$TMP_ROOT/wt4_livepid"
WT4_SENTINEL="$TMP_ROOT/wt4_sentinel"
git -C "$REPO4" worktree add -q -b feat-livepid "$WT4_LIVE" main
git -C "$REPO4" worktree add -q -b feat-sentinel "$WT4_SENTINEL" main

printf "%s\n" "$$" > "$WT4_LIVE/.source.lock"
printf "session-active\n" > "$WT4_SENTINEL/.source.lock"
WT4_IDX="$TMP_ROOT/wt4_idxlock"
git -C "$REPO4" worktree add -q -b feat-idxlock "$WT4_IDX" main
WT4_IDX_ADMIN="$(git -C "$WT4_IDX" rev-parse --absolute-git-dir)"
: > "$WT4_IDX_ADMIN/index.lock"

( exit 0 ) &
DEAD_PID=$!
wait "$DEAD_PID"
WT4_DEAD="$TMP_ROOT/wt4_deadpid"
git -C "$REPO4" worktree add -q -b feat-deadpid "$WT4_DEAD" main
printf "%s\n" "$DEAD_PID" > "$WT4_DEAD/.source.lock"
for cwd in "$WT4_CWD" "$WT4_CWD/nested/sub"; do
    "$SRC_BIN" -C "$cwd" gc --attic --older-than 0 >/dev/null
    for wt in "$WT4_CWD" "$WT4_LIVE" "$WT4_SENTINEL" "$WT4_IDX"; do
        [ -d "$wt" ] || fail "GC deleted active worktree $wt"
    done
done
[ ! -e "$WT4_DEAD" ] || fail "G4e: dead PID worktree should have been removed"
if git -C "$REPO4" worktree list --porcelain | grep -q "wt4_deadpid"; then
    fail "G4e: removed worktree still registered"
fi

WT4_FRESH="$TMP_ROOT/wt4_fresh"
git -C "$REPO4" worktree add -q -b feat-fresh "$WT4_FRESH" main
"$SRC_BIN" -C "$REPO4" gc --attic --older-than 24h >/dev/null
"$SRC_BIN" -C "$REPO4" gc --attic >/dev/null
[ -d "$WT4_FRESH" ] || fail "G4d: fresh worktree deleted under --older-than 24h"

REPO5="$TMP_ROOT/repo5"
base_repo "$REPO5"

WT2_UNMERGED="$TMP_ROOT/wt2_unmerged"
git -C "$REPO5" worktree add -q -b feat-unmerged "$WT2_UNMERGED" main
printf "commit 1\n" > "$WT2_UNMERGED/c1.txt"
git -C "$WT2_UNMERGED" add c1.txt
git -C "$WT2_UNMERGED" commit -q -m "unmerged commit 1"
WT2_HEAD="$(git -C "$WT2_UNMERGED" rev-parse HEAD)"

WT5_MERGED="$TMP_ROOT/wt5_merged"
git -C "$REPO5" worktree add -q -b feat-merged "$WT5_MERGED" main
printf "merged feature\n" > "$WT5_MERGED/feature.txt"
git -C "$WT5_MERGED" add feature.txt
git -C "$WT5_MERGED" commit -q -m "merged feature commit"
git -C "$REPO5" merge --no-ff -q feat-merged -m "merge feat-merged"

printf "main local dirty file\n" > "$REPO5/main_dirty.txt"

"$SRC_BIN" -C "$REPO5" gc --dry-run --older-than 0 >/dev/null
[ -d "$WT5_MERGED" ] || fail "G5: --dry-run must not remove clean merged worktree"

"$SRC_BIN" -C "$REPO5" gc --older-than 0 >/dev/null
[ ! -e "$WT5_MERGED" ] || fail "G5: clean merged worktree still exists after gc"
if git -C "$REPO5" worktree list --porcelain | grep -q "wt5_merged"; then
    fail "G5: clean merged worktree registration not removed"
fi
assert_eq "$(cat "$REPO5/main_dirty.txt")" "main local dirty file" "G5: main worktree dirty file intact"
assert_eq "$(git -C "$WT2_UNMERGED" rev-parse HEAD)" "$WT2_HEAD" "G2: unmerged HEAD intact"
assert_eq "$(cat "$WT2_UNMERGED/c1.txt")" "commit 1" "G2: unmerged file intact"

REPO6="$TMP_ROOT/repo6"
git init -q -b main "$REPO6"
printf "line-1\nline-2\nline-3\nline-4\n" > "$REPO6/file_a.txt"
printf "delete me later\n" > "$REPO6/to_delete.txt"
printf "*.log\n" > "$REPO6/.gitignore"
git -C "$REPO6" add -A
git -C "$REPO6" commit -q -m "base repo6"

WT6="$TMP_ROOT/wt6_attic"
git -C "$REPO6" worktree add -q -b feat-attic "$WT6" main

printf "unmerged commit one\n" > "$WT6/c1.txt"
python3 - "$WT6/bin_commit.dat" <<'PY'
import sys
open(sys.argv[1], "wb").write(bytes(range(256)) * 16)
PY
git -C "$WT6" add c1.txt bin_commit.dat
git -C "$WT6" commit -q -m "attic unmerged commit 1"

printf "unmerged commit two\n" > "$WT6/c2.txt"
printf "unmerged commit one updated\n" > "$WT6/c1.txt"
git -C "$WT6" add c1.txt c2.txt
git -C "$WT6" commit -q -m "attic unmerged commit 2"

printf "line-1\nline-2-STAGED-ONLY\nline-3\nline-4\n" > "$WT6/file_a.txt"
git -C "$WT6" add file_a.txt

printf "line-1\nline-2-STAGED-ONLY\nline-3\nline-4-UNSTAGED-DIFF\n" > "$WT6/file_a.txt"

printf "staged new file payload\n" > "$WT6/staged_new.txt"
git -C "$WT6" add staged_new.txt
rm "$WT6/to_delete.txt"

mkdir -p "$WT6/untracked_dir/nested"
printf "nested untracked notes\nsecond line\n" > "$WT6/untracked_dir/nested/notes.txt"
python3 - "$WT6/untracked_dir/blob.bin" <<'PY'
import sys
open(sys.argv[1], "wb").write(b"\x00\x01\x02BIN\xff\xfe\x00" * 128)
PY
printf "#!/bin/sh\necho hi\n" > "$WT6/untracked_dir/run.sh"
chmod 0755 "$WT6/untracked_dir/run.sh"
ln -s "nested/notes.txt" "$WT6/untracked_dir/rel_link"
printf "ignored diagnostic log\n" > "$WT6/debug.log"

SNAP6_REF="$TMP_ROOT/ref6"
mkdir -p "$SNAP6_REF"
ORIG6_HEAD="$(git -C "$WT6" rev-parse HEAD)"
git -C "$WT6" log --format='%H %s' main..HEAD > "$SNAP6_REF/log.txt"
git -C "$WT6" diff --cached --binary --full-index --no-ext-diff > "$SNAP6_REF/staged.diff"
git -C "$WT6" diff --binary --full-index --no-ext-diff > "$SNAP6_REF/unstaged.diff"
git -C "$WT6" show :file_a.txt > "$SNAP6_REF/file_a.index"
cp "$WT6/file_a.txt" "$SNAP6_REF/file_a.wt"
cp "$WT6/bin_commit.dat" "$SNAP6_REF/bin_commit.dat"
cp "$WT6/untracked_dir/nested/notes.txt" "$SNAP6_REF/notes.txt"
cp "$WT6/untracked_dir/blob.bin" "$SNAP6_REF/blob.bin"
cp "$WT6/untracked_dir/run.sh" "$SNAP6_REF/run.sh"

ATTIC6_ID="$(snapshot "$REPO6")"
[ ! -e "$WT6" ] || fail "G6: worktree must be removed after verified attic snapshot"
if git -C "$REPO6" worktree list --porcelain | grep -q "wt6_attic"; then
    fail "G6: worktree registration must be removed after attic gc"
fi

git -C "$REPO6" update-ref -d refs/heads/feat-attic "$ORIG6_HEAD"
git -C "$REPO6" prune --expire=now
if git -C "$REPO6" cat-file -e "$ORIG6_HEAD"; then
    fail "attic commit still available outside bundle"
fi
WT6_RESTORED="$TMP_ROOT/wt6_restored"
"$SRC_BIN" -C "$REPO6" attic restore "$ATTIC6_ID" "$WT6_RESTORED" >/dev/null
assert_eq "$(git -C "$WT6_RESTORED" rev-parse --abbrev-ref HEAD)" feat-attic "G6: restored branch"
assert_eq "$(git -C "$WT6_RESTORED" rev-parse HEAD)" "$ORIG6_HEAD" "G6: restored HEAD OID"
git -C "$WT6_RESTORED" log --format='%H %s' main..HEAD > "$SNAP6_REF/restored_log.txt"
cmp "$SNAP6_REF/log.txt" "$SNAP6_REF/restored_log.txt" || fail "G6: restored commit log mismatch"
cmp "$SNAP6_REF/bin_commit.dat" "$WT6_RESTORED/bin_commit.dat" || fail "G6: committed binary file mismatch"

git -C "$WT6_RESTORED" diff --cached --binary --full-index --no-ext-diff > "$SNAP6_REF/restored_staged.diff"
cmp "$SNAP6_REF/staged.diff" "$SNAP6_REF/restored_staged.diff" || fail "G6: staged diff byte-for-byte mismatch"

git -C "$WT6_RESTORED" diff --binary --full-index --no-ext-diff > "$SNAP6_REF/restored_unstaged.diff"
cmp "$SNAP6_REF/unstaged.diff" "$SNAP6_REF/restored_unstaged.diff" || fail "G6: unstaged diff byte-for-byte mismatch"

git -C "$WT6_RESTORED" show :file_a.txt > "$SNAP6_REF/restored_file_a.index"
cmp "$SNAP6_REF/file_a.index" "$SNAP6_REF/restored_file_a.index" || fail "G6: file_a.txt index content mismatch"
cmp "$SNAP6_REF/file_a.wt" "$WT6_RESTORED/file_a.txt" || fail "G6: file_a.txt working tree content mismatch"

assert_eq "$(cat "$WT6_RESTORED/staged_new.txt")" "staged new file payload" "G6: staged_new.txt content"
[ ! -e "$WT6_RESTORED/to_delete.txt" ] || fail "G6: unstaged deletion to_delete.txt should remain deleted"

cmp "$SNAP6_REF/notes.txt" "$WT6_RESTORED/untracked_dir/nested/notes.txt" || fail "G6: nested untracked file mismatch"
cmp "$SNAP6_REF/blob.bin" "$WT6_RESTORED/untracked_dir/blob.bin" || fail "G6: binary untracked file mismatch"
cmp "$SNAP6_REF/run.sh" "$WT6_RESTORED/untracked_dir/run.sh" || fail "G6: executable untracked file mismatch"
[ -x "$WT6_RESTORED/untracked_dir/run.sh" ] || fail "G6: executable bit lost on untracked run.sh"
[ -L "$WT6_RESTORED/untracked_dir/rel_link" ] || fail "G6: untracked symlink lost"
assert_eq "$(readlink "$WT6_RESTORED/untracked_dir/rel_link")" "nested/notes.txt" "G6: untracked symlink target"
[ ! -e "$WT6_RESTORED/debug.log" ] || fail "G6: attic restored an ignored log"

WT6_RESTORED_2="$TMP_ROOT/wt6_restored_detached"
"$SRC_BIN" -C "$REPO6" attic restore "$ATTIC6_ID" "$WT6_RESTORED_2" >/dev/null
assert_eq "$(git -C "$WT6_RESTORED_2" rev-parse HEAD)" "$ORIG6_HEAD" "G6: repeat restore lost HEAD"
assert_eq "$(git -C "$WT6_RESTORED_2" rev-parse --abbrev-ref HEAD)" HEAD "G6: branch in use must restore detached"

REPO7="$TMP_ROOT/repo7"
git init -q -b main "$REPO7"
printf "alpha\n" > "$REPO7/a.txt"
git -C "$REPO7" add -A
git -C "$REPO7" commit -q -m "base7"

WT7="$TMP_ROOT/wt7_src"
git -C "$REPO7" worktree add -q -b feat-sec "$WT7" main
git -C "$WT7" mv a.txt a
git -C "$WT7" commit -qm short
mv "$WT7/a" "$WT7/renamed"
git -C "$WT7" add -N renamed
printf "beta staged\n" > "$WT7/a.txt"
git -C "$WT7" add a.txt
printf "untracked payload\n" > "$WT7/extra.txt"

SNAP7_ID="$(snapshot "$REPO7")"
SNAP7_DIR="$REPO7/.git/source-attic/$SNAP7_ID"

flip_byte() {
    python3 - "$1" <<'PY'
import sys
p = sys.argv[1]
data = bytearray(open(p, "rb").read())
assert len(data) > 0, f"empty file {p}"
data[0] ^= 0x01
open(p, "wb").write(data)
PY
}

for artifact in staged.patch untracked/extra.txt manifest.sha256; do
    flip_byte "$SNAP7_DIR/$artifact"
    assert_refused "tampered $artifact" "$SRC_BIN" -C "$REPO7" attic restore "$SNAP7_ID" "$TMP_ROOT/wt7_bad"
    [ ! -e "$TMP_ROOT/wt7_bad" ] || fail "tampered $artifact created a destination"
    flip_byte "$SNAP7_DIR/$artifact"
done

"$SRC_BIN" -C "$REPO7" attic restore "$SNAP7_ID" "$TMP_ROOT/wt7_valid" >/dev/null
assert_eq "$(cat "$TMP_ROOT/wt7_valid/renamed")" alpha "G7a: unstaged rename lost content"
[ -f "$TMP_ROOT/wt7_valid/extra.txt" ] || fail "G7a: untampered snapshot failed to restore after restoring bytes"

mkdir -p "$REPO7/.git/escape"
printf "do not delete\n" > "$REPO7/.git/escape/sentinel.txt"
for bad_id in "../escape" "foo/bar" ".hidden" "" ".." "."; do
    assert_refused "restore accepted bad id $bad_id" "$SRC_BIN" -C "$REPO7" attic restore "$bad_id" "$TMP_ROOT/wt7_bad"
    [ ! -e "$TMP_ROOT/wt7_bad" ] || fail "G7b: bad id '$bad_id' created destination"
    assert_refused "drop accepted bad id $bad_id" "$SRC_BIN" -C "$REPO7" attic drop "$bad_id"
done
[ -f "$REPO7/.git/escape/sentinel.txt" ] || fail "G7b: path traversal deleted sibling sentinel file"

REPO8A="$TMP_ROOT/repo8a"
git init -q -b main "$REPO8A"
printf "line1\nline2\nline3\nline4\nline5\n" > "$REPO8A/code.txt"
printf "other1\nother2\nother3\nother4\nother5\n" > "$REPO8A/other.txt"
git -C "$REPO8A" add -A
git -C "$REPO8A" commit -q -m "base8a"
git -C "$REPO8A" config color.ui always
git -C "$REPO8A" config color.diff always
git -C "$REPO8A" config diff.context 0
git -C "$REPO8A" config diff.noprefix true
git -C "$REPO8A" config diff.mnemonicPrefix true
git -C "$REPO8A" config diff.external /bin/false
git -C "$REPO8A" config diff.relative true
git -C "$REPO8A" config core.quotepath false

WT8A="$TMP_ROOT/wt8a_cfg"
git -C "$REPO8A" worktree add -q -b feat-cfg "$WT8A" main
printf "line1\nSTAGED\nline3\nline4\nline5\n" > "$WT8A/code.txt"
git -C "$WT8A" add code.txt
printf "other1\nUNSTAGED\nother3\nother4\nother5\n" > "$WT8A/other.txt"
printf "untracked cfg note\n" > "$WT8A/note.txt"
git -C "$WT8A" status --porcelain=v1 --untracked-files=all > "$TMP_ROOT/wt8a_status.txt"

ATTIC8A_ID="$(snapshot "$REPO8A")"
[ ! -e "$WT8A" ] || fail "8a: worktree should be removed into attic"

WT8A_RESTORED="$TMP_ROOT/wt8a_restored"
"$SRC_BIN" -C "$REPO8A" attic restore "$ATTIC8A_ID" "$WT8A_RESTORED" >/dev/null
assert_eq "$(cat "$WT8A_RESTORED/code.txt")" "$(printf 'line1\nSTAGED\nline3\nline4\nline5')" "8a: staged edit round-trip"
assert_eq "$(cat "$WT8A_RESTORED/other.txt")" "$(printf 'other1\nUNSTAGED\nother3\nother4\nother5')" "8a: unstaged edit round-trip"
assert_eq "$(cat "$WT8A_RESTORED/note.txt")" "untracked cfg note" "8a: untracked file round-trip"
git -C "$WT8A_RESTORED" status --porcelain=v1 --untracked-files=all > "$TMP_ROOT/wt8a_restored_status.txt"
cmp "$TMP_ROOT/wt8a_status.txt" "$TMP_ROOT/wt8a_restored_status.txt" || fail "8a: git status mismatch after config-proof restore"

REPO8B="$TMP_ROOT/repo8b"
git init -q -b main "$REPO8B"
printf "shared base\n" > "$REPO8B/conflict.txt"
git -C "$REPO8B" add conflict.txt
git -C "$REPO8B" commit -q -m "base8b"
git -C "$REPO8B" branch side
printf "main version\n" > "$REPO8B/conflict.txt"
git -C "$REPO8B" add conflict.txt
git -C "$REPO8B" commit -q -m "main edit"

WT8B_CONF="$TMP_ROOT/wt8b_conflict"
git -C "$REPO8B" worktree add -q "$WT8B_CONF" side
printf "side version\n" > "$WT8B_CONF/conflict.txt"
git -C "$WT8B_CONF" add conflict.txt
git -C "$WT8B_CONF" commit -q -m "side edit"
set +e
git -C "$WT8B_CONF" merge --no-edit main >/dev/null 2>&1
set -e

WT8B_REBASE="$TMP_ROOT/wt8b_rebase"
git -C "$REPO8B" worktree add -q -b feat-reb "$WT8B_REBASE" main
WT8B_REBASE_ADMIN="$(git -C "$WT8B_REBASE" rev-parse --absolute-git-dir)"
git -C "$WT8B_REBASE" rev-parse HEAD > "$WT8B_REBASE_ADMIN/REBASE_HEAD"

"$SRC_BIN" -C "$REPO8B" gc --attic --older-than 0 >/dev/null
grep -q "<<<<<<<" "$WT8B_CONF/conflict.txt" || fail "8b: conflict markers lost"
[ -d "$WT8B_REBASE" ] || fail "8b: in-progress rebase worktree was deleted"
[ ! -d "$REPO8B/.git/source-attic" ] || [ -z "$(ls -A "$REPO8B/.git/source-attic" 2>/dev/null)" ] || fail "8b: attic snapshot must not be created for conflict/in-progress worktrees"

REPO8C_SUB="$TMP_ROOT/repo8c_sub"
git init -q -b main "$REPO8C_SUB"
printf "sub v1\n" > "$REPO8C_SUB/sub.txt"
git -C "$REPO8C_SUB" add sub.txt
git -C "$REPO8C_SUB" commit -q -m "sub init"

REPO8C="$TMP_ROOT/repo8c"
base_repo "$REPO8C"
git -C "$REPO8C" -c protocol.file.allow=always submodule add -q "$REPO8C_SUB" libs/sub
git -C "$REPO8C" commit -q -m "add submodule"

WT8C_SUB="$TMP_ROOT/wt8c_dirty_sub"
git -C "$REPO8C" worktree add -q -b feat-sub "$WT8C_SUB" main
git -C "$WT8C_SUB" -c protocol.file.allow=always submodule update --init -q
printf "precious dirty submodule change\n" > "$WT8C_SUB/libs/sub/sub.txt"

WT8C_NESTED="$TMP_ROOT/wt8c_nested"
git -C "$REPO8C" worktree add -q -b feat-nested "$WT8C_NESTED" main
git init -q -b main "$WT8C_NESTED/nested_repo"
printf "precious nested repo file\n" > "$WT8C_NESTED/nested_repo/data.txt"

"$SRC_BIN" -C "$REPO8C" gc --attic --older-than 0 >/dev/null
assert_eq "$(cat "$WT8C_SUB/libs/sub/sub.txt")" "precious dirty submodule change" "8c: dirty submodule file intact"
assert_eq "$(cat "$WT8C_NESTED/nested_repo/data.txt")" "precious nested repo file" "8c: nested git repo file intact"
[ ! -d "$REPO8C/.git/source-attic" ] || [ -z "$(ls -A "$REPO8C/.git/source-attic" 2>/dev/null)" ] || fail "8c: attic snapshot must not be created for dirty submodule"

REPO8D="$TMP_ROOT/repo8d"
git init -q -b main "$REPO8D"
printf "hello\n" > "$REPO8D/f.txt"
git -C "$REPO8D" add f.txt
git -C "$REPO8D" commit -q -m "base8d"

WT8D="$TMP_ROOT/wt8d_src"
git -C "$REPO8D" worktree add -q -b feat-rollback "$WT8D" main
printf "staged change\n" > "$WT8D/f.txt"
git -C "$WT8D" add f.txt

SNAP8D_ID="$(snapshot "$REPO8D")"
SNAP8D_DIR="$REPO8D/.git/source-attic/$SNAP8D_ID"
git -C "$REPO8D" branch -D feat-rollback >/dev/null

printf '#!/bin/sh\nexit 7\n' > "$REPO8D/.git/hooks/post-checkout"
chmod +x "$REPO8D/.git/hooks/post-checkout"
assert_refused "8d: failed checkout hook" "$SRC_BIN" -C "$REPO8D" attic restore "$SNAP8D_ID"
[ ! -e "$WT8D" ] || fail "8d: hook failure left a partial restore"
[ -z "$(git -C "$REPO8D" branch --list feat-rollback)" ] || fail "8d: hook failure left a new branch"
printf '#!/bin/sh\ngit update-index --assume-unchanged f.txt\necho local > f.txt\nexit 7\n' > "$REPO8D/.git/hooks/post-checkout"
assert_refused "8d: hook modified checkout" "$SRC_BIN" -C "$REPO8D" attic restore "$SNAP8D_ID"
assert_eq "$(cat "$WT8D/f.txt")" local "8d: hook edits were deleted"
git -C "$REPO8D" worktree remove -f "$WT8D"
git -C "$REPO8D" branch -D feat-rollback >/dev/null
printf '#!/bin/sh\ngit -c core.hooksPath=/dev/null switch -q --detach\necho moved > f.txt\ngit commit -qam moved\n' > "$REPO8D/.git/hooks/post-checkout"
assert_refused "8d: hook committed changes" "$SRC_BIN" -C "$REPO8D" attic restore "$SNAP8D_ID"
assert_eq "$(git -C "$WT8D" show HEAD:f.txt)" moved "8d: detached hook commit lost"
git -C "$REPO8D" worktree remove "$WT8D"
git -C "$REPO8D" branch -D feat-rollback >/dev/null
rm "$REPO8D/.git/hooks/post-checkout"

cp "$SNAP8D_DIR/staged.patch" "$TMP_ROOT/staged8d.orig"
cp "$SNAP8D_DIR/manifest.sha256" "$TMP_ROOT/manifest8d.orig"
cp "$SNAP8D_DIR/meta.json" "$TMP_ROOT/meta8d.orig"

python3 - "$SNAP8D_DIR" <<'PY'
import hashlib, json, os, sys
sd = sys.argv[1]
bad_patch = b"diff --git a/f.txt b/f.txt\n--- a/f.txt\n+++ b/f.txt\n@@ -1 +1 @@\n-NONEXISTENT_CONTEXT\n+BROKEN\n"
open(os.path.join(sd, "staged.patch"), "wb").write(bad_patch)
ph = hashlib.sha256(bad_patch).hexdigest()
mdata = f"{ph}  staged.patch\n".encode()
open(os.path.join(sd, "manifest.sha256"), "wb").write(mdata)
meta_p = os.path.join(sd, "meta.json")
meta = json.load(open(meta_p))
meta["manifest_sha256"] = hashlib.sha256(mdata).hexdigest()
open(meta_p, "w").write(json.dumps(meta) + "\n")
PY

WT8D_FAIL="$TMP_ROOT/wt8d_fail"
assert_refused "8d: failed apply restore" "$SRC_BIN" -C "$REPO8D" attic restore "$SNAP8D_ID" "$WT8D_FAIL"
[ ! -e "$WT8D_FAIL" ] || fail "8d: failed restore left destination directory behind"
! git -C "$REPO8D" worktree list --porcelain | grep -q "wt8d_fail" || fail "8d: failed restore left stale worktree registration"
! git -C "$REPO8D" show-ref --verify --quiet refs/heads/feat-rollback || fail "8d: failed restore left newly created -b branch behind"

cp "$TMP_ROOT/staged8d.orig" "$SNAP8D_DIR/staged.patch"
cp "$TMP_ROOT/manifest8d.orig" "$SNAP8D_DIR/manifest.sha256"
cp "$TMP_ROOT/meta8d.orig" "$SNAP8D_DIR/meta.json"
"$SRC_BIN" -C "$REPO8D" attic restore "$SNAP8D_ID" "$WT8D_FAIL" >/dev/null
assert_eq "$(cat "$WT8D_FAIL/f.txt")" "staged change" "8d: retry restore succeeded after rollback"

echo "=== 8e: attic restore rejects symlink traversal in destination and snapshot ==="
REPO8E="$TMP_ROOT/repo8e"
OUTSIDE8E="$TMP_ROOT/outside8e"
SECRET8E="$TMP_ROOT/secret8e"
mkdir -p "$OUTSIDE8E" "$SECRET8E"
printf "secret-data\n" >"$SECRET8E/secret.txt"
git init -q -b main "$REPO8E"
printf "base\n" >"$REPO8E/f.txt"
git -C "$REPO8E" add f.txt
ln -s "$OUTSIDE8E" "$REPO8E/linkdir"
git -C "$REPO8E" add linkdir
git -C "$REPO8E" commit -q -m "add linkdir"
WT8E="$TMP_ROOT/wt8e"
git -C "$REPO8E" worktree add -q -b feat-symlink "$WT8E"
printf "u\n" >"$WT8E/u.txt"
"$SRC_BIN" -C "$REPO8E" gc --attic --older-than 0 >/dev/null
SNAP8E_ID="$(ls "$REPO8E/.git/source-attic" | head -n 1)"
SNAP8E_DIR="$REPO8E/.git/source-attic/$SNAP8E_ID"
python3 -B - "$SNAP8E_DIR" <<'PY'
import hashlib, json, os, sys
snap = sys.argv[1]
os.makedirs(os.path.join(snap, "untracked", "linkdir"), exist_ok=True)
open(os.path.join(snap, "untracked", "linkdir", "pwned.txt"), "wb").write(b"escaped\n")
open(os.path.join(snap, "untracked.list"), "wb").write(b"linkdir/pwned.txt\0")
h1 = hashlib.sha256(b"escaped\n").hexdigest()
h2 = hashlib.sha256(b"linkdir/pwned.txt\0").hexdigest()
m = f"{h1}  untracked/linkdir/pwned.txt\n{h2}  untracked.list\n".encode()
open(os.path.join(snap, "manifest.sha256"), "wb").write(m)
mp = os.path.join(snap, "meta.json")
meta = json.load(open(mp))
meta["manifest_sha256"] = hashlib.sha256(m).hexdigest()
open(mp, "w").write(json.dumps(meta) + "\n")
PY
WT8E_RES="$TMP_ROOT/wt8e_res"
assert_refused "8e: destination symlink escape" "$SRC_BIN" -C "$REPO8E" attic restore "$SNAP8E_ID" "$WT8E_RES"
[ ! -e "$OUTSIDE8E/pwned.txt" ] || fail "8e: symlink escape wrote outside worktree"
[ ! -e "$WT8E_RES" ] || fail "8e: failed symlink-escape restore left destination behind"

ln -s "$SECRET8E" "$SNAP8E_DIR/untracked/exfil"
python3 -B - "$SNAP8E_DIR" <<'PY'
import hashlib, json, os, sys
snap = sys.argv[1]
open(os.path.join(snap, "untracked.list"), "wb").write(b"exfil/secret.txt\0")
h1 = hashlib.sha256(b"secret-data\n").hexdigest()
h2 = hashlib.sha256(b"exfil/secret.txt\0").hexdigest()
m = f"{h1}  untracked/exfil/secret.txt\n{h2}  untracked.list\n".encode()
open(os.path.join(snap, "manifest.sha256"), "wb").write(m)
mp = os.path.join(snap, "meta.json")
meta = json.load(open(mp))
meta["manifest_sha256"] = hashlib.sha256(m).hexdigest()
open(mp, "w").write(json.dumps(meta) + "\n")
PY
assert_refused "8e: snapshot symlink exfil" "$SRC_BIN" -C "$REPO8E" attic restore "$SNAP8E_ID" "$WT8E_RES"
[ ! -e "$WT8E_RES" ] || fail "8e: snapshot symlink exfil left destination behind"

python3 -B "$(dirname "$0")/test_fetch.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_ls_remote.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_clone.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_push.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_push_edges.py" "$SRC_BIN"
bash "$(dirname "$0")/test_switch.sh" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_switch.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_history.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_show.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_for_each_ref.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_diff.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_diff_tree.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_ls_files.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_git_wrapper.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_status_v2.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_lane_privacy.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_update_ref.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_stage.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_commit.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_reset_restore.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_plumbing.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_rm_mv_clean.py" "$SRC_BIN"
python3 -B "$(dirname "$0")/test_batch.py" "$SRC_BIN"
