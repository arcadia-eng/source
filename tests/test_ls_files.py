import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC_BIN = str(Path(sys.argv[1]).resolve())
GIT = next((p for p in ("/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git") if Path(p).is_file()), "/usr/bin/git")
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(LC_ALL="C", GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
           GIT_AUTHOR_NAME="Ada", GIT_COMMITTER_NAME="Ada", EMAIL="ada@example.org")
ACT = {"GIT_CONFIG_COUNT": "6"}
for i, (key, value) in enumerate((("core.hooksPath", "/dev/null"), ("core.fsmonitor", "false"),
                                  ("maintenance.auto", "false"), ("gc.auto", "0"),
                                  ("core.quotepath", "false"), ("core.lockfilePid", "true"))):
    ACT[f"GIT_CONFIG_KEY_{i}"] = key
    ACT[f"GIT_CONFIG_VALUE_{i}"] = value


def check(root, algorithm):
    repo = root / "repo"
    env = ENV | {"HOME": str(root)}

    def git(*args, data=None):
        return subprocess.check_output([GIT, *args], cwd=repo, env=env, input=data)

    def compare(*args, at=repo, native=True, **settings):
        def run(binary, **extra):
            p = subprocess.run([binary, "-C", at, "ls-files", *args], env=env | settings | extra,
                               capture_output=True)
            return p.returncode, p.stdout, p.stderr

        expected = run(GIT)
        actual = run(SRC_BIN, PATH="")
        if not native:
            assert actual == (127, b"", b""), (algorithm, args, actual)
            actual = run(SRC_BIN)
        assert expected == actual, (algorithm, at, args, expected, actual)

    repo.mkdir()
    git("init", "-qb", "main", "--object-format=" + algorithm)
    compare("--error-unmatch", "missing")
    sub = repo / "sub"
    sub.mkdir()
    for name in ("run", "-dash", "sub/file", "sub/file.ext", "submarine", "sub/é", 'tab\t"\\\n'):
        (repo / name).write_text(name)
    (repo / "run").chmod(0o755)
    (repo / "link").symlink_to("sub/file")
    git("add", ".")
    git("commit", "-qm", "tracked")
    compare()
    compare("-c")
    compare("--cached", "-z")
    compare("-csz", "sub/file")
    compare("--stage")
    compare("--stage", "-z", "--", "sub/file", **ACT)
    compare("-s", "--", "-dash", "link", "run")
    compare("--error-unmatch", "sub", "./sub/file")
    compare("--error-unmatch", "--", "sub/", "missing", "run/", "other")
    compare(at=sub)
    compare("--full-name", "-s", "--", "file", at=sub)
    compare("-z", "--", ".", at=sub)
    compare("--error-unmatch", "file", "absent", at=sub)
    compare(**ACT)
    git("config", "core.quotepath", "false")
    compare("-s")
    git("update-index", "--index-version=4")
    compare("--stage", "-z")
    linked = root / "linked"
    git("worktree", "add", "-q", "--detach", str(linked))
    (linked / "only-here").touch()
    git("-C", str(linked), "add", "only-here")
    compare("--stage", "-z", at=linked, **ACT)
    compare("--full-name", at=linked / "sub")
    git("-C", str(linked), "sparse-checkout", "init", "--cone", "--sparse-index")
    compare("--stage", at=linked, native=False)
    (repo / "untracked").touch()
    (repo / "run").write_text("changed")
    for arg in ("-o", "-m", "--abbrev=9", "sub/*", "sub/fil?", "sub/[f]ile", ":(top)sub/file"):
        compare(arg, native=False)
    compare(native=False, GIT_INDEX_FILE=str(root / "empty"))
    rows = []
    for stage, name in enumerate(("run", "sub/file", "sub/file.ext"), 1):
        oid = git("rev-parse", ":" + name).strip().decode()
        rows.append(f"100644 {oid} {stage}\tconflict\n")
    git("update-index", "--index-info", data="".join(rows).encode())
    compare("--stage", "-z", "--", "conflict", **ACT)
    compare()
    git("update-index", "--split-index")
    compare("-s", native=False)


for fmt in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as folder:
        check(Path(folder), fmt)
