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
ENV.update(LC_ALL="C", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_CONFIG_NOSYSTEM="1", EMAIL="ada@example.org", GIT_AUTHOR_NAME="Ada", GIT_COMMITTER_NAME="Ada")
BATCH = ("--pathspec-from-file=-", "--pathspec-file-nul")


def check(root, fmt):
    repo = root / "repo"
    repo.mkdir()
    env = ENV | {"HOME": str(root), "XDG_CONFIG_HOME": str(root / "config")}
    index = repo / ".git/index"
    reference = repo / ".git/reference"

    def git(*args, oracle=False, data=None, at=repo):
        settings = env | {"GIT_INDEX_FILE": str(reference)} if oracle else env
        result = subprocess.run([GIT, *args], cwd=at, env=settings, input=data, capture_output=True)
        assert not result.returncode, (fmt, args, result.returncode, result.stdout[-800:], result.stderr)
        return result.stdout

    def stage(*args, data=None, native=True, at=repo):
        return subprocess.run([SRC, "-C", at, "stage", *args], input=data, capture_output=True,
                              env=env | {"PATH": ""} if native else env)

    def compare(*args, expected=None, data=None, at=repo, fallback=False):
        if index.exists():
            shutil.copy2(index, reference)
        if fallback:
            before = index.read_bytes()
            result = stage(*args, data=data, at=at)
            assert result.returncode == 127 and index.read_bytes() == before, (args, result)
        opts = ("--json",) if expected is not None else ()
        result = stage(*opts, *args, data=data, native=not fallback, at=at)
        assert not result.returncode, (fmt, args, result)
        if expected is not None:
            assert json.loads(result.stdout) == dict(zip(("staged", "removed", "blobs_written"), expected)), result
        if fallback:
            git("write-tree")
        git("fsck", "--full", "--strict")
        git("add", *args, data=data, oracle=True, at=at)
        for command in [("ls-files", "--stage", "-z"), ("write-tree",)]:
            actual = git(*command)
            wanted = git(*command, oracle=True)
            assert actual == wanted, (fmt, args, set(actual.split(b"\0")) ^ set(wanted.split(b"\0")))
        reference.unlink()

    def write(path, data):
        target = repo / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        return target

    git("init", "-q", "--object-format=" + fmt)
    write(".gitignore", b"*.tmp\ncache/\n/only-root\n")
    write(".git/info/exclude", b"private\n")
    write("lib/.gitignore", b"!keep.tmp\n")
    for name in ("lib/only-root", "lib/keep.tmp", "only-root", "cache/key", "lib/private", "lib/skip.tmp",
                 "delete", "lib/drop", "lib/edit", "script", "mode", "outside"):
        write(name, name.encode())
    write("empty", b"")
    (repo / "script").chmod(0o755)
    (repo / "link").symlink_to("lib/edit")
    compare("-A", expected=(12, 0, 11))
    git("commit", "-qm", "base")
    git("gc", "--quiet")
    git("update-index", "--index-version=4")
    compare("--all", expected=(0, 0, 0))
    write("outside", b"later")
    write("lib/edit", b"changed")
    write("lib/new", b"untracked")
    (repo / "lib/drop").unlink()
    compare("-u", "--", ".", at=repo / "lib", expected=(1, 1, 1))
    (repo / "mode").chmod(0o755)
    (repo / "link").unlink()
    (repo / "link").symlink_to("missing")
    compare("--update", expected=(3, 0, 2))
    (repo / "delete").unlink()
    compare("--", "delete", expected=(0, 1, 0))
    compare("-f", "--", "lib/skip.tmp", expected=(1, 0, 1))
    names = ["--json", "space name", "tab\there", "lib/new\nline", "lib/new"]
    for name in names[:-1]:
        write(name, b"script")
    data = b"\0".join(os.fsencode(name) for name in names + [names[0], ""])
    compare(*BATCH, data=data, expected=(5, 0, 1))
    compare(*BATCH, data=data, expected=(0, 0, 0))
    for i in range(50):
        write(f"many/{i}", bytes([i % 7]) * 4096)
    write("many/binary", os.urandom(140000))
    write("many/text", b"stage\n" * 25000)
    compare("--", "many/", "many/1", expected=(52, 0, 9))
    write("outside", b"final")
    (repo / "lib/edit").unlink()
    compare("--all", expected=(1, 1, 1))

    git("config", "core.ignorecase", "true")
    if (repo / "OUTSIDE").exists():
        compare("OUTSIDE", fallback=True)
    modules = repo / ".gitmodules"
    modules.symlink_to("outside")
    before = index.read_bytes()
    for native in (True, False):
        assert stage("-A", native=native).returncode and index.read_bytes() == before
    modules.unlink()
    lib = repo / "lib"
    lib.rename(root / "original")
    lib.symlink_to(root / "original")
    for native in (True, False):
        assert stage("lib/keep.tmp", native=native).returncode and index.read_bytes() == before
    lib.unlink()
    (root / "original").rename(lib)

    lock = write(".git/index.lock", b"owner")
    before = index.read_bytes()
    write("outside", b"not staged")
    assert stage("outside").returncode and lock.read_bytes() == b"owner" and index.read_bytes() == before
    lock.unlink()
    assert stage("--", "outside", "missing").returncode and index.read_bytes() == before
    compare("--dry-run", "outside", fallback=True)
    write("lib/.gitattributes", b"*.txt text eol=lf\n")
    write("lib/test.txt", b"one\r\ntwo\r\n")
    compare(*BATCH, data=b"outside\0lib/test.txt\0", fallback=True)
    assert git("show", ":lib/test.txt") == b"one\ntwo\n"
    (repo / "lib/.gitattributes").unlink()
    attrs = write(".gitattributes", b"* text=auto\n")
    compare(".gitattributes", fallback=True)
    write("lib/lf", b"a\nb\n")
    write("lib/nul", b"a\0b\n")
    compare("lib/lf", "lib/nul")
    for name in ("lib/lf", "lib/nul"):
        assert git("show", ":" + name) == (repo / name).read_bytes()
    write("lib/crlf", b"a\r\nb\r\n")
    compare("lib/crlf", fallback=True)
    assert git("show", ":lib/crlf") == b"a\nb\n"
    for rule in ("filter=sample", "eol=crlf", "ident"):
        attrs.write_text(f"* {rule}\n")
        write("lib/lf", f"{rule} $Id: abc $\n".encode())
        compare("lib/lf", fallback=True)
    attrs.write_text("* binary -text\n")
    write("lib/crlf", b"raw\r\n")
    compare("lib/crlf")
    assert git("show", ":lib/crlf") == b"raw\r\n"
    attrs.unlink()
    write("lib/crlf", b"c\r\nd\r\n")
    compare("lib/crlf", fallback=True)
    compare(".gitattributes", fallback=True)
    for key, value in [("core.autocrlf", "input"), ("core.eol", "crlf"),
                       ("filter.sample.clean", "cat"), ("filter.sample.smudge", "cat")]:
        git("config", key, value)
        write("lib/test.txt", key.encode() + b"\r\n")
        compare("lib/test.txt", fallback=True)
        git("config", "--unset", key)
    nested = repo / "nested"
    git("init", "-q", "--object-format=" + fmt, "nested")
    git("commit", "-qm", "inner", "--allow-empty", at=nested)
    compare("nested", fallback=True)
    compare("-u", "--", ".", fallback=True)
    git("fsck", "--full", "--strict", at=nested)
    git("update-index", "--force-remove", "nested")
    nested.rename(root / "inner")
    git("commit", "-qm", "staged")
    git("sparse-checkout", "set", "--cone", "--sparse-index", "lib")
    write("outside", b"sparse")
    compare("outside", fallback=True)
    git("sparse-checkout", "disable")
    git("update-index", "--split-index")
    compare("outside", fallback=True)
    git("update-index", "--no-split-index")
    oid = git("rev-parse", ":outside").strip()
    git("update-index", "--force-remove", "outside")
    git("update-index", "--index-info", data=b"100644 " + oid + b" 2\toutside\n")
    compare("outside", fallback=True)
    git("fsck", "--full", "--strict")
    if b"--ref-format" in subprocess.run([GIT, "init", "-h"], env=env, capture_output=True).stdout:
        table = root / "table"
        git("init", "-q", "--object-format=" + fmt, "--ref-format=reftable", str(table))
        (table / "file").write_bytes(b"ref")
        assert stage("file", at=table).returncode == 127
        assert not stage("file", at=table, native=False).returncode
        assert git("show", ":file", at=table) == b"ref"
        git("fsck", "--full", "--strict", at=table)


for algorithm in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp).resolve(), algorithm)
    print("stage parity:", algorithm)
