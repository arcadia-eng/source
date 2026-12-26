import errno
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


src = Path(sys.argv[1]).resolve()
GIT_DIR = Path(next((p for p in ("/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git") if Path(p).is_file()), "/usr/bin/git")).parent


def state(root):
    def identity(p):
        st = p.lstat()
        return st.st_ino, st.st_mode, st.st_size, st.st_mtime_ns, st.st_ctime_ns
    return {p: identity(p) for p in (root, *root.rglob("*"))}


def check(root, fmt):
    main = root / "main"
    lane = root / "lane"
    env = dict(PATH=f"{GIT_DIR}:/usr/bin:/bin", HOME=str(root), GIT_CONFIG_NOSYSTEM="1",
               GIT_AUTHOR_NAME="Test", GIT_AUTHOR_EMAIL="test@example.com",
               GIT_COMMITTER_NAME="Test", GIT_COMMITTER_EMAIL="test@example.com")

    def git(*args, cwd=main):
        return subprocess.check_output(["git", *args], cwd=cwd, env=env).decode().strip()

    git("init", "-q", "--object-format=" + fmt, main, cwd=root)
    (main / "tracked").write_text("private payload\n")
    (main / ".gitignore").write_text("hidden\n")
    for name in ("second", "delete", "edit", "copy"):
        (main / name).write_text(name)
    git("add", ".")
    git("commit", "-qm", "base")
    base = git("rev-parse", "HEAD")
    git("worktree", "add", "-q", "--detach", lane)
    admin = Path(git("rev-parse", "--absolute-git-dir", cwd=lane))
    unrelated = git("commit-tree", "HEAD^{tree}", "-m", "unrelated")
    marker = root / "executed"
    script = root / "git"
    script.write_text(f'#!/bin/sh\ntouch "{marker}"\n')
    script.chmod(0o755)
    hostile = dict(env, PATH=f"{root}:/usr/bin:/bin", GIT_DIR=str(main / ".git"),
                   GIT_OBJECT_DIRECTORY=str(root / "absent"), GIT_TRACE=str(marker), GIT_EXTERNAL_DIFF=str(script),
                   GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="core.fsmonitor",
                   GIT_CONFIG_VALUE_0=str(script))

    def cmd(where=lane, oid=base):
        return [src, "-C", where, "lane", "snapshot", "--base", oid, "--json"]

    def expect(reason=None, where=lane, oid=base, names=None, head=base):
        before = state(root)
        result = subprocess.run(cmd(where, oid), env=hostile, capture_output=True)
        assert not result.stderr and not marker.exists() and state(root) == before
        expected = (dict(state="unknown", reason=reason) if reason else
                    dict(state="known", head=head, base=oid, paths=names or []))
        assert result.returncode == (2 if reason else 0), (result.returncode, result.stdout[:200])
        assert len(result.stdout) <= 262144 and json.loads(result.stdout) == expected, result.stdout[:200]

    expect()
    for args in (cmd()[:-1], cmd() + [script], [src, *cmd()[3:]]):
        result = subprocess.run(args, env=env, capture_output=True)
        assert result.returncode == 129 and not result.stdout
    for where in (main, root, lane / "missing"):
        expect("not_lane", where)
    sub = lane / "sub"
    sub.mkdir()
    expect("not_lane", sub)
    shutil.copy(lane / ".git", sub)
    expect("not_lane", sub)
    shutil.rmtree(sub)
    for oid in ("HEAD", "HEAD~1", "main", base[:10], unrelated, git("rev-parse", "HEAD:tracked"),
                "0" * len(base), ";touch " + str(marker)):
        expect("base", oid=oid)
    git("tag", "-am", "tag", "tag")
    expect("base", oid=git("rev-parse", "refs/tags/tag"))
    (lane / "tracked").write_text("unstaged")
    for flag in ("assume-unchanged", "skip-worktree"):
        git("update-index", "--" + flag, "tracked", cwd=lane)
        expect("unsupported")
        git("update-index", "--no-" + flag, "tracked", cwd=lane)
    expect(names=["tracked"])
    git("restore", "tracked", cwd=lane)
    if fmt == "sha256":
        return

    changes = root / "changes"
    git("worktree", "add", "-q", "--detach", changes)
    (changes / "duplicate").write_text("copy")
    git("add", "duplicate", cwd=changes)
    git("mv", "tracked", "committed", cwd=changes)
    git("commit", "-qm", "move", cwd=changes)
    git("mv", "second", "staged", cwd=changes)
    (changes / "delete").unlink()
    (changes / "edit").write_text("unstaged\n")
    (changes / "dir").mkdir()
    for name in ("z", "a\nb"):
        (changes / "dir" / name).touch()
    expect(where=changes, head=git("rev-parse", "HEAD", cwd=changes),
           names=["committed", "copy", "delete", "dir/a\nb", "dir/z",
                  "duplicate", "edit", "second", "staged", "tracked"])

    git("config", "core.ignoreCase", "true")
    (lane / "Hidden").write_text("private payload")
    expect()
    (lane / "Hidden").unlink()
    (lane / "hidden").write_text("private payload")
    (lane / "tracked").write_text("new private payload")
    (lane / ' "é\n').write_text("private payload")
    git("config", "core.fsmonitor", script)
    git("config", "diff.external", script)
    git("config", "diff.local.textconv", script)
    (lane / ".gitattributes").write_text("tracked diff=local filter=local\n")
    expect(names=[' "é\n', ".gitattributes", "tracked"])
    git("config", "filter.local.clean", script)
    expect("unsupported")
    git("config", "--unset", "filter.local.clean")
    git("config", "extensions.unknown", "true")
    expect("unsupported")
    git("config", "--unset", "extensions.unknown")
    git("config", "remote.origin.promisor", "true")
    expect("unsupported")
    git("config", "--unset", "remote.origin.promisor")
    git("config", "--unset", "core.fsmonitor")
    (lane / ".gitattributes").unlink()
    (lane / ' "é\n').unlink()
    (lane / "tracked").write_text("private payload\n")

    link = lane / "escape"
    link.symlink_to(main, target_is_directory=True)
    expect("unsupported")
    link.unlink()
    link.symlink_to(main / "tracked")
    expect("unsupported")
    link.unlink()
    bad = os.fsencode(lane) + b"/bad\xff"
    try:
        open(bad, "wb").close()
    except OSError as exc:
        assert exc.errno in (errno.EILSEQ, errno.EINVAL)
    else:
        expect("unsupported")
        os.unlink(bad)
    git("init", "-q", sub)
    expect("unsupported")
    shutil.rmtree(sub)
    git("update-index", "--add", "--cacheinfo", f"160000,{base},module", cwd=lane)
    expect("unsupported")
    git("update-index", "--force-remove", "module", cwd=lane)
    git("mv", "tracked", "temp", cwd=lane)
    git("mv", "temp", "Tracked", cwd=lane)
    expect("unsupported")
    git("reset", "--hard", "-q", base, cwd=lane)
    os.rename(lane / "tracked", lane / "Tracked")
    expect("unsupported")
    os.rename(lane / "Tracked", lane / "tracked")

    sub.mkdir()
    for i in range(4097):
        (sub / str(i)).touch()
    expect("limit")
    shutil.rmtree(sub)
    sub.mkdir()
    for i in range(1300):
        (sub / ("x" * 210 + str(i))).touch()
    expect("limit")
    shutil.rmtree(sub)

    moved = git("commit-tree", "HEAD^{tree}", "-p", base, "-m", "move")
    gate = admin / "order"
    git("config", "diff.orderFile", gate)
    (lane / "tracked").write_text("staged")
    git("add", "tracked", cwd=lane)
    for target in ("index", "HEAD", ".git", "config"):
        os.mkfifo(gate)
        with subprocess.Popen(cmd(), env=hostile, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
            deadline = time.monotonic() + 60
            try:
                while True:
                    try:
                        fd = os.open(gate, os.O_WRONLY | os.O_NONBLOCK)
                        break
                    except OSError as exc:
                        assert exc.errno == errno.ENXIO and p.poll() is None and time.monotonic() < deadline
                        time.sleep(0.002)
                gate.unlink()
                gate.touch()
                if target == "HEAD":
                    (admin / "HEAD").write_text(moved + "\n")
                elif target == "config":
                    os.utime(main / ".git" / "config")
                elif target == ".git":
                    os.utime(lane / ".git")
                else:
                    os.utime(admin / "index")
                os.close(fd)
                out, err = p.communicate(timeout=60)
                assert p.returncode == 2 and not err and json.loads(out) == dict(state="unknown", reason="unstable"), out
            finally:
                if p.poll() is None:
                    p.kill()
        gate.unlink()
        (admin / "HEAD").write_text(base + "\n")


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp).resolve(), algorithm)
