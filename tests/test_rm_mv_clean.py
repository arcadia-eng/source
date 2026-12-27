import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC = str(Path(sys.argv[1]).resolve())
GIT = "git"
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(LC_ALL="C", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_CONFIG_NOSYSTEM="1", GIT_AUTHOR_NAME="Ada", GIT_COMMITTER_NAME="Ada", EMAIL="ada@example.org",
           GIT_AUTHOR_DATE="1700000000 +0000", GIT_COMMITTER_DATE="1700000000 +0000")


def files(root):
    found = {}
    for here, dirs, names in os.walk(root):
        if ".git" in dirs:
            dirs.remove(".git")
        for name in dirs + names:
            p = Path(here) / name
            found[str(p.relative_to(root))] = (os.readlink(p) if p.is_symlink() else None if p.is_dir() else p.read_bytes())
    return found


def check(root, algorithm):
    env = dict(ENV, HOME=str(root), XDG_CONFIG_HOME=str(root / "xdg"))
    baseline, native = root / "git", root / "src"
    repos = baseline, native
    fmt = "--object-format=" + algorithm

    def git(repo, *args, data=None):
        return subprocess.check_output([GIT, "-C", repo, *args], env=env, input=data, stderr=subprocess.PIPE)

    def both(*args):
        for repo in repos:
            git(repo, *args)

    def write(name, text="test"):
        for repo in repos:
            path = repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)

    def compare(*args, fallback=False, result=None, output=True):
        def call(binary, repo, *opts, native_only=False):
            return subprocess.run([binary, "-C", repo, *opts], input=b"q\n", capture_output=True,
                                  env=dict(env, PATH="") if native_only else env)

        expected = call(GIT, baseline, *args)
        opts = (*args[:1], "--json", *args[1:]) if result is not None else args
        actual = call(SRC, native, *opts, native_only=True)
        if fallback:
            assert actual.returncode == 127, (args, actual)
            actual = call(SRC, native, *opts)
        assert expected.returncode == actual.returncode, (algorithm, args, expected, actual)
        if result is not None:
            assert json.loads(actual.stdout) == result, (args, actual)
        elif output and not actual.returncode:
            assert actual.stdout == expected.stdout, (args, expected, actual)
        assert git(native, "ls-files", "--stage", "-z") == git(baseline, "ls-files", "--stage", "-z"), args
        assert files(native) == files(baseline), (args, files(native).keys() ^ files(baseline).keys())
        assert not (native / ".git/index.lock").exists()

    for repo in repos:
        repo.mkdir()
        git(repo, "init", "-qb", "main", fmt)
    compare("rm", "--ignore-unmatch", "missing")
    write("unborn")
    both("add", "unborn")
    compare("rm", "unborn")
    compare("rm", "--cached", "unborn")
    for repo in repos:
        (repo / "unborn").unlink()
    write(".gitignore", "*.log\n!keep.log\n/cache/\n**/build/*.o\n")
    write("sub/.gitignore", "temp*\n!temp-keep\n")
    for name in ("one", "two", "three", "-dash", "clean", "staged", "both", "local", "missing", "mode",
                 "a/b/file", "a/b/another", "a.c", "dir/file", "dir/deep/file", "dir-extra", "sub/tracked", "out/keep"):
        write(name, name)
    for repo in repos:
        (repo / "link").symlink_to("one")
    both("add", ".")
    both("commit", "-qm", "base")
    both("update-index", "--index-version=4")
    write("staged", "index")
    write("both", "index")
    both("add", "staged", "both")
    write("both", "unstaged")
    write("local", "dirty")
    for repo in repos:
        (repo / "missing").unlink()
        (repo / "mode").chmod(0o755)
    compare("rm", "clean", "local")
    compare("rm", "mode")
    compare("rm", "staged")
    compare("rm", "--cached", "both")
    compare("rm", "--cached", "staged", "local")
    compare("rm", "--force", "both")
    compare("rm", "a")
    compare("rm", "-rn", "a/", result={"removed": ["a/b/another", "a/b/file"], "dry_run": True})
    compare("rm", "-r", "a", "a/b/file")
    compare("rm", "missing", "link")
    compare("rm", "--quiet", "--ignore-unmatch", "--", "-dash", "absent")
    compare("rm", "absent")
    for repo in repos:
        (repo / ".git/index.lock").touch()
        for command in (("rm", "clean"), ("mv", "clean", "new")):
            run = subprocess.run([SRC, "-C", repo, *command], env=dict(env, PATH=""), capture_output=True)
            assert run.returncode == 128 and (repo / "clean").exists() and not (repo / "new").exists()
        (repo / ".git/index.lock").unlink()
        run = subprocess.run([SRC, "-C", repo, "mv", "clean", ".git/dummy"], env=env, capture_output=True)
        assert run.returncode == 128 and (repo / "clean").exists() and not (repo / ".git/dummy").exists()
    write("one", "dirty move")
    write("collision")
    compare("mv", "one", "collision")
    compare("mv", "one", "two")
    compare("mv", "--force", "one", "two", result={"moved": [{"from": "one", "to": "two"}], "dry_run": False})
    compare("mv", "-f", "three", "collision")
    compare("mv", "two", "absent", "out")
    compare("mv", "-k", "two", "absent", "collision", "out/")
    write("dir/untracked")
    compare("mv", "--dry-run", "dir", "out")
    compare("mv", "--verbose", "dir/", "out")
    compare("mv", "out/dir", "other")
    compare("mv", "clean", "../escaped")
    compare("mv", "clean", "CLEAN")
    compare("mv", "CLEAN", "clean")
    (root / "outside").mkdir()
    (root / "outside/valuable").write_text("preserve")
    for repo in repos:
        (repo / "escape").symlink_to("../outside")
    compare("mv", "clean", "escape/valuable")
    assert (root / "outside/valuable").read_text() == "preserve"
    both("fsck", "--full", "--strict")

    write(".git/info/exclude", "info-only\n")
    global_rules = root / "excludes"
    global_rules.write_text("global-only\n")
    both("config", "core.excludesFile", str(global_rules))
    for name in ("loose", "keep.log", "foo.log", "cache/x", "info-only", "global-only", "sub/temp-keep", "sub/temp1",
                 "sub/ok", "mixed/delete", "mixed/keep.log.tmp", "mixed/error.log", "sub/build/test.o", "extra/tree/file"):
        write(name)
    for repo in repos:
        nested = repo / "untracked/nested"
        nested.mkdir(parents=True)
        git(nested, "init", "-q", fmt)
    write("untracked/nested/valuable")
    write("untracked/outside")
    compare("clean")
    compare("clean", "-n")
    compare("clean", "-nd")
    compare("clean", "-ndX")
    compare("clean", "-ndx")
    compare("clean", "-n", "--", "mixed", result={"removed": ["mixed/delete", "mixed/keep.log.tmp"], "dry_run": True})
    compare("clean", "-f", "extra")
    compare("clean", "-fd")
    compare("clean", "-dfX")
    write('test"file')
    compare("clean", "--force", "--json-invalid", fallback=True)
    compare("clean", "--force", result={"removed": ['test"file'], "dry_run": False})
    write("cache/generated")
    compare("clean", "-dfxq")
    write("untracked/sibling")
    both("config", "clean.requireForce", "false")
    compare("clean", "-d")
    for repo in repos:
        assert (repo / "untracked/nested/valuable").exists()
        git(repo / "untracked/nested", "fsck", "--full", "--strict")
    assert (root / "outside/valuable").read_text() == "preserve"
    compare("clean", "-ffndx", fallback=True)
    compare("clean", "-i", fallback=True, output=False)
    if sys.platform == "darwin":
        write("e\u0301")
        both("add", "e\u0301")
        compare("clean", "-fdx", fallback=True)
    both("update-index", "--split-index")
    compare("mv", "-n", "clean", "a", fallback=True)
    both("update-index", "--no-split-index")
    both("config", "core.sparseCheckout", "true")
    compare("rm", "-n", "clean", fallback=True)
    both("config", "core.sparseCheckout", "false")
    for repo in repos:
        head = git(repo, "rev-parse", "HEAD").strip().decode()
        git(repo, "update-index", "--add", "--cacheinfo", f"160000,{head},module")
    compare("clean", "-nd", fallback=True)
    both("update-index", "--force-remove", "module")
    for repo in repos:
        blob = git(repo, "rev-parse", ":clean").strip()
        git(repo, "update-index", "--index-info", data=b"100644 " + blob + b" 2\tconflict\n")
    compare("rm", "-nf", "conflict", fallback=True)
    both("fsck", "--full", "--strict")
    table = root / "table"
    table.mkdir()
    init = subprocess.run([GIT, "-C", table, "init", "-q", "--ref-format=reftable", fmt], env=env, capture_output=True)
    if not init.returncode:
        (table / "loose").touch()
        for path, code in (("", 127), (env["PATH"], 0)):
            run = subprocess.run([SRC, "-C", table, "clean", "-f"], env=dict(env, PATH=path), capture_output=True)
            assert run.returncode == code and (table / "loose").exists() == bool(code), run
        git(table, "fsck", "--full", "--strict")
    print(f"rm/mv/clean: {algorithm} parity and fsck passed")


for algo in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp), algo)
