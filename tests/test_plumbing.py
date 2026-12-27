import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC = str(Path(sys.argv[1]).resolve())
GIT = "git"
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(LC_ALL="C", GIT_CONFIG_NOSYSTEM="1",
           GIT_AUTHOR_DATE="@1700000100 -0730", GIT_COMMITTER_DATE="1700000200 +0545")


def check(root, algorithm):
    repo = root / "repo"
    global_cfg = root / "global"
    global_cfg.write_text('[user]\nname = Grace Hopper\nemail = grace@example.org\n[core]\nexcludesFile = ~/ignore\n')
    (root / "ignore").write_text("*.bak\n")
    system = root / "system"
    system.write_text("[demo]\nnumber = 123\n")
    env = ENV | dict(HOME=str(root), XDG_CONFIG_HOME=str(root), GIT_CONFIG_GLOBAL=str(global_cfg),
                     GIT_CONFIG_SYSTEM=str(system))
    repo.mkdir()

    def run(binary, args, data=None, at=repo, **settings):
        p = subprocess.run([binary, "-C", at, *args], input=data, capture_output=True, env=env | settings)
        return p.returncode, p.stdout, p.stderr

    def git(*args, **kw):
        result = run(GIT, args, **kw)
        assert not result[0], (algorithm, args, result)
        return result[1]

    def native(*args, **kw):
        result = run(SRC, args, PATH="", **kw)
        assert result[0] == 0, (algorithm, args, result)
        return result[1]

    def same(*args, **kw):
        actual = run(SRC, args, PATH="", **kw)
        expected = run(GIT, args, **kw)
        assert actual == expected and actual[0] != 127, (algorithm, args, actual, expected)
        return actual[1]

    def delegated(*args, **kw):
        assert run(SRC, args, PATH="", **kw) == (127, b"", b""), args
        assert run(SRC, args, **kw) == run(GIT, args, **kw), args

    git("init", "-qb", "main", "--object-format=" + algorithm)
    try:
        git("config", "--add", "demo.Mix.values", "one")
        git("config", "--add", "demo.Mix.values", "two\n\"three\"")
        git("config", "demo.enabled", "yes")
        git("config", "core.ignoreCase", "false")
        for args in [("--local", "--list", "-z"), ("--global", "--list"), ("--system", "demo.number"),
                     ("--list",), ("--get", "dEmO.Mix.Values"), ("--get-all", "-z", "demo.Mix.values"),
                     ("--bool", "demo.enabled"), ("--path", "core.excludesFile"), ("demo.mix.values",), ("not.here",)]:
            same("config", *args)
        same("config", "user.name", GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="user.name", GIT_CONFIG_VALUE_0="Override")
        assert [x["value"] for x in json.loads(native("config", "--json", "--get-all", "demo.Mix.values"))] == ["one", 'two\n"three"']
        delegated("config", "demo.extra", "stored")
        delegated("config", "--get-regexp", "^demo")
        assert run(SRC, ["config", "--unset", "demo.extra"], PATH="")[0] == 127
        assert run(SRC, ["config", "--unset", "demo.extra"])[0] == 0
        assert run(GIT, ["config", "demo.extra"])[0] == 1

        for data in (b"", b"test\0binary\n", bytes(range(256)) * 600):
            oid = native("hash-object", "-w", "--stdin", data=data).strip().decode()
            assert git("cat-file", "blob", oid) == data
            assert git("hash-object", "--stdin", data=data).strip().decode() == oid
        same("hash-object", "--literally", "-t", "tree", "--stdin", data=b"abc")
        assert run(SRC, ["hash-object", "-w", "--stdin", "-t", "tree"], data=b"bad\0", PATH="")[0] == 128
        delegated("hash-object", "--stdin", "--path=a", data=b"filtered\n")
        same("hash-object", "-t", "tree", "--stdin", data=b"")
        (repo / "d/sub").mkdir(parents=True)
        (repo / "d/sub/name").write_text("nested")
        (repo / "a").write_text("first")
        (repo / "d-").write_text("flat")
        (repo / "d/tracked.log").write_text("tracked")
        (repo / "link").symlink_to("a")
        same("hash-object", "--no-filters", "--", "a", "d/sub/name")
        same("hash-object", "a")
        assert native("write-tree") == git("write-tree")
        git("add", ".")
        first = native("write-tree").strip().decode()
        assert git("cat-file", "-t", first) == b"tree\n"
        assert native("write-tree", "--prefix=d/sub/") == git("write-tree", "--prefix=d/sub/")
        assert first == git("write-tree").strip().decode()
        same("write-tree", "--missing-ok")
        same("write-tree", "--prefix=d")
        git("commit", "-qm", "base")
        missing = dict(GIT_INDEX_FILE=str(root / "missing.index"))
        payload = b"not yet stored"
        blob = git("hash-object", "--stdin", data=payload).strip().decode()
        git("update-index", "--add", "--cacheinfo", "100644," + blob + ",later", **missing)
        assert run(SRC, ["write-tree"], PATH="", **missing)[0] == 128
        pending = native("write-tree", "--missing-ok", **missing)
        native("hash-object", "--stdin", "-w", data=payload)
        assert pending == git("write-tree", **missing)
        (repo / ".gitignore").write_text("# ignored\n*.log\n!keep.log\ncache/\n/d/**/temp\n")
        (repo / "d/.gitignore").write_text("*.tmp\n!important.tmp\n!other.log\n")
        (repo / ".git/info/exclude").write_text("*.local\n")
        paths = ("a", "x.log", "d/tracked.log", "d/other.log", "d/sub/temp", "cache/x", "cache/", "d/x.tmp",
                 "d/important.tmp", "x.local", "x.bak", "d/sub/y.tmp", "./file.log", "a\tb.log")
        same("check-ignore", "--", *paths)
        same("check-ignore", "--verbose", "--non-matching", "--no-index", *paths)
        same("check-ignore", "-v", "--stdin", data=b'one.log\nno\nd/sub/temp\n"tab\\tname.log"\n')
        same("check-ignore", "-v", "-n", "--stdin", "-z", data="\0".join(paths).encode() + b"\0")
        same("check-ignore", "-v", "x.tmp", "sub/temp", at=repo / "d")
        for args in [("-q", "keep.log"), ("--quiet", "x.bak"), ("-v", "keep.log"), ("-q", "a", "b"),
                     ("-n", "a"), ("-z", "a"), ("-v", "--quiet", "a"), ()]:
            same("check-ignore", *args)
        assert json.loads(native("check-ignore", "--json", "-v", "x.log"))[0]["pattern"] == "*.log"

        (repo / "msg").write_text("from file")
        same("commit-tree", "HEAD^{tree}", "-m", "root")
        parents = []
        for opts, data in [(["-m", "title", "-m", "body"], None), (["-F", "msg"], None),
                           (["-m", "one", "-F", "msg", "-m", "two"], None), ([], b"stdin"), (["-F", "-"], b"file\n")]:
            args = ["commit-tree", first, "-p", "HEAD", *opts]
            c = native(*args, data=data).strip().decode()
            assert git("cat-file", "-t", c) == b"commit\n"
            assert c == git(*args, data=data).strip().decode()
            parents.append(c)
        same("commit-tree", first, "-p", parents[0], "-p", parents[1], "-m", "merge",
             GIT_AUTHOR_NAME="A", GIT_AUTHOR_EMAIL="a@example.org", GIT_COMMITTER_NAME="B", GIT_COMMITTER_EMAIL="b@example.org")
        git("config", "author.name", "Author")
        git("config", "committer.email", "committer@example.org")
        same("commit-tree", first, "-m", "from config")
        same("commit-tree", first, "-m", "override", GIT_AUTHOR_NAME="Override", GIT_COMMITTER_EMAIL="writer@example.org")
        same("commit-tree", first, "-m", "dated", GIT_AUTHOR_DATE="2024-01-02T03:04:05Z",
             GIT_COMMITTER_DATE="2024-01-02T03:04:05-03:30")
        same("hash-object", "--stdin", "-t", "commit", data=git("cat-file", "commit", parents[0]))
        same("hash-object", "--stdin", "-t", "tree", data=git("cat-file", "tree", first))
        git("gc", "--quiet")
        fast = ["diff-index", "--cached", "--name-only", "--no-renames", "-z", "HEAD", "--"]
        assert not same(*fast)
        same("diff-index", "HEAD")
        (repo / "a").write_text("new content")
        (repo / "d/sub/name").unlink()
        (repo / "tab\tfile").write_text("new")
        (repo / "d-").chmod(0o755)
        git("add", "a", "d-", "d/sub/name", "tab\tfile")
        assert same(*fast)
        same(*fast, "d")
        same("diff-index", "--cached", "--raw", first)
        same("diff-index", "--cached", "--name-status", "HEAD^{tree}")
        same("diff-index", "--cached", "--name-status", "-z", "HEAD")
        same("diff-index", "--quiet", "--cached", "HEAD")
        (repo / "a").write_text("more unstaged data")
        same("diff-index", "HEAD", "--", "a")
        same("diff-index", "--name-only", "HEAD")
        delegated("diff-index", "--cached", "--stat", "HEAD")
        second = native("write-tree").strip().decode()
        assert second == git("write-tree").strip().decode()
        index = repo / ".git/index"
        for version in (2, 3, 4):
            alternate = repo / ("index" + str(version))
            opts = dict(GIT_INDEX_FILE=str(alternate), GIT_INDEX_VERSION=str(version))
            native("read-tree", "HEAD", **opts)
            assert int.from_bytes(alternate.read_bytes()[4:8], "big") == version
            assert native("write-tree", **opts).strip().decode() == first
            assert git("ls-files", "-z", **opts) == git("ls-tree", "-rz", "--name-only", first)
            native("read-tree", "--empty", **opts)
            assert not git("ls-files", **opts)
            native("read-tree", second, **opts)
            assert int.from_bytes(alternate.read_bytes()[4:8], "big") == version
            assert git("ls-files", "-sz", **opts) == git("ls-files", "-sz")
            assert git("write-tree", **opts).strip().decode() == second
        before = index.read_bytes()
        lock = repo / ".git/index.lock"
        lock.write_bytes(b"other writer")
        assert run(SRC, ["read-tree", "--empty"], PATH="")[0] == 128
        assert index.read_bytes() == before and lock.read_bytes() == b"other writer"
        lock.unlink()
        native("read-tree", "--empty")
        assert not git("ls-files")
        native("read-tree", "HEAD")
        assert git("write-tree").strip().decode() == first
        assert (repo / "a").read_text() == "more unstaged data"
        delegated("read-tree", "-m", "HEAD")
        delegated("read-tree", "-m", "HEAD", "HEAD")
        delegated("write-tree", "--prefix", "d/")
        git("config", "index.sparse", "true")
        git("config", "core.sparseCheckout", "true")
        delegated("diff-index", "--cached", "--quiet", "HEAD")
        git("config", "core.sparseCheckout", "false")
        git("config", "index.sparse", "false")
        attrs = repo / ".gitattributes"
        attrs.write_text("* text=auto\n")
        (repo / "a").write_bytes(b"a\nb\n")
        (repo / "d/sub/name").write_bytes(b"abc\0xyz\n")
        same("hash-object", "-w", "a", "d/sub/name")
        same("hash-object", "--stdin", "a", data=b"input\n")
        (repo / "d/sub/name").write_bytes(b"a\r\nb\r\n")
        delegated("hash-object", "--stdin", "a", "d/sub/name", data=b"input\n")
        delegated("hash-object", "name", at=repo / "d/sub")
        same("hash-object", "--no-filters", "d/sub/name")
        attrs.write_text("* binary -text\n")
        same("hash-object", "d/sub/name")
        for rule in ("filter=sample", "eol=crlf", "ident"):
            attrs.write_text(f"* {rule}\n")
            delegated("hash-object", "a")
    finally:
        git("fsck", "--full", "--strict")
    print("plumbing parity and strict fsck:", algorithm)


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory), algorithm)
