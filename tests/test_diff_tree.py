import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC_BIN = str(Path(sys.argv[1]).resolve())
GIT = next((p for p in ("/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git") if Path(p).is_file()), "/usr/bin/git")


def check(home, algorithm):
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env.update(HOME=str(home), GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
               GIT_AUTHOR_NAME="Ada", GIT_COMMITTER_NAME="Ada", EMAIL="ada@example.org")
    repo = home / "origin"
    repo.mkdir()

    def git(*args):
        return subprocess.check_output([GIT, *args], cwd=repo, env=env).strip().decode()

    git("init", "-qb", "main", "--object-format=" + algorithm)
    empty = git("hash-object", "-t", "tree", os.devnull)
    (repo / "sub").mkdir()
    (repo / "sub/run").write_text("run\n")
    (repo / "old").write_text("same\n")
    (repo / "link").symlink_to("old")
    git("add", ".")
    git("commit", "-qm", "base")
    base = git("rev-parse", "HEAD")
    git("repack", "-adq")
    (repo / "sub/run").chmod(0o755)
    (repo / "old").rename(repo / "sub/new")
    (repo / "link").unlink()
    (repo / "link").symlink_to("sub/new")
    (repo / "café\tfile").write_text("added\n")
    git("add", "-A")
    tree = git("write-tree")
    git("commit", "-qm", "change")
    git("clone", "-q", "--shared", ".", "../copy")
    repo = home / "copy"
    (home / "settings").write_text('[includeIf "gitdir:~/copy/"]\npath = local\n')
    (home / "local").write_text("[core]\nquotePath = false\n")
    git("config", "include.path", "~/settings")

    def parity(*args, native=True):
        def run(binary, path):
            p = subprocess.run([binary, "diff-tree", *args], cwd=repo,
                               env=env | {"PATH": path}, capture_output=True)
            return p.returncode, p.stdout, p.stderr

        expected = run(GIT, env["PATH"])
        actual = run(SRC_BIN, "" if native else env["PATH"])
        assert expected[0] in (0, 1) and actual == expected, (algorithm, args, expected, actual)

    act = ("-r", "-z", "--no-renames", "--name-only", base, tree)
    parity(*act)
    for fmt in ("--name-only", "--name-status", "--numstat", "--raw", "--stat", "-p"):
        parity("-r", fmt, "HEAD")
        parity("-r", "-z", fmt, base, tree)
    parity("HEAD")
    parity("-r", "--name-status", "HEAD^", "HEAD^{tree}")
    parity("-r", "--raw", "HEAD~1", "HEAD")
    parity("-r", "--name-only", "--diff-filter=ad", "HEAD")
    parity("-r", "--name-only", "--diff-filter=D*", "HEAD")
    parity("-r", "--exit-code", "--diff-filter=T*", "HEAD")
    parity("-t", "--name-status", "HEAD")
    parity("-r", "-z", "--root", base)
    parity("-r", "--name-only", base)
    parity("-r", "--name-status", empty, tree)
    parity("-r", "--no-commit-id", "--diff-filter=AMDR", "-z", "HEAD", "--", "sub", "old")
    parity("-r", "--name-only", "HEAD", "--", "missing")
    parity("-r", "--quiet", "HEAD")
    parity("-r", "--exit-code", "--name-only", base, "HEAD", "--", "sub/run")
    parity("-r", "--quiet", tree, "HEAD")
    parity("-u", "--no-ext-diff", "--no-textconv", "--color=never", "HEAD", "--", "link")
    (home / "local").write_text("[core]\nquotePath = true\n")
    pairs = (("gc.auto", "0"), ("maintenance.auto", "false"), ("core.hooksPath", os.devnull),
             ("core.lockfilePid", "false"), ("core.fsmonitor", "false"), ("core.quotepath", "false"))
    env["GIT_CONFIG_COUNT"] = str(len(pairs))
    for i, (key, value) in enumerate(pairs):
        env[f"GIT_CONFIG_KEY_{i}"] = key
        env[f"GIT_CONFIG_VALUE_{i}"] = value
    parity(*act)
    parity("-r", "--name-status", "--no-color", "HEAD")
    alternates = repo / ".git/objects/info/alternates"
    env["GIT_ALTERNATE_OBJECT_DIRECTORIES"] = alternates.read_text().strip()
    alternates.unlink()
    parity(*act)
    merge = git("commit-tree", tree, "-p", base, "-p", "HEAD", "-m", "merge")
    parity("-r", "--name-only", merge, native=False)


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory).resolve(), algorithm)
