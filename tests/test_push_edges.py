import http.server
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from test_push import Receive, git, start


def exercise(src, root, fmt, server):
    repo, remote = root / "client", root / "delta"
    for directory, extra in ((repo, []), (remote, ["--bare"])):
        git(root, "init", "-qb", "main", "--object-format=" + fmt, *extra, directory)
    git(remote, "config", "http.receivepack", "true")
    git(repo, "remote", "add", "origin", start(server, remote) + "/delta")

    def push(*specs, status=0, objects=None, porcelain=True):
        args = ["push", *(["--porcelain"] if porcelain else []), "origin", *specs]
        expected = subprocess.run(["git", "-C", repo, *args, "--dry-run"], capture_output=True, timeout=30)
        server.requests.clear()
        server.post = b""
        actual = subprocess.run([src, "-C", repo, *args], env=dict(os.environ, PATH=""),
                                capture_output=True, timeout=30)
        assert actual.returncode == expected.returncode == status, (fmt, specs, expected, actual)
        assert (actual.stdout, actual.stderr) == (expected.stdout, expected.stderr), (fmt, specs, expected, actual)
        if objects is not None:
            assert [post for _, post, _ in server.requests] == [False, True]
            pack = server.post[server.post.index(b"PACK"):]
            assert int.from_bytes(pack[8:12], "big") == objects, (specs, pack[:12])
        elif status:
            assert not server.post

    def check_refs():
        heads = git(remote, "for-each-ref", "--format=%(refname:strip=2) %(objectname)", "refs/heads")
        tracking = git(repo, "for-each-ref", "--format=%(refname:strip=3) %(objectname)", "refs/remotes/origin")
        assert tracking == heads, (tracking, heads)
        git(remote, "fsck", "--strict", "--full")

    (repo / "file").write_text("base")
    git(repo, "add", "file")
    git(repo, "commit", "-qm", "base")
    base = git(repo, "rev-parse", "HEAD")
    git(repo, "tag", "-am", "inner", "inner")
    git(repo, "-c", "advice.nestedTag=false", "tag", "-am", "outer", "outer", "inner")
    push("outer", objects=5, porcelain=False)
    assert git(remote, "rev-parse", "outer^{}") == base
    git(remote, "fsck", "--strict", "--full")
    push("main", "main:old", objects=0)
    (repo / "file").write_text("next")
    git(repo, "commit", "-qam", "next")
    new = git(repo, "rev-parse", "HEAD")
    for name, target in (("blob", "HEAD:file"), ("tree", "HEAD^{tree}"), ("release", "HEAD")):
        git(repo, "tag", "-am", name, name, target)
    git(repo, "gc", "--quiet")
    git(repo, "tag", "-am", "loose", "z-last")
    push("blob", objects=2)
    push("--tags", objects=5)
    push("--tags", porcelain=False)
    for name in ("blob", "tree", "release", "inner", "outer", "z-last"):
        assert git(remote, "rev-parse", name) == git(repo, "rev-parse", name)
    check_refs()

    git(repo, "tag", "-fam", "changed", "release", base)
    push("release", status=1)
    assert git(remote, "rev-parse", "release^{}") == new
    git(repo, "branch", "b1", base)
    git(repo, "branch", "b2", base)
    push("b2", "b1", objects=0)
    (repo / "file").write_text("shared")
    git(repo, "commit", "-qam", "shared")
    for branch in ("b1", "b2"):
        git(repo, "branch", "-f", branch)
    git(repo, "tag", "-am", "batch", "batch")
    push("batch", "+b2:b2", ":old", "b1", "main", objects=4)
    check_refs()
    git(repo, "pack-refs", "--all")
    push("--force-with-lease", base + ":main", objects=0)
    push("--force-with-lease=main", "main", objects=0)
    check_refs()
    git(remote, "update-ref", "refs/heads/main", new)
    push("--force-with-lease", base + ":main", status=1)
    push("--force-with-lease=main", base + ":main", status=1, porcelain=False)
    push("--atomic", "--force-with-lease", base + ":main", "b1:new", status=1)
    push("--force-with-lease", base + ":main", "b1:new", status=1, objects=0)
    assert git(remote, "rev-parse", "main") == new
    assert git(repo, "rev-parse", "origin/main") == git(repo, "rev-parse", "HEAD")
    assert git(repo, "rev-parse", "origin/new") == git(remote, "rev-parse", "new")
    git(repo, "update-ref", "-d", "refs/remotes/origin/main")
    push("--force-with-lease", base + ":main", status=1)
    git(repo, "update-ref", "refs/remotes/origin/main", new)
    git(repo, "config", "remote.origin.fetch", "+refs/heads/*:refs/remotes/other/*")
    server.requests.clear()
    result = subprocess.run([src, "-C", repo, "push", "--force-with-lease", "origin", base + ":main"],
                            capture_output=True, env=dict(os.environ, PATH=""), timeout=30)
    assert result.returncode and not any(post for _, post, _ in server.requests), result
    assert git(remote, "rev-parse", "main") == new
    git(remote, "fsck", "--strict", "--full")


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve()
    for key in list(os.environ):
        if key.startswith("GIT_"):
            del os.environ[key]
    os.environ.update(GIT_CONFIG_NOSYSTEM="1", GIT_TERMINAL_PROMPT="0", LC_ALL="C",
                      GIT_AUTHOR_NAME="Test", GIT_COMMITTER_NAME="Test",
                      GIT_AUTHOR_EMAIL="test@example.org", GIT_COMMITTER_EMAIL="test@example.org")
    for algorithm in ("sha1", "sha256"):
        with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Receive) as web:
            os.environ.update(HOME=tmp, XDG_CONFIG_HOME=tmp)
            try:
                exercise(binary, Path(tmp), algorithm, web)
            finally:
                web.shutdown()
