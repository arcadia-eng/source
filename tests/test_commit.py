import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC = str(Path(sys.argv[1]).resolve())
GIT = "git"
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(GIT_CONFIG_NOSYSTEM="1", LC_ALL="C", GIT_AUTHOR_DATE="1704283200 -0330",
           GIT_COMMITTER_DATE="1704293200 +0545")


def run(repo, *args, data=b"", env=ENV, status=0):
    p = subprocess.run(args, cwd=repo, input=data, capture_output=True, env=env)
    assert p.returncode == status, (repo, args, p.returncode, p.stdout, p.stderr)
    return p.stdout


def git(repo, *args, **kw):
    return run(repo, GIT, *args, **kw).decode().strip()


def commit(repo, *args, delegate=False, env=ENV, **kw):
    return run(repo, SRC, "commit", *args, env=env if delegate else env | {"PATH": ""}, **kw)


def parity(native, oracle, *args, env=ENV, data=b"", quiet=False, delegate=False):
    git(oracle, "commit", "-q", *args, env=env, data=data)
    result = commit(native, "-q" if quiet else "--json", *args, env=env, data=data, delegate=delegate)
    oid, tree, *parents = git(oracle, "show", "-s", "--format=%H %T %P").split()
    if quiet:
        assert not result, result
    else:
        assert json.loads(result) == dict(oid=oid, tree=tree, parents=parents, ref="refs/heads/main"), result
    assert git(native, "rev-parse", "HEAD") == oid
    for log in (".git/logs/HEAD", ".git/logs/refs/heads/main"):
        assert (native / log).read_bytes() == (oracle / log).read_bytes(), log
    return oid


def direct(root, native, oracle, base, env):
    bare = root / "bare"
    git(root, "clone", "-q", "--bare", str(native), str(bare))
    git(bare, "repack", "-adq")
    git(bare, "pack-refs", "--all")
    host = root / "payload"
    host.write_bytes(bytes(range(256)) * 520)
    link = root / "target"
    link.write_bytes(b"../pkg/sub/file")
    blob = git(oracle, "hash-object", "-w", str(host))
    target = git(oracle, "hash-object", "-w", str(link))
    original = git(oracle, "rev-parse", "HEAD:pkg.txt")
    for mode, oid, path in [("100755", blob, "pkg/sub/file"), ("100644", blob, "new/deep/a"),
                            ("120000", target, "new/link"), ("100755", original, "pkg.txt")]:
        git(oracle, "update-index", "--add", "--cacheinfo", f"{mode},{oid},{path}")
    git(oracle, "update-index", "--force-remove", "gone/only", "pkg/drop")
    git(oracle, "commit", "-qm", "patch", env=env)
    oid, tree = git(oracle, "show", "-s", "--format=%H %T").split()
    (native / "pkg.txt").write_bytes(b"staged")
    git(native, "add", "pkg.txt")
    (native / "pkg.txt").write_bytes(b"dirty")
    index = native / ".git/index"
    before = index.read_bytes()
    os.utime(index, ns=(1000000000, index.stat().st_mtime_ns))
    index_state = index.stat()
    (native / ".git/index.lock").touch()
    for repo in (native, bare):
        args = ("--tree-only", "--from", "main" if repo == native else base, "--json", "-m", "patch",
                "--put", f"new/link={link}", "--rm", "gone/only", "--mode", "new/link=120000",
                "--put", f"new/deep/a={host}", "--mode", "pkg.txt=100755", "--mode", "pkg/sub/file=100755",
                "--put", f"pkg/sub/file={host}", "--rm", "pkg/drop")
        expected = dict(oid=oid, tree=tree, parents=[base], ref=None)
        assert json.loads(commit(repo, *args, env=env)) == expected
        assert git(repo, "rev-parse", "HEAD") == base
        ref = "refs/heads/main"
        assert json.loads(commit(repo, *args, "--ref", ref, env=env)) == expected | {"ref": ref}
        commit(repo, "--tree-only", "--from", base, "--ref", ref, "-m", "stale", status=128)
        commit(repo, "--tree-only", "--from", oid, "--ref", ref, "--put", f"a/GIT~1./b={host}", "-m", "bad", status=128)
        assert git(repo, "rev-parse", "HEAD") == oid
    assert not (bare / "index").exists()
    assert index.stat() == index_state and index.read_bytes() == before
    assert (native / "pkg.txt").read_bytes() == b"dirty"
    assert not (native / "new").exists() and (native / "gone/only").exists()
    (native / ".git/index.lock").unlink()
    git(bare, "fsck", "--full", "--strict")


def check(root, alg):
    native, oracle = root / "native", root / "oracle"
    global_config = root / "global"
    global_config.write_text("[user]\nname = Alice\nemail = global@example.org\n")
    ENV["GIT_CONFIG_GLOBAL"] = str(global_config)
    for repo in (native, oracle):
        git(root, "init", "-q", "-b", "main", "--object-format=" + alg, str(repo))
        git(repo, "config", "user.email", "local@example.org")
        for path in ("pkg/sub/file", "pkg/drop", "pkg.txt", "gone/only", "keep/sub/a", "a/b"):
            (repo / path).parent.mkdir(parents=True, exist_ok=True)
            (repo / path).write_text(path)
        git(repo, "add", ".")
    parity(native, oracle, "-m", "initial")
    env = ENV | dict(GIT_AUTHOR_NAME="Ada", GIT_AUTHOR_EMAIL="a@example.org",
                     GIT_COMMITTER_NAME="Lee", GIT_COMMITTER_EMAIL="l@example.org")
    for repo in (native, oracle):
        git(repo, "update-index", "--index-version=4")
        git(repo, "write-tree")
        (repo / "pkg/sub/file").write_bytes(b"staged content")
        git(repo, "add", "pkg/sub/file")
        (repo / "pkg/sub/file").write_bytes(b"not staged")
    parity(native, oracle, "-m", "  two    words\nnext", "-m", "body\n\n\nend  ", env=env)
    parity(native, oracle, "--amend", "-F", "-", data=b"\nrevised  \r\n\r\nbody\n")
    commit(native, "-m", "no changes", status=1)
    commit(native, "--allow-empty", "-m", "", status=1)
    msg = root / "message"
    msg.write_text("from file\n\n# literal\n")
    parity(native, oracle, "--allow-empty", "-F", str(msg), "--author=Pat <p@example.org>",
           "--date=2023-10-12T10:12:34-04:00")
    parity(native, oracle, "--allow-empty", "--allow-empty-message", "-m", "", quiet=True)
    hook = native / ".git/hooks/pre-commit"
    hook.write_text("#!/bin/sh\nexit 1\n")
    hook.chmod(0o755)
    commit(native, "--allow-empty", "-m", "blocked", delegate=True, status=1)
    parity(native, oracle, "--allow-empty", "--no-verify", "-m", "skip hook")
    git(native, "config", "core.hooksPath", os.devnull)
    git(native, "config", "commit.gpgsign", "true")
    commit(native, "--allow-empty", "-m", "do not sign", status=127)
    git(native, "config", "commit.gpgsign", "false")
    parity(native, oracle, "-a", "-m", "all", delegate=True, quiet=True)
    base = parity(native, oracle, "--allow-empty", "-m", "ready")
    lock = native / ".git/index.lock"
    lock.write_bytes(b"another writer")
    commit(native, "--allow-empty", "-m", "locked", status=128)
    assert lock.read_bytes() == b"another writer"
    lock.unlink()
    detached = root / "detached"
    git(native, "worktree", "add", "--detach", "-q", str(detached))
    result = json.loads(commit(detached, "--allow-empty", "-m", "detached", "--json"))
    assert result["ref"] == "HEAD" and result["parents"] == [base]
    assert git(detached, "rev-parse", "HEAD") == result["oid"] and git(native, "rev-parse", "HEAD") == base
    git(detached, "fsck", "--full", "--strict")
    direct(root, native, oracle, base, env)
    for repo in (native, oracle):
        git(repo, "fsck", "--full", "--strict")


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory(dir=Path.cwd()) as directory:
        check(Path(directory), algorithm)
    print(f"commit parity and strict fsck: {algorithm} passed")
