import os
from pathlib import Path
from statistics import median
import subprocess
import sys
import tempfile
from time import perf_counter_ns


SRC = str(Path(sys.argv[1]).resolve())
GIT = "/usr/bin/git"
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, LC_ALL="C",
           GIT_AUTHOR_NAME="Ada", GIT_AUTHOR_EMAIL="a@example.org",
           GIT_COMMITTER_NAME="Lee", GIT_COMMITTER_EMAIL="l@example.org")
PAIRS = [("core.hooksPath", "/dev/null"), ("core.fsmonitor", "false"), ("maintenance.auto", "false"),
         ("gc.auto", "0"), ("core.quotepath", "false"), ("core.lockfilePid", "true")]
SANDBOX = dict(ENV, GIT_CONFIG_COUNT=str(len(PAIRS)), GIT_OPTIONAL_LOCKS="0")
for i, (key, value) in enumerate(PAIRS):
    SANDBOX[f"GIT_CONFIG_KEY_{i}"] = key
    SANDBOX[f"GIT_CONFIG_VALUE_{i}"] = value
HEADS = ("--format=%(refname:strip=2)", "refs/heads/")
MESSAGE = ("--format=%(objectname) %(parent)%0a%(contents)", "refs/heads/main")


def git(*args, data=b""):
    return subprocess.check_output([GIT, *args], input=data, env=ENV).strip().decode()


def run(cmd, args, env, cwd="."):
    p = subprocess.run([cmd, "for-each-ref", *args], cwd=cwd, env=env, capture_output=True)
    return p.returncode, p.stdout, p.stderr


def parity(*args, cwd=".", env=ENV, native=True):
    want = run(GIT, args, env, cwd)
    got = run(SRC, args, dict(env, PATH="") if native else env, cwd)
    assert want[0] == 0 and got == want, (args, want, got)


def bench(args):
    samples = {GIT: [], SRC: []}
    for i in range(16):
        for cmd in ((GIT, SRC) if i % 2 else (SRC, GIT)):
            start = perf_counter_ns()
            result = run(cmd, args, SANDBOX)
            elapsed = perf_counter_ns() - start
            assert result[0] == 0, result
            if i:
                samples[cmd].append(elapsed)
    git_ns, src_ns = map(median, samples.values())
    print(f"for-each-ref {args[1]} median: git {git_ns/1e6:.2f} ms, src {src_ns/1e6:.2f} ms, {git_ns/src_ns:.2f}x")


def check(alg):
    git("init", "-q", "-b", "main", "--object-format=" + alg)
    git("commit", "-q", "--allow-empty", "-m", "Root")
    git("branch", "root")
    git("commit", "-q", "--allow-empty", "--cleanup=verbatim", "-F", "-",
        data=b"\nFirst  \nnext line\n\nBody \xc3\xa9\n\n")
    git("branch", "topic/deep")
    tree = git("rev-parse", "HEAD^{tree}")
    other = git("commit-tree", tree, "-p", "root", data=b"Other")
    merge = git("commit-tree", tree, "-p", "HEAD", "-p", other, data=b"Merge\n\nDetails\n")
    git("update-ref", "refs/heads/main", merge)
    git("tag", "-a", "v1", "-m", "Release\nnotes\n\nDetails")
    git("tag", "v2", tree)
    git("tag", "root", git("hash-object", "-w", "--stdin", data=b"blob"))
    git("update-ref", "refs/remotes/origin/main", merge)
    git("symbolic-ref", "refs/remotes/origin/HEAD", "refs/remotes/origin/main")
    git("worktree", "add", "-q", "-b", "linked", "linked", merge)
    git("update-ref", "refs/worktree/first", merge)
    git("-C", "linked", "update-ref", "refs/worktree/second", other)
    for packed in (False, True):
        if packed:
            git("repack", "-adq")
            git("pack-refs", "--all")
            git("update-ref", "refs/heads/linked", other)
        parity()
        parity(*HEADS, env=SANDBOX)
        parity(*MESSAGE, env=SANDBOX)
        parity(MESSAGE[0])
        parity("--format=%(HEAD)%(refname)%00%(refname:short)%09%(symref) %(symref:short)", cwd="linked")
        parity("--format=%(objecttype) %(objectsize) %(subject)%%%(contents:subject)%41")
        parity("--format=%(objectname:short)", native=False)
        parity("--format=%(refname:lstrip=1)|%(refname:strip=-2)|%(refname:strip=8)", "refs/heads")
        parity("--sort=-refname", "--count=2", "--", "refs/tags/v*", "refs/heads/main")
        parity("--sort=refname", "refs/heads/*")
        parity("--format=%(refname)", "refs/heads/**")
        parity("--count=0", "refs/heads")
        parity("refs/head")
    git("checkout", "-q", "--detach")
    parity("--format=%(HEAD)%(refname)")
    parity("--merged", native=False)
    parity("--ignore-case", "refs/HEADS", native=False)
    parity("--sort=objectname", native=False)
    parity("--format=%(refname) %(authoremail)", native=False)
    Path(".git/refs/heads/missing").write_text("1" * len(merge) + "\n")
    parity("--format=%(refname) %(objectname) %(HEAD) %(symref)", "refs/heads/missing")


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as repo:
        here = Path.cwd()
        try:
            os.chdir(repo)
            check(algorithm)
        finally:
            os.chdir(here)
    print(algorithm, "for-each-ref parity passed")
