import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


SRC = Path(sys.argv[1]).resolve()
WRAPPER = Path(__file__).resolve().parents[1] / "contrib/git-wrapper"
GIT = shutil.which("git")


def check(root):
    oracle, repo = root / "git repo", root / "source repo"
    trace = root / "trace"
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env.pop("SOURCE_GIT_WRAPPER_ACTIVE", None)
    env.update(HOME=str(root), XDG_CONFIG_HOME=str(root), LC_ALL="C", GIT_CONFIG_NOSYSTEM="1",
               GIT_AUTHOR_DATE="1700000000 +0000", GIT_COMMITTER_DATE="1700000000 +0000")
    wrapped = env | {"PATH": os.pathsep.join((str(WRAPPER), str(SRC.parent), env["PATH"])), "GIT_TRACE": str(trace)}

    def run(at, *args, settings=env, data=b""):
        result = subprocess.run(args, cwd=at, env=settings, input=data, capture_output=True, timeout=10)
        return result.returncode, result.stdout, result.stderr

    def git(at, *args):
        code, out, err = run(at, GIT, *args)
        assert not code, (args, code, err)
        return out

    def compare(*args, prefix=(), settings=wrapped, code=0, data=b""):
        expected = run(oracle, GIT, *args, data=data)
        trace.write_bytes(b"")
        actual = run(root if prefix else repo, "git", *prefix, *args, settings=settings, data=data)
        assert actual == expected and (code is None or actual[0] == code), (args, expected, actual)
        return trace.read_bytes()

    def write(name, text):
        for at in (oracle, repo):
            (at / name).write_text(text)

    for at in (oracle, repo):
        git(root, "init", "-q", "-b", "main", str(at))
        git(at, "config", "user.name", "Ada")
        git(at, "config", "user.email", "ada@example.org")
    write("tracked", "base\n")
    write(".gitignore", "cache\n")
    write(".sourceinclude", "cache\n")
    write("cache", "private\n")
    log = compare("add", "-A", prefix=("-C", ".", "-C" + repo.name))
    assert b"built-in: git add" not in log and b"built-in: git stage" not in log, log
    compare("commit", "-qm", "base")
    compare("commit", "-qm", "empty", code=1)
    compare("rev-parse", "--verify", "HEAD")
    cow = json.loads(subprocess.check_output([SRC, "doctor", "--json"], cwd=repo, env=env))["cow_supported"]
    for prefix, name in [((), "first"), (("-C", repo.name), "second")]:
        log = compare("worktree", "add", "--detach", name, prefix=prefix)
        if cow:
            assert b"built-in: git worktree add" not in log, log
        assert (repo / name / "tracked").read_text() == "base\n"
        assert not (repo / name / "cache").exists()
        assert not git(repo / name, "status", "--porcelain")
        compare("worktree", "remove", name)

    write("new name", "next\n")
    assert b"built-in: git stage -N" in compare("add", "-N", "new name")
    assert b"built-in: git status" in compare("status")
    compare("add", "new name")
    status = ("status", "--porcelain=v2", "--branch")
    assert b"built-in: git status" not in compare(*status)
    assert b"built-in: git status" in compare("--literal-pathspecs", *status)
    assert b"built-in: git status" in compare(*status, settings=wrapped | {"SOURCE_GIT_WRAPPER_ACTIVE": "1"})
    compare("commit", "-m", "change")
    compare("-c", "user.name=X", "commit", "-qm", "identity", "--allow-empty", prefix=("-C", repo.name))
    compare("rev-parse", "--verify", "HEAD")
    compare("update-ref", "refs/heads/topic", "HEAD")
    compare("for-each-ref")
    compare("reset", "--soft", "HEAD^")
    compare("diff-tree", "--no-commit-id", "-r", "HEAD")
    write("tracked", "edited\n")
    compare("mv", "tracked", "new name", code=128)
    compare("restore", "--", "tracked")
    assert (repo / "tracked").read_text() == "base\n"
    compare("mv", "new name", "renamed")
    compare("diff-index", "--cached", "HEAD")
    compare("rm", "renamed", code=1)
    compare("rm", "-f", "renamed")
    compare("ls-files", "--stage")
    compare("check-ignore", "cache")
    compare("config", "--get", "user.name")
    compare("hash-object", "--stdin", data=b"bytes\0here")
    compare("write-tree")
    compare("read-tree", "HEAD")
    compare("diff-index", "--cached", "HEAD")
    write("discard", "untracked\n")
    compare("clean", "-f")
    assert not (repo / "discard").exists() and (repo / "cache").exists()
    compare("status", "-h", code=None)
    compare("status", "--porcelain", "--json", code=129)


with tempfile.TemporaryDirectory() as directory:
    check(Path(directory))
print("Git wrapper parity passed")
