import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC = str(Path(sys.argv[1]).resolve())
GIT = next((p for p in ("/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git") if Path(p).is_file()), "/usr/bin/git")
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
if sys.platform == "darwin":
    ENV.setdefault("ASAN_SYMBOLIZER_PATH", "/usr/bin/atos")
    ENV.setdefault("UBSAN_SYMBOLIZER_PATH", "/usr/bin/atos")
ENV.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, LC_ALL="C",
           GIT_AUTHOR_NAME="Ada", GIT_AUTHOR_EMAIL="a@example.org",
           GIT_AUTHOR_DATE="1704283200 -0330", GIT_COMMITTER_NAME="Lee",
           GIT_COMMITTER_EMAIL="l@example.org", GIT_COMMITTER_DATE="1704293200 +0100")


def run(cmd, *args, data=b"", env=ENV):
    if cmd != GIT:
        env = env | {"PATH": ""}
    p = subprocess.run([cmd, *args], input=data, capture_output=True, env=env, close_fds=False)
    return p.returncode, p.stdout, p.stderr


def git(*args):
    code, out, err = run(GIT, *args)
    assert code == 0, (args, err)
    return out.strip().decode()


def parity(*args, data=b"", env=ENV):
    want = run(GIT, *args, data=data, env=env)
    got = run(SRC, *args, data=data, env=env)
    assert want == got, (args, repr(want)[:500], repr(got)[:500], got[2][:500])


def check(alg):
    git("init", "-q", "-b", "main", "--object-format=" + alg)
    Path("sub/dir").mkdir(parents=True)
    Path("sub/dir/file").write_bytes(bytes(range(256)) * 80 + b"\x00tail")
    Path("sub/link").symlink_to("dir/file")
    Path('sub/a\t"\\\nβ').touch()
    Path("sub/run me").touch(mode=0o755)
    git("add", ".")
    git("commit", "-qm", "Base")
    base = git("rev-parse", "HEAD")
    git("update-index", "--add", "--cacheinfo", "160000," + base + ",module")
    with Path("sub/dir/file").open("ab") as f:
        f.write(b"next")
    git("add", "sub/dir/file")
    git("commit", "-qm", "First line\nnext line\n\nBody")
    git("tag", "-a", "v1", "-m", "Release")
    git("tag", "packed", base)
    git("worktree", "add", "-q", "-b", "other", "linked", base)
    git("branch", "feature/one", base)
    git("update-ref", "refs/remotes/origin/main", "HEAD")
    git("update-ref", "refs/remotes/origin/alias", base)
    git("symbolic-ref", "refs/remotes/origin/HEAD", "refs/remotes/origin/main")
    names = ["HEAD", "HEAD^{tree}", "HEAD:sub/dir/file", "v1"]
    ids = [git("rev-parse", name) for name in names]
    bad = ["unknown", "0" * len(base), "HEAD:absent", "bad:sub", "HEAD:sub/dir/file/",
           ids[2] + "^{tree}", ids[1] + "^{commit}"]
    other = ["main", "refs/heads/main", "refs/tags/v1", "v1^{commit}", "v1^{tree}",
             "HEAD^{commit}", "HEAD:", "HEAD:sub", "HEAD:sub/dir/", "HEAD:sub/link",
             "HEAD:sub/run me", "v1:sub/dir/file", ids[1] + ":sub", base + ":sub/dir/file"]
    data = "\n".join(names + ids + bad + [""] + other + ["HEAD\r", "HEAD"]).encode()
    for packed in (False, True):
        if packed:
            git("gc", "--quiet")
            git("branch", "-f", "feature/one", "HEAD")
            git("branch", "feature/two", base)
            git("tag", "-f", "packed", "HEAD")
            git("symbolic-ref", "refs/remotes/origin/alias", "refs/remotes/origin/main")
            git("tag", "build/one", base)
            git("update-ref", "refs/remotes/origin/next", base)
        for args in [(), ("--show-current",), ("-r",), ("--remotes",), ("-a",), ("--all",),
                     ("--list", "feature/*", "m?in"), ("-l", "[om]*"), ("--list", "absent"),
                     ("-a", "-l", "origin/*", "main"), ("--list", "-r", "--", "*/HEAD")]:
            parity("branch", *args)
        parity("-C", "linked", "branch")
        for args in [(), ("-l",), ("--list",), ("-l", "v[0-9]"), ("--list", "build/*", "p?ck*"), ("-l", "absent")]:
            parity("tag", *args)
        git("switch", "-q", "--detach")
        parity("branch", "--show-current")
        parity("branch", "-r")
        assert run(SRC, "branch")[0] == 127
        git("switch", "-q", "main")
        for args in [("HEAD",), ("-d", "HEAD"), ("--name-only", "HEAD"), ("-z", "HEAD:sub"),
                     ("-r", "-z", "HEAD"), ("-r", "-t", "--name-only", "-z", "HEAD"),
                     ("-r", "-d", "HEAD"), ("-r", "HEAD", "sub/dir"), ("v1", "sub/dir/file"),
                     ("-r", "--name-only", "HEAD", "sub/dir/"), ("HEAD", "missing"),
                     ("-r", "HEAD"), ("-z", "HEAD", "--", "sub/"), ("-d", "HEAD", "--", "sub/dir"),
                     ("-r", "-z", "--name-only", "HEAD", "sub/link", "sub/dir", "sub/dir/file"),
                     ("-t", "HEAD", "--", "sub/run me", "sub/dir/file"), ("-rd", "HEAD", "--", "sub"),
                     ("-rz", "HEAD", "--", "sub", "sub/dir/file"), ("-d", "HEAD", "--", "module/"),
                     ("-z", "HEAD", "./sub//dir/.."), ("-t", "HEAD", "--", "sub/dir/.")]:
            parity("ls-tree", *args)
        for option in ("--batch-check", "--batch"):
            parity("cat-file", option, data=data)
        for rev in names + bad[:3]:
            for option in ("-e", "-s", "-t", "-p"):
                parity("cat-file", option, rev)
        parity("cat-file", "-p", "HEAD:sub")
        parity("cat-file", "-t", ids[2] + "^{tree}")
        for rev in ("HEAD:", "HEAD:sub", "HEAD:sub/dir/", "HEAD:sub/dir/file", "v1:sub/link", *bad[2:5]):
            parity("show", rev)
        parity("show", "-s")
        for fmt in ("raw", "oneline", "%H", "%s", "%H %s"):
            parity("show", "--no-patch", "--format=" + fmt, "main")
        for args in [("show", "-s", "--format=%an %P"), ("cat-file", "--batch", "--buffer"),
                     ("branch", "-v"), ("branch", "new"), ("branch", "-d", "other"), ("branch", "-M", "new"),
                     ("tag", "new"), ("tag", "-d", "v1"), ("tag", "-s", "new"), ("tag", "-l", "*", "--sort=refname")]:
            assert run(SRC, *args)[:2] == (127, b""), args

    pairs = [("core.hooksPath", "/dev/null"), ("core.fsmonitor", "false"), ("maintenance.auto", "false"),
             ("gc.auto", "0"), ("core.quotepath", "false"), ("core.lockfilePid", "true")]
    sandbox = {"GIT_CONFIG_COUNT": str(len(pairs))}
    for i, (key, value) in enumerate(pairs):
        sandbox[f"GIT_CONFIG_KEY_{i}"] = key
        sandbox[f"GIT_CONFIG_VALUE_{i}"] = value
    for args in [("branch", "--show-current"), ("branch", "-a"), ("tag",), ("ls-tree", "-r", "--name-only", "-z", "HEAD")]:
        parity(*args, env=ENV | sandbox)


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as root:
        here = Path.cwd()
        try:
            os.chdir(root)
            check(algorithm)
        finally:
            os.chdir(here)
    print(algorithm, "loose and packed parity passed")
