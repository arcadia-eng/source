from contextlib import contextmanager
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile


GIT = "git"
SRC = Path(sys.argv[1] if len(sys.argv) > 1 else "bin/src").resolve()
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
           GIT_AUTHOR_NAME="Test", GIT_AUTHOR_EMAIL="test@example.org", GIT_AUTHOR_DATE="1700000000 +0130",
           GIT_COMMITTER_NAME="Test", GIT_COMMITTER_EMAIL="test@example.org", GIT_COMMITTER_DATE="1700000000 +0130")
NATIVE = dict(ENV, PATH="")


def run(repo, *args, data=None, env=ENV, ok=True):
    p = subprocess.run(args, cwd=repo, input=data, capture_output=True, env=env, timeout=15)
    assert (p.returncode == 0) == ok and p.returncode != 127 and p.returncode >= 0, (args, data, p)
    return p


def git(repo, *args):
    return run(repo, GIT, *args).stdout.decode().strip()


def snapshot(repo):
    root = repo / ".git"
    files = [root / "HEAD", root / "packed-refs", *root.glob("refs/**/*"), *root.glob("logs/**/*")]
    return {f.relative_to(root): f.read_bytes() for f in files if f.is_file()}


def sandbox():
    pairs = ("core.hooksPath=/dev/null", "core.fsmonitor=false", "maintenance.auto=false", "gc.auto=0",
             "core.quotepath=false", "core.lockfilePid=true", "core.fsync=committed", "core.fsyncMethod=batch")
    env = dict(NATIVE, GIT_CONFIG_COUNT=str(len(pairs)))
    for i, pair in enumerate(pairs):
        env[f"GIT_CONFIG_KEY_{i}"], env[f"GIT_CONFIG_VALUE_{i}"] = pair.split("=", 1)
    return env


@contextmanager
def prepared(repo, commands):
    with subprocess.Popen([SRC, "update-ref", "--stdin"], cwd=repo, env=NATIVE, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as writer:
        try:
            writer.stdin.write((commands + "prepare\n").encode())
            writer.stdin.flush()
            assert select.select([writer.stdout], [], [], 5)[0] and writer.stdout.readline() == b"prepare: ok\n"
            yield writer
        finally:
            if writer.poll() is None:
                writer.kill()


def check(root, fmt):
    real, native = root / "git", root / "src"
    git(root, "init", "-qb", "main", "--object-format=" + fmt, real)
    git(real, "commit", "-qm", "one", "--allow-empty")
    a = git(real, "rev-parse", "HEAD")
    git(real, "commit", "-qm", "two", "--allow-empty")
    b = git(real, "rev-parse", "HEAD")
    tree = git(real, "rev-parse", "HEAD^{tree}")
    zero = "0" * len(a)
    x, y, z = "refs/heads/x", "refs/heads/y", "refs/heads/z"
    shutil.copytree(real, native)

    def both(*args):
        for repo in (real, native):
            git(repo, *args)

    def parity(*args, data=None, ok=True, env=NATIVE, updated=None):
        before = snapshot(native)
        wire = data.encode() if data is not None else None
        expected = run(real, GIT, "update-ref", *args, data=wire, ok=ok)
        opts = ["--json"] if updated is not None else []
        actual = run(native, SRC, "update-ref", *opts, *args, data=wire, env=env, ok=ok)
        if updated is None:
            assert actual.stdout == expected.stdout, (actual, expected)
        else:
            result = json.loads(actual.stdout)
            assert not actual.stderr and result["ok"] == ok, actual
            if ok:
                assert result["updated"] == updated, actual
            else:
                assert result["error"], actual
        state = snapshot(native)
        assert state == snapshot(real), (args, data, state.items() ^ snapshot(real).items())
        assert ok or state == before, (args, data)
        assert not list((native / ".git").rglob("*.lock")), args

    try:
        parity("-m", "  create\t x\nnow ", x, a, zero, env=sandbox(), updated=[x])
        parity(x, b, zero, ok=False, updated=[])
        parity(x, b, a)
        parity(x, zero, zero, ok=False)
        parity("-d", x, a, ok=False)
        parity(x, zero, b)
        parity("-d", x)
        parity(x, "HEAD", "")
        parity("-d", x, zero)
        parity(x, "f" * len(a), ok=False)
        parity(x, tree, ok=False)
        parity("refs/heads/../escape", a, ok=False)
        parity("-m", "reset", "HEAD", a, b)
        parity("refs/heads/main", b, a)
        parity("--no-deref", "HEAD", a, b)
        parity("HEAD", b, a)
        both("symbolic-ref", "HEAD", "refs/heads/main")
        parity("-d", "HEAD", b)
        parity("HEAD", b, zero)
        both("config", "core.logAllRefUpdates", "false")
        parity(x, b)
        parity("--create-reflog", x, a)
        parity(x, b)
        both("config", "core.logAllRefUpdates", "always")
        parity("refs/custom/data", tree, zero)
        both("config", "core.logAllRefUpdates", "true")
        both("symbolic-ref", "refs/heads/alias", "refs/heads/main")
        parity("refs/heads/alias", a, b)
        parity("refs/heads/alias", b, a)
        both("symbolic-ref", "refs/heads/alias", x)
        parity("-m", "via alias", "refs/heads/alias", a, b)
        parity("--no-deref", "refs/heads/alias", b, a)
        parity("--stdin", data=f"start\nverify {y}\nupdate {x} {b} {a}\ncreate {z} {a}\nprepare\ncommit\n")
        parity("--stdin", data=f"update {x} {a}\ndelete {z} {a}\nverify {y} {zero}\n", updated=[x, z])
        parity("--stdin", "-z", data=f"start\0create {y}\0{b}\0update {x}\0{b}\0\0verify {z}\0\0prepare\0commit\0")
        parity("--stdin", "-z", data=f"delete {y}\0\0update {x}\0{a}\0{b}\0")
        parity("--stdin", data=f"start\ndelete {x}\ncreate {z} {b}\nprepare\nabort\n")
        parity("--stdin", data=f"start\nupdate {x} {b}\n")
        parity("--stdin", data=f"start\nupdate {x} {b}\nprepare\nabort\nstart\nverify {x} {a}\ncommit\n", updated=[])
        for tail in (f"verify {x} {b}", f"update {x} {a} {b}", f"create {x} {b}", f"delete {x} {zero}",
                     f"delete {x} {b}", f"create {y} {a}", f"create {y}/child {b}", f"update {x} {tree}",
                     f"update {x} {b}\nupdate {x} {a}", f"update HEAD {a}\nupdate refs/heads/main {a}"):
            parity("--stdin", data=f"create {y} {b}\n{tail}\n", ok=False, updated=[])
        parity("--stdin", data=f"create {y} {a}\nupdate {x} {b}", ok=False)
        parity("--stdin", "-z", data=f"create {y}\0{b}\0update {x}\0{b}\0", ok=False)
        parity("--stdin", data=f"start\ncreate {y} {b}\nprepare\ndelete {x}\n", ok=False)
        both("tag", "-a", "tag", "-m", "peeled", a)
        both("branch", "nested/packed", b)
        both("pack-refs", "--all")
        parity(x + "/child", b, ok=False)
        parity("refs/heads/nested", b, ok=False)
        parity("--stdin", data=f"delete refs/tags/tag\nupdate {x} {b} {b}\n", ok=False)
        parity(x, b, a)
        parity("--stdin", data=f"delete refs/tags/tag\ndelete {x} {b}\ncreate {y} {a}\n")
        parity("-d", "refs/heads/nested/packed", b)
        parity("refs/heads/nested", b)
        before = snapshot(native)
        for lock in ("packed-refs.lock", y + ".lock"):
            path = native / ".git" / lock
            path.write_bytes(b"other writer")
            run(native, SRC, "update-ref", "--stdin", env=NATIVE, ok=False, data=f"create {x} {a}\ndelete {y}\n".encode())
            assert path.read_bytes() == b"other writer"
            path.unlink()
            assert snapshot(native) == before
        with prepared(native, f"create {x} {a}\nupdate {y} {b} {a}\n") as writer:
            for name in (x, y):
                assert (native / ".git" / (name + ".lock")).exists()
                run(native, SRC, "update-ref", name, b, env=NATIVE, ok=False)
            assert not (native / ".git" / x).exists() and git(native, "rev-parse", y) == a
            assert writer.communicate(b"abort\n", timeout=5) == (b"abort: ok\n", b"")
            assert writer.returncode == 0 and snapshot(native) == before
        both("config", "core.logAllRefUpdates", "false")
        with prepared(native, f"create {x} {b}\ncreate {z} {a}\n") as writer:
            git(native, "update-ref", z + "/child", b)
            conflict = snapshot(native)
            writer.communicate(b"commit\n", timeout=5)
            assert writer.returncode == 128
            assert snapshot(native) == {k: v for k, v in conflict.items() if k.suffix != ".lock"}
            git(native, "update-ref", "-d", z + "/child")
        both("config", "core.logAllRefUpdates", "true")
        cfg = native / ".git/config"
        saved = cfg.read_bytes()
        try:
            cfg.write_bytes(saved + b"\n[core]\n\trepositoryformatversion = 99\n")
            run(native, SRC, "update-ref", x, b, env=ENV, ok=False)
            assert snapshot(native) == before
        finally:
            cfg.write_bytes(saved)
        hook = native / ".git/hooks/reference-transaction"
        hook.write_text("#!/bin/sh\nexit 1\n")
        hook.chmod(0o755)
        run(native, SRC, "update-ref", "--stdin", env=ENV, data=f"create {x} {b}\n".encode(), ok=False)
        assert snapshot(native) == before
        hook.unlink()
        parity("-mdelegated", x, b, env=ENV)
        reftable = root / "table"
        if not subprocess.run([GIT, "init", "-q", "--ref-format=reftable", "--object-format=" + fmt, reftable],
                              cwd=root, env=ENV, capture_output=True).returncode:
            try:
                git(reftable, "commit", "-qm", "table", "--allow-empty")
                run(reftable, SRC, "update-ref", "--stdin", data=f"create {x} HEAD\n".encode(), env=ENV)
                assert git(reftable, "rev-parse", x) == git(reftable, "rev-parse", "HEAD")
            finally:
                git(reftable, "fsck", "--full", "--strict")
    finally:
        both("fsck", "--full", "--strict")


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory(dir=SRC.parents[1]) as tmp:
        check(Path(tmp), algorithm)
    print(f"update-ref {algorithm}: parity, transaction locks, rollback and fsck passed")
