import base64
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


SRC = str(Path(sys.argv[1]).resolve())
GIT = "git"
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_AUTHOR_NAME="Ada", GIT_AUTHOR_EMAIL="a@example.org", GIT_COMMITTER_NAME="Lee",
           GIT_COMMITTER_EMAIL="l@example.org", LC_ALL="C")
NATIVE = ENV | {"PATH": ""}


def git(repo, *args, data=b""):
    p = subprocess.run([GIT, "-C", repo, *args], input=data, capture_output=True, env=ENV)
    assert p.returncode == 0, (args, p.returncode, p.stderr)
    return p.stdout


def rev(repo, spec):
    return git(repo, "rev-parse", spec).decode().strip()


class Batch:
    def __init__(self, repo):
        self.proc = subprocess.Popen([SRC, "-C", repo, "batch"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, env=NATIVE)
        self.seq = 0

    def __enter__(self):
        return self

    def line(self, data):
        self.proc.stdin.write(data + b"\n")
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        assert line, self.proc.stderr.read()
        return json.loads(line)

    def call(self, op, success=True, **args):
        self.seq += 1
        req = {"id": self.seq, "op": op, "args": args}
        reply = self.line(json.dumps(req).encode())
        assert reply["id"] == self.seq and reply["ok"] is success, (op, reply)
        if success:
            return reply["result"]
        assert reply["error"] and "result" not in reply, reply

    def __exit__(self, *exc):
        self.proc.stdin.close()
        code = self.proc.wait(timeout=10)
        err = self.proc.stderr.read()
        assert not code and not err and not self.proc.stdout.read(), (code, err)
        self.proc.stdout.close()
        self.proc.stderr.close()


def refs(data):
    return [dict(zip(("name", "oid", "symref"), line.split("\t"))) for line in data.decode().splitlines()]


def entries(data, tree):
    result = []
    for record in data.decode().split("\0")[:-1]:
        fields, path = record.split("\t", 1)
        mode, a, b = fields.split()
        item = {"mode": int(mode, 8), "path": path, "oid": b if tree else a}
        if tree:
            item["type"] = a
        result.append(item)
    return result


def changes(data):
    pairs = iter(data.decode().split("\0")[:-1])
    result = []
    for fields, path in zip(pairs, pairs):
        _, _, old, new, status = fields.split()
        result.append({"path": path, "status": status, "old_oid": old, "new_oid": new})
    return result


REFS = ("for-each-ref", "--format=%(refname)%09%(objectname)%09%(symref)")
DIFF = ("diff-tree", "--no-commit-id", "--no-renames", "-r", "--raw", "--no-abbrev", "-z")


def verify_index(repo, b, prefix=""):
    args = ["ls-files", "--stage", "-z"]
    if prefix:
        args.append(prefix)
    want = entries(git(repo, *args), False)
    for e in want:
        e["size"] = (repo / e["path"]).lstat().st_size
    assert b.call("ls-files", prefix=prefix) == want


def verify_refs(repo, b):
    want = refs(git(repo, *REFS))
    assert b.call("refs") == want
    assert b.call("refs", prefix="refs/tags/") == [r for r in want if r["name"].startswith("refs/tags/")]


def check_errors(b, ref, tip):
    for data in (b"", b"{", b"[]", b'{"op":"ping",}', b'{"id":01,"op":"quit"}', b'{"op":"ping"}{}',
                 b'{"op":"ping"}\0', b'{"op":"\xff"}', b'{"op":"quit","op":"ping"}',
                 br'{"op":"hash-object","args":{"content":"\uD800"}}', br'{"op":"\uDC0f"}',
                 br'{"op":"ping\u0000"}', b'{"op":"quit","args":null}', b'{"op":"quit","args":{"paths":[1]}}',
                 json.dumps({"op": "update-ref", "args": {"ref": ref, "new_oid": tip}}).encode() + b'x'):
        reply = b.line(data)
        assert reply["ok"] is False and reply["error"], reply
    for token in ('agent "\n💻', 2**60, None, -1.5, True):
        data = json.dumps({"args": {}, "op": "ping", "id": token}).encode()
        assert b.line(data) == {"id": token, "ok": True, "result": "pong"}
    b.call("unknown", False)
    b.call("rev-parse", False, ref="missing")
    b.call("cat-file", False, oid="f" * len(tip))
    b.call("ls-tree", False, oid="no")
    b.call("diff-tree", False, to=tip)
    b.call("check-ignore", False, paths=["../other"])
    b.call("hash-object", False, file="missing")
    b.call("update-ref", False, ref=ref, new_oid=tip, delete="false")
    b.call("update-ref", False, ref="refs/heads/../../config", new_oid=tip)
    assert b.call("ping") == "pong"


def check_writes(repo, b, base, tip, blob):
    zero = "0" * len(tip)
    ref = "refs/heads/agent"
    check_errors(b, ref, tip)
    b.call("rev-parse", False, ref=ref)
    b.call("update-ref", False, ref=ref, new_oid=blob)
    b.call("update-ref", False, ref=ref, new_oid="f" * len(tip))
    b.call("update-ref", False, ref=ref, new_oid=base, reason="bad\nline")
    assert b.call("update-ref", ref=ref, new_oid=base, old_oid=zero, reason="create") == {"old_oid": zero, "new_oid": base}
    assert rev(repo, ref) == base
    b.call("update-ref", False, ref=ref, new_oid=tip, old_oid=zero)
    lock = repo / ".git/refs/heads/agent.lock"
    lock.write_text("busy")
    b.call("update-ref", False, ref=ref, new_oid=tip, old_oid=base)
    assert lock.read_text() == "busy" and rev(repo, ref) == base
    lock.unlink()
    git(repo, "pack-refs", "--all")
    b.call("update-ref", ref=ref, new_oid=tip, old_oid=base, reason="advance")
    assert rev(repo, ref) == tip and git(repo, "reflog", "show", "-1", "--format=%gs", ref) == b"advance\n"
    verify_refs(repo, b)
    git(repo, "update-ref", ref, base, tip)
    assert b.call("rev-parse", ref=ref)["oid"] == base
    git(repo, "symbolic-ref", "refs/heads/alias", ref)
    verify_refs(repo, b)
    b.call("update-ref", ref="refs/heads/alias", new_oid=tip, old_oid=base)
    assert rev(repo, ref) == tip
    b.call("update-ref", ref="refs/heads/alias", no_deref=True, new_oid=base, old_oid=tip)
    assert rev(repo, ref) == tip and rev(repo, "refs/heads/alias") == base
    b.call("update-ref", False, ref=ref, delete=True, old_oid=base)
    assert rev(repo, ref) == tip
    b.call("update-ref", ref=ref, delete=True, old_oid=tip)
    b.call("rev-parse", False, ref=ref)
    b.call("update-ref", ref="refs/tags/v1", delete=True)
    verify_refs(repo, b)
    assert not list((repo / ".git").rglob("*.lock"))


def parity(root, alg):
    repo = root / alg
    repo.mkdir()
    git(repo, "init", "-q", "-b", "main", "--object-format=" + alg)
    sub = repo / "sub"
    sub.mkdir()
    text = 'λ😀\t"\\\r\n'
    unusual = 'sub/a\t"\\\nβ'
    (repo / unusual).write_bytes(text.encode())
    (repo / "gone").write_text("old")
    (repo / "run").write_text("old")
    (repo / "run").chmod(0o755)
    (sub / "link").symlink_to("../run")
    (sub / "tracked.log").touch()
    for i in range(96):
        (sub / f"item-{i:02}").write_text(f"{i:02}\n")
    git(repo, "add", ".")
    git(repo, "commit", "-qm", "Base")
    base = rev(repo, "HEAD")
    git(repo, "tag", "-am", "Base", "v1")
    (repo / "gone").unlink()
    (repo / "run").write_text("new")
    binary = bytes(range(256)) * 300 + b"\xff!"
    (sub / "binary").write_bytes(binary)
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "Tip")
    tip = rev(repo, "HEAD")
    tree = rev(repo, "HEAD^{tree}")
    blob = rev(repo, "HEAD:" + unusual)
    git(repo, "tag", "-am", "Nested", "nested", "v1")
    git(repo, "tag", "-am", "Tree", "treetag", tree)
    with Batch(repo) as b:
        for query, want in (("git_dir", str(repo / ".git")), ("common_dir", str(repo / ".git")),
                            ("top_level", str(repo)), ("hash_alg", alg), ("is_bare", False)):
            assert b.call("rev-parse", query=query) == {query: want}
        for spec in ("HEAD", "main", "refs/heads/main", "v1", "v1^{tree}", "v1^{commit}",
                     "nested^{commit}", "treetag^{tree}", tip, tree + "^{tree}"):
            assert b.call("rev-parse", ref=spec) == {"oid": rev(repo, spec)}
        b.call("rev-parse", False, ref=blob + "^{commit}")
        for packed in (False, True):
            if packed:
                git(repo, "gc", "--quiet")
                git(repo, "multi-pack-index", "write")
            verify_refs(repo, b)
            assert b.call("ls-tree", oid=tip) == entries(git(repo, "ls-tree", "-z", tip), True)
            assert b.call("ls-tree", oid=tree, recursive=True, prefix="sub/") == entries(
                git(repo, "ls-tree", "-rz", tree, "sub/"), True)
            assert b.call("diff-tree", **{"from": base, "to": tree}) == changes(git(repo, *DIFF, base, tip))
            for oid in (tip, tree, blob, rev(repo, "HEAD:sub/binary"), rev(repo, "v1")):
                kind = git(repo, "cat-file", "-t", oid).decode().strip()
                data = git(repo, "cat-file", kind, oid)
                meta = {"type": kind, "size": len(data)}
                assert b.call("cat-file", oid=oid) == meta
                encoded = b"\0" in data
                content = base64.b64encode(data).decode() if encoded else data.decode()
                assert b.call("cat-file", oid=oid, content=True) == dict(
                    meta, encoding="base64" if encoded else "utf-8", content=content)
            assert b.call("cat-file", oid=blob, encoding="base64")["content"] == base64.b64encode(text.encode()).decode()
        verify_index(repo, b)
        assert b.call("dirty") == {"modified": [], "deleted": []}
        item = sub / "item-39"
        st = item.stat()
        item.write_text("99\n")
        os.utime(item, ns=(st.st_atime_ns, st.st_mtime_ns))
        (sub / "item-21").touch()
        (sub / "item-81").unlink()
        (sub / "link").unlink()
        (sub / "link").symlink_to("../new")
        assert b.call("dirty") == {"modified": ["sub/item-39", "sub/link"], "deleted": ["sub/item-81"]}
        (sub / "added").write_text("new\n")
        git(repo, "add", "-A")
        git(repo, "update-index", "--index-version=4")
        verify_index(repo, b, "sub/")
        assert b.call("dirty") == {"modified": [], "deleted": []}
        (repo / ".gitignore").write_text("*.log\n!ok.log\nbuild/\n/only\n")
        (repo / ".git/info/exclude").write_text("*.tmp\n")
        paths = ["file.log", "ok.log", "sub/tracked.log", "build/a", "a.tmp", "sub/only", "only", "sub/file.log", "sub/foo"]
        for rules in ("!file.log\nfoo\n", "!other.log\n"):
            (sub / ".gitignore").write_text(rules)
            expected = git(repo, "check-ignore", "--", *paths).decode().splitlines()
            assert b.call("check-ignore", paths=paths) == {"ignored": expected}
        for payload in ("", text, "nul\0" + text, "x" * 131072):
            oid = git(repo, "hash-object", "--stdin", data=payload.encode()).strip().decode()
            assert b.call("hash-object", content=payload) == {"oid": oid}
            assert b.call("hash-object", content=payload, write=True) == {"oid": oid}
            assert git(repo, "cat-file", "blob", oid) == payload.encode()
        (repo / "bytes").write_bytes(b"\xffno nul" + binary[1:250])
        oid = git(repo, "hash-object", "bytes").decode().strip()
        assert b.call("hash-object", file="bytes", write=True) == {"oid": oid}
        assert base64.b64decode(b.call("cat-file", oid=oid, content=True)["content"]) == (repo / "bytes").read_bytes()
        moved = root / (alg + "-moved")
        sub.rename(moved)
        sub.symlink_to(moved)
        assert b.call("dirty")["deleted"] == git(repo, "ls-files", "-z", "sub/").decode().split("\0")[:-1]
        b.call("check-ignore", False, paths=["sub/other"])
        sub.unlink()
        moved.rename(sub)
        check_writes(repo, b, base, tip, blob)
        assert b.call("quit") is None
        assert b.proc.wait(timeout=10) == 0
    linked = root / (alg + "-linked")
    git(repo, "worktree", "add", "-qb", "linked", linked, base)
    bare = root / (alg + "-bare")
    git(repo, "clone", "--bare", "-q", repo, bare)
    with Batch(linked) as b:
        assert b.call("rev-parse", query="common_dir")["common_dir"] == str(repo / ".git")
        assert b.call("rev-parse", query="git_dir")["git_dir"] == rev(linked, "--absolute-git-dir")
        verify_index(linked, b)
        b.call("update-ref", ref="HEAD", new_oid=tip, old_oid=base)
        assert rev(repo, "linked") == tip
        b.call("update-ref", ref="HEAD", new_oid=base, old_oid=tip, no_deref=True)
        assert rev(linked, "HEAD") == base and rev(repo, "linked") == tip
    with Batch(bare) as b:
        assert b.call("rev-parse", query="is_bare")["is_bare"] is True
        assert b.call("rev-parse", ref="HEAD")["oid"] == tip
        for op in ("ls-files", "dirty"):
            b.call(op, False)
        b.call("check-ignore", False, paths=["abc"])
        assert b.call("cat-file", oid=blob, content=True)["content"] == text
        b.call("update-ref", ref="refs/tags/test", new_oid=tip)
        verify_refs(bare, b)
    git(repo, "config", "core.hooksPath", "hooks")
    (repo / "hooks").mkdir()
    hook = repo / "hooks/reference-transaction"
    hook.write_text("#!/bin/sh\nexit 1\n")
    hook.chmod(0o755)
    update = {"op": "update-ref", "args": {"ref": "refs/heads/main", "new_oid": base}}
    rejected = subprocess.run([SRC, "-C", repo, "batch"], input=json.dumps(update).encode(), capture_output=True, env=ENV)
    assert rejected.returncode and not rejected.stdout and rev(repo, "HEAD") == tip
    for path in (repo, linked, bare):
        git(path, "fsck", "--full", "--strict")
    fallback = subprocess.run([SRC, "-C", repo, "batch", "--unknown"], capture_output=True, env=ENV)
    assert fallback.returncode and b"batch" in fallback.stderr
    print(f"batch {alg}: parity and fsck passed")


def fallback(root):
    help_text = subprocess.run([GIT, "init", "-h"], capture_output=True, env=ENV)
    if b"--ref-format" in help_text.stdout + help_text.stderr:
        repo = root / "reftable"
        repo.mkdir()
        git(repo, "init", "-q", "--ref-format=reftable")
        p = subprocess.run([SRC, "-C", repo, "batch"], input=b'{"op":"ping"}\n', capture_output=True, env=ENV)
        assert p.returncode and not p.stdout and b"batch" in p.stderr, p
        git(repo, "fsck", "--full", "--strict")


def benchmark(repo):
    git(repo, "init", "-q", "-b", "main")
    git(repo, "config", "gc.auto", "0")
    for i in range(64):
        d = repo / f"package-{i}"
        d.mkdir()
        for j in range(64):
            (d / f"unit-{j}.c").write_text(f"int value_{i}_{j}(void) {{ return {i + j}; }}\n" * 32)
    git(repo, "add", ".")
    git(repo, "commit", "-qm", "Base")
    base = rev(repo, "HEAD")
    (repo / "package-0/unit-1.c").write_text("int main(void) { return 0; }\n")
    git(repo, "commit", "-qam", "Edit")
    tip = rev(repo, "HEAD")
    git(repo, "-c", "pack.threads=2", "repack", "-adq")
    git(repo, "multi-pack-index", "write")
    (repo / ".gitignore").write_text("*.log\n")
    (repo / "package-4/unit-6.c").write_text("local edit\n")
    cases = []
    for i in range(10):
        prefix = f"package-{i}/"
        path = prefix + "unit-0.c"
        blob = rev(repo, "HEAD:" + path)
        cases += [
            ("rev-parse", {"ref": "HEAD"}, ("rev-parse", "HEAD")),
            ("rev-parse", {"ref": "HEAD^{tree}"}, ("rev-parse", "HEAD^{tree}")),
            ("refs", {}, REFS),
            ("cat-file", {"oid": blob, "content": True}, ("cat-file", "blob", blob)),
            ("ls-files", {"prefix": prefix}, ("ls-files", "--stage", "-z", prefix)),
            ("ls-tree", {"oid": tip, "recursive": True, "prefix": prefix}, ("ls-tree", "-rz", tip, prefix)),
            ("diff-tree", {"from": base, "to": tip}, (*DIFF, base, tip)),
            ("check-ignore", {"paths": ["out.log", path]}, ("check-ignore", "out.log", path)),
            ("hash-object", {"file": path}, ("hash-object", path)),
            ("dirty", {}, ("diff-files", "--name-status", "-z")),
        ]
    assert len(cases) == 100
    start = time.perf_counter_ns()
    baseline = [git(repo, *args) for _, _, args in cases]
    git_ns = time.perf_counter_ns() - start
    start = time.perf_counter_ns()
    with Batch(repo) as b:
        results = [b.call(op, **args) for op, args, _ in cases]
    batch_ns = time.perf_counter_ns() - start
    for (op, _, _), data, got in zip(cases, baseline, results):
        if op == "ls-files":
            got = [{k: v for k, v in entry.items() if k != "size"} for entry in got]
        expected = {
            "rev-parse": lambda: {"oid": data.decode().strip()},
            "hash-object": lambda: {"oid": data.decode().strip()},
            "refs": lambda: refs(data),
            "cat-file": lambda: {"type": "blob", "size": len(data), "content": data.decode(), "encoding": "utf-8"},
            "ls-files": lambda: entries(data, False),
            "ls-tree": lambda: entries(data, True),
            "diff-tree": lambda: changes(data),
            "check-ignore": lambda: {"ignored": data.decode().splitlines()},
            "dirty": lambda: {"modified": data.decode().split("\0")[1::2], "deleted": []},
        }[op]()
        assert got == expected, (op, got, expected)
    git(repo, "fsck", "--full", "--strict")
    print(f"4096 files, 100 operations: git={git_ns} ns, batch={batch_ns} ns, speedup={git_ns / batch_ns:.6f}x")


with tempfile.TemporaryDirectory() as temp:
    root_dir = Path(temp).resolve()
    if "--bench" in sys.argv:
        benchmark(root_dir)
    else:
        for algorithm in ("sha1", "sha256"):
            parity(root_dir, algorithm)
        fallback(root_dir)
