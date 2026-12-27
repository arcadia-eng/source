import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


SRC = str(Path(sys.argv[1]).resolve())
GIT = "git"
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_AUTHOR_NAME="Test", GIT_AUTHOR_EMAIL="test@example.org",
           GIT_COMMITTER_NAME="Test", GIT_COMMITTER_EMAIL="test@example.org", GIT_COMMITTER_DATE="1700000000 +0000")


def run(repo, *args, native=False, code=0):
    env = dict(ENV, HOME=str(repo.parent))
    if native:
        env.update(PATH="")
    result = subprocess.run(args, cwd=repo, env=env, capture_output=True)
    assert result.returncode == code, (repo, args, result.returncode, result.stdout, result.stderr)
    return result.stdout


def git(repo, *args):
    return run(repo, GIT, *args)


def files(repo):
    return {p.relative_to(repo): (os.readlink(p) if p.is_symlink() else (p.read_bytes(), p.stat().st_mode & 0o111))
            for p in repo.rglob("*") if ".git" not in p.relative_to(repo).parts and (p.is_symlink() or p.is_file())}


def state(repo):
    admin = repo / ".git"
    logs = [(p.relative_to(admin), p.read_bytes())
            for p in sorted((admin / "logs").rglob("*")) if p.is_file()]
    orig = admin / "ORIG_HEAD"
    return (git(repo, "rev-parse", "HEAD"), (admin / "HEAD").read_bytes(), orig.read_bytes() if orig.exists() else None,
            git(repo, "ls-files", "--stage", "-z"), files(repo), logs)


def check(root, fmt):
    repo, oracle = root / "native", root / "git"
    git(root, "init", "-qb", "main", "--object-format=" + fmt, str(repo))
    (repo / ".gitattributes").write_text("* text=auto\n")
    (repo / "dir").mkdir()
    (repo / "dir/a").write_text("one\n")
    (repo / "stable").write_text("constant\n")
    (repo / "gone").write_bytes(b"old\x00data")
    (repo / "link").symlink_to("gone")
    git(repo, "add", ".")
    git(repo, "commit", "-qm", "base")
    git(repo, "tag", "base")
    (repo / "dir/a").write_text("two\n")
    (repo / "dir/a").chmod(0o755)
    (repo / "gone").unlink()
    (repo / "link").unlink()
    (repo / "link").symlink_to("stable")
    (repo / "new/deep").mkdir(parents=True)
    (repo / "new/deep/added").write_text("new\n")
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "tip")
    git(repo, "tag", "tip")
    if fmt == "sha256":
        git(repo, "update-index", "--index-version=4")
        git(repo, "repack", "-adq")
        git(repo, "prune-packed")
    shutil.copytree(repo, oracle, symlinks=True)

    def compare(*args, json_mode=False, fallback=False):
        if fallback:
            refused(*args)
        expected = git(oracle, *args)
        opts = ["--json"] if json_mode else []
        output = run(repo, SRC, "-C", str(repo), args[0], *opts, *args[1:], native=not fallback)
        if json_mode:
            data = json.loads(output)
            if args[0] == "reset" and "--" not in args:
                assert data["head"] == git(oracle, "rev-parse", "HEAD").decode().strip()
        else:
            assert output == expected, (args, output, expected)
        actual, expected = state(repo), state(oracle)
        assert actual == expected, (args, [(a, b) for a, b in zip(actual, expected) if a != b])

    def identity(p):
        s = p.stat()
        return s.st_ino, s.st_mtime_ns, s.st_ctime_ns

    stable = identity(repo / "stable")
    stat_cache = git(repo, "ls-files", "--debug", "stable")
    index = repo / ".git/index"
    before = identity(index)
    compare("reset", "--soft", "HEAD~1")
    assert identity(index) == before
    compare("reset", "--mixed", "ORIG_HEAD")
    compare("reset", "-q", "base", json_mode=True)
    assert git(repo, "ls-files", "--debug", "stable") == stat_cache
    compare("reset", "--hard", "tip")
    for p in (repo, oracle):
        (p / "keep").write_text("untracked\n")
        (p / "dir/a").write_text("staged\n")
        (p / "extra").write_text("staged addition\n")
        git(p, "add", "dir/a", "extra")
        (p / "dir/a").write_text("local\n")
    compare("restore", "--", "dir/a")
    compare("reset", "--", "dir/a", "extra")
    compare("reset", "-q", "base", "--", "dir", "gone")
    compare("restore", "--staged", "dir/a")
    compare("restore", "-W", "--source=base", "--", "dir")
    tree = git(repo, "rev-parse", "tip^{tree}").decode().strip()
    compare("restore", "-SW", "-s", tree, "dir/a", "gone", json_mode=True)
    compare("restore", "-S", "--worktree", "--source=base", "new", "link")
    assert not (repo / "new").exists()
    compare("restore", "-SW", ".")
    for p in (repo, oracle):
        (p / "link").unlink()
        (p / "dir/a").write_text("unstaged\n")
        (p / "added").write_text("staged\n")
        git(p, "add", "added")
    compare("reset", "--hard")
    compare("reset", "--hard", "HEAD^")
    assert not (repo / "new").exists()
    assert identity(repo / "stable") == stable
    for p in (repo, oracle):
        git(p, "checkout", "-q", "--detach")
    compare("reset", "--hard", "--quiet", "tip")
    compare("reset")
    git(oracle, "fsck", "--full", "--strict")

    def refused(*args, code=127):
        before = (index.read_bytes(), files(repo), (repo / ".git/HEAD").read_bytes())
        run(repo, SRC, *args, native=code == 127, code=code)
        assert before == (index.read_bytes(), files(repo), (repo / ".git/HEAD").read_bytes())
        assert not list((repo / ".git").glob("src-reset-*"))

    for rule in ("filter=sample", "eol=crlf", "ident"):
        for p in (repo, oracle):
            (p / "dir/.gitattributes").write_text(f"* {rule}\n")
        for args in (("restore", "dir/a"), ("reset", "--hard")):
            for p in (repo, oracle):
                (p / "dir/a").write_text("local\n")
            compare(*args, fallback=True)
    for p in (repo, oracle):
        (p / "dir/.gitattributes").unlink()
        (p / ".gitattributes").write_text("* eol=crlf\n")
        git(p, "add", ".gitattributes")
        (p / ".gitattributes").write_text("* text=auto\n")
        (p / "dir/a").unlink()
    compare("restore", "dir/a", fallback=True)
    compare("reset", "--hard", fallback=True)
    for p in (repo, oracle):
        (p / ".gitattributes").write_text("* -text\n")
        git(p, "add", ".gitattributes")
    compare("restore", "-SW", ".gitattributes", fallback=True)
    git(repo, "fsck", "--full", "--strict")
    git(repo, "checkout", "-q", "main")
    (repo / "dir/a").write_text("uncommitted\n")
    for name in ("index", "HEAD", "refs/heads/main", "ORIG_HEAD"):
        lock = repo / (".git/" + name + ".lock")
        lock.write_text("busy")
        refused("reset", "--hard", "tip", code=128)
        assert lock.read_text() == "busy"
        lock.unlink()
    logs = repo / ".git/logs"
    logs.rename(root / "logs")
    logs.symlink_to(root / "logs")
    before = (root / "logs/HEAD").read_bytes()
    refused("reset", "--hard", "tip", code=128)
    assert (root / "logs/HEAD").read_bytes() == before
    logs.unlink()
    (root / "logs").rename(logs)
    orig = repo / ".git/ORIG_HEAD"
    orig.unlink()
    orig.mkdir()
    refused("reset", "--hard", "tip", code=128)
    orig.rmdir()
    outside = root / "outside"
    (repo / "dir").rename(outside)
    (repo / "dir").symlink_to(outside)
    refused("restore", "dir/a")
    refused("reset", "--hard", "tip")
    refused("restore", "--", "../outside/a")
    assert (outside / "a").read_text() == "uncommitted\n"
    (repo / "dir").unlink()
    outside.rename(repo / "dir")
    refused("restore", "--ours", "dir/a")
    refused("restore", "--theirs", "dir/a")
    refused("restore", "--merge", "dir/a")
    refused("reset", "--keep")
    for key, value in (("core.autocrlf", "input"), ("core.autocrlf", "true"), ("core.eol", "crlf"),
                       ("core.sparseCheckout", "true"),
                       ("filter.driver.clean", "cat"), ("filter.driver.smudge", "cat")):
        git(repo, "config", key, value)
        refused("restore", "dir/a")
        refused("reset", "--hard", "tip")
        git(repo, "config", "--unset", key)
    git(repo, "update-index", "--split-index")
    refused("reset", "--hard", "tip")
    git(repo, "update-index", "--no-split-index")
    oid = git(repo, "rev-parse", "tip").decode().strip()
    git(repo, "update-index", "--add", "--cacheinfo", f"160000,{oid},sub")
    refused("reset", "--hard")
    git(repo, "update-index", "--force-remove", "sub")
    (repo / "new").write_text("file not directory")
    git(repo, "add", "new")
    refused("restore", "--staged", "--source=tip", "new/deep/added")
    run(repo, SRC, "restore", "--staged", "--source=tip", "new/deep/added")
    assert git(repo, "ls-files", "new") == b"new/deep/added\n"
    git(repo, "reset", "-q", "--", "new")
    (repo / "new").unlink()
    git(repo, "mv", "stable", "STABLE")
    refused("reset", "--hard")
    run(repo, SRC, "reset", "--hard", "-q")
    assert (repo / "stable").read_bytes() == b"constant\n"
    (repo / "dir/a").write_text("local\n")
    blob = git(repo, "rev-parse", ":dir/a").strip()
    entries = b"0 " + b"0" * len(blob) + b"\tdir/a\n100644 " + blob + b" 2\tdir/a\n"
    subprocess.run([GIT, "update-index", "--index-info"], input=entries, cwd=repo, env=ENV, check=True)
    refused("restore", "--staged", "dir/a")
    refused("reset", "--hard")
    git(repo, "reset", "--quiet", "--", "dir/a")
    git(repo, "config", "core.autocrlf", "true")
    run(repo, SRC, "restore", "dir/a")
    assert (repo / "dir/a").read_text() == "one\n"
    run(repo, SRC, "reset", "--hard", "--quiet", "tip")
    assert git(repo, "rev-parse", "HEAD").decode().strip() == oid
    git(repo, "fsck", "--full", "--strict")
    if b"--ref-format" in subprocess.run([GIT, "init", "-h"], env=ENV, capture_output=True).stdout:
        table = root / "table"
        git(root, "init", "-q", "--object-format=" + fmt, "--ref-format=reftable", str(table))
        (table / "x").write_text("one")
        git(table, "add", "x")
        git(table, "commit", "-qm", "table")
        (table / "x").write_text("two")
        run(table, SRC, "reset", "--hard", native=True, code=127)
        run(table, SRC, "restore", "x", native=True, code=127)
        assert (table / "x").read_text() == "two"
        run(table, SRC, "reset", "--hard", "-q")
        assert (table / "x").read_text() == "one"
        git(table, "fsck", "--full", "--strict")
    print(fmt, "reset and restore parity passed")


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp), algorithm)
