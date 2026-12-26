#!/usr/bin/env bash
set -eu
if [ "$(uname -s)" = Linux ]; then
    export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_leaks=1"
    export LSAN_OPTIONS="${LSAN_OPTIONS:+$LSAN_OPTIONS:}exitcode=23"
fi
bin="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
tmp=$(mktemp -d "$PWD/switch.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=Test GIT_AUTHOR_EMAIL=test@example.org
export GIT_COMMITTER_NAME=Test GIT_COMMITTER_EMAIL=test@example.org
git init -qb main "$tmp/repo"
cd "$tmp/repo"
mkdir old
echo old >old/delete
echo base >edit
echo keep >keep
echo changed >donor
echo stage >stage
echo file >type
echo mode >mode
for i in {1..32}; do echo "old$i" >"item$i"; done
git add .
git commit -qm base
git switch -qc topic
mkdir new
echo added >new/add
echo changed >edit
rm old/delete type
ln -s edit type
chmod +x mode
for i in {1..32}; do echo "new$i" >"item$i"; done
git add -A
git commit -qm target
git ls-files -s >../expected
git switch -q main
git config core.trustctime false
touch -t 202001010000 edit
git add edit
echo mine >edit
touch -t 202001010000 edit
if "$bin" switch -q topic 2>/dev/null; then exit 1; fi
test "$(cat edit)" = mine
test "$(git symbolic-ref HEAD)" = refs/heads/main
echo base >edit
git config --unset core.trustctime

ln -s old new
echo /new >.git/info/exclude
if "$bin" switch -q topic 2>/dev/null; then exit 1; fi
test "$(readlink new)" = old
test ! -e old/add
rm new
: >.git/info/exclude

cp .git/index ../index
cp .git/logs/HEAD ../log
if [ "$(uname -s)" = Darwin ]; then
    chflags uchg .git/HEAD
else
    mkdir .git/index.lock.lock
fi
rc=0
"$bin" switch -q topic 2>/dev/null || rc=$?
if [ "$(uname -s)" = Darwin ]; then
    chflags nouchg .git/HEAD
else
    rmdir .git/index.lock.lock
fi
test "$rc" = 1
cmp .git/index ../index
cmp .git/logs/HEAD ../log
test "$(git symbolic-ref HEAD)" = refs/heads/main
test "$(cat edit)" = base
test "$(cat old/delete)" = old
test ! -x mode
test ! -L type
test "$(cat type)" = file
test ! -e new
git diff --exit-code
test ! -e .git/index.lock
test ! -e .git/HEAD.lock

git config core.ignorecase true
GIT_INDEX_FILE="$tmp/index" git -c core.ignorecase=false update-index --add --cacheinfo "100644,$(git rev-parse topic:edit),EDIT"
git branch collision "$(git commit-tree "$(GIT_INDEX_FILE="$tmp/index" git write-tree)" -p HEAD -m collision)"
if "$bin" switch -q collision 2>/dev/null; then exit 1; fi
test "$(git symbolic-ref HEAD)" = refs/heads/main
test "$(cat edit)" = base
git config --unset core.ignorecase

"$bin" switch -q topic
test "$(git symbolic-ref HEAD)" = refs/heads/topic
git ls-files -s | diff ../expected -
test ! -e old
test -x mode
test "$(readlink type)" = edit
test "$(cat new/add)" = added
test "$(cat edit)" = changed
test -z "$(git status --porcelain)"
git fsck --full --strict
git switch -qc batch
mkdir batch
for i in {1..100}; do echo "base$i" >"batch/$i"; done
touch -t 202001010000 keep
git add batch keep
git commit -qm batch
git switch -qc edited
for i in {1..100}; do echo "edit$i" >"batch/$i"; done
git commit -qam edited
git switch -q batch
git update-index --index-version=4
echo mine >batch/93
if "$bin" switch -q edited 2>/dev/null; then exit 1; fi
test "$(cat batch/93)" = mine
test "$(cat batch/1)" = base1
test "$(git symbolic-ref HEAD)" = refs/heads/batch
git restore batch/93
git config core.trustctime false
echo mine >keep
touch -t 202001010000 keep
touch -r keep .git/index
"$bin" switch -q edited
test "$(git status --porcelain)" = ' M keep'
test "$(cat keep)" = mine
git diff --cached --exit-code HEAD
git fsck --full --strict
git restore keep
git config --unset core.trustctime
mkdir hooks
printf '#!/bin/sh\ntouch hook-ran\n' >hooks/post-checkout
chmod +x hooks/post-checkout
echo '[core] hooksPath = hooks' >>.git/config
"$bin" switch -q main
test -f hook-ran
git config --unset core.hooksPath
echo '[core] sparseCheckout = true' >>.git/config
echo '/edit' >.git/info/sparse-checkout
"$bin" switch -q topic
test ! -e new/add
git sparse-checkout disable
echo local >keep
echo staged >stage
git add stage
echo extra >loose
git status --porcelain >../dirty
"$bin" switch -q main
git status --porcelain | diff ../dirty -
test "$(cat keep)" = local
test "$(git show :stage)" = staged
test "$(cat loose)" = extra
refused() {
    rc=0
    "$bin" switch topic 2>/dev/null || rc=$?
    test "$rc" = "$1"
    test "$(git symbolic-ref HEAD)" = refs/heads/main
    test ! -e .git/index.lock
    test -f old/delete
}
echo mine >edit
refused 1
test "$(cat edit)" = mine
git add edit
refused 1
test "$(git show :edit)" = mine
git restore --source=HEAD --staged --worktree edit
mkdir new
echo mine >new/add
refused 1
test "$(cat new/add)" = mine
rm new/add
git worktree add -q ../holder topic
refused 128
git init -qb main "$tmp/attrs"
cd "$tmp/attrs"
mkdir sub
echo base >sub/file
git add .
git commit -qm base
git switch -qc topic
echo topic >sub/file
git commit -qam topic
git switch -q main
echo 'file eol=crlf' >sub/.gitattributes
git add sub/.gitattributes
"$bin" switch -q topic
printf 'topic\r\n' | cmp - sub/file
git init -qb main "$tmp/hooks"
cd "$tmp/hooks"
git commit -qm base --allow-empty
git branch topic
mkdir -p .git/hooks
cat >.git/hooks/reference-transaction <<'EOF'
#!/bin/sh
cat >/dev/null
if [ "$1" = prepared ]; then
    touch rejected
    exit 1
fi
EOF
chmod +x .git/hooks/reference-transaction
if "$bin" switch -q topic 2>/dev/null; then exit 1; fi
test -f rejected
test "$(git symbolic-ref HEAD)" = refs/heads/main

rm .git/hooks/reference-transaction
printf '#!/bin/sh\ntouch index-hook\n' >.git/hooks/post-index-change
chmod +x .git/hooks/post-index-change
"$bin" switch -q topic
test -f index-hook

git init -qb main "$tmp/alias"
cd "$tmp/alias"
echo keep >a
if [ -e A ]; then
    git add a
    git commit -qm retained
    git switch -qc both
    git -c core.ignorecase=false update-index --add --cacheinfo "100644,$(git rev-parse HEAD:a),A"
    git -c core.ignorecase=false commit -qm both
    "$bin" switch -q main 2>/dev/null || test "$(git symbolic-ref HEAD)" = refs/heads/both
    test "$(cat a)" = keep
fi
