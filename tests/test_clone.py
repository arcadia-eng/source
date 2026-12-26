import http.server
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

src = Path(sys.argv[1]).resolve()


def git(repo, *args):
    return subprocess.check_output(["git", "-C", repo, *args], text=True).strip()


def config(repo):
    return sorted(git(repo, "config", "--local", "--list").splitlines())


def local_clones(source, fmt):
    if fmt == "sha1":
        dest = root / "conditional"
        config_file = root / "global"
        settings = root / "local-settings"
        settings.write_text('[url "file:///wrong/"]\n insteadOf = file:///\n')
        env = dict(os.environ, GIT_CONFIG_GLOBAL=str(config_file), PATH=str(guard))
        args = [src, "clone", source, dest]
        for section in ("include", f'includeIf "gitdir:{dest}/.git"', 'includeIf "onbranch:main"'):
            config_file.write_text(f'[{section}]\n path = local-settings\n')
            p = subprocess.run(args, env=env, timeout=20)
            assert p.returncode == 91 and not dest.exists(), p
            denied.unlink()
        settings.write_text('[user]\n email = test@example.org\n')
        config_file.write_text(f'[include]\n path = missing\n path = local-settings\n'
                               f'[includeIf "gitdir:{dest}-other/"]\n path = global\n')
        subprocess.check_call(args, env=dict(env, PATH=""), timeout=20)
        assert git(dest, "rev-parse", "HEAD") == git(source, "rev-parse", "HEAD")
    empty = root / f"empty-{fmt}"
    git(root, "init", "-q", "--bare", "-b", "trunk", "--object-format=" + fmt, empty)
    git(source, "repack", "-ad")
    git(source, "commit", "-qm", "loose tip", "--allow-empty")
    bare = root / f"bare {fmt}"
    for i, (repo, flags) in enumerate(((source, ("-o", "upstream")), (source, ("--bare", "--origin=mirror")),
                                        (bare, ()), (bare, ("--no-checkout",)), (bare, ("-b", "topic/first")),
                                        (empty, ("--origin", "other")))):
        dest = bare if "--bare" in flags else root / f"local-{fmt}-{i}"
        control = root / f"control-{fmt}-{i}"
        native(repo, dest, *flags)
        git(root, "clone", "-q", *flags, repo, control)
        git(dest, "fsck", "--full", "--strict")
        assert config(dest) == config(control), (fmt, flags, config(dest), config(control))
        for args in (("symbolic-ref", "HEAD"), ("for-each-ref", "--format=%(refname) %(objectname) %(symref)")):
            assert git(dest, *args) == git(control, *args), (fmt, flags, args)
        if dest != bare:
            assert git(dest, "status", "--porcelain") == git(control, "status", "--porcelain")
    copy = root / f"local-{fmt}-0"
    git(source, "commit", "-qm", "next", "--allow-empty")
    git(source, "branch", "later")
    subprocess.check_call([src, "-C", copy, "fetch", "-q"], timeout=20,
                          env=dict(os.environ, PATH=str(guard)))
    assert not denied.exists(), denied.read_text()
    assert git(copy, "rev-parse", "upstream/later") == git(source, "rev-parse", "later")
    git(copy, "fsck", "--full", "--strict")
    pack = next((source / ".git/objects/pack").glob("*.pack"))
    cloned = copy / ".git/objects/pack" / pack.name
    assert not pack.samefile(cloned) and pack.read_bytes() == cloned.read_bytes()
    cloned.chmod(0o644)
    cloned.write_bytes(b"independent")
    git(source, "fsck", "--full", "--strict")
    cloned.unlink()
    cloned.symlink_to(pack)
    native(copy, root / "unsafe", status=128)
    assert not (root / "unsafe").exists()


class Upload(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, option, kind, data=b""):
        name, fault = self.path.split("/")[1:3]
        protocol = "" if fault == "v0" else self.headers.get("Git-Protocol", "")
        body = subprocess.check_output(["git", "upload-pack", option, root / name], input=data,
                                       env=dict(os.environ, GIT_PROTOCOL=protocol))
        if not protocol and kind == "advertisement":
            body = b"001e# service=git-upload-pack\n0000" + body
        if b"command=fetch" in data:
            if fault == "truncate":
                body = body[:-12]
            elif fault == "corrupt":
                offset = body.index(b"PACK") + 12
                body = body[:offset] + bytes([body[offset] ^ 1]) + body[offset + 1:]
        self.send_response(200)
        self.send_header("Content-Type", "application/x-git-upload-pack-" + kind)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply("--advertise-refs", "advertisement")

    def do_POST(self):
        self.reply("--stateless-rpc", "result", self.rfile.read(int(self.headers["Content-Length"])))

    def log_message(self, *args):
        pass


def native(url, dest, *args, status=0):
    path = "" if isinstance(url, Path) or any(a.startswith(("--depth", "--origin")) for a in args) else str(guard)
    p = subprocess.run([src, "-C", root, "clone", "-q", *args, url, dest], timeout=20,
                       env=dict(os.environ, PATH=path, GIT_EXEC_PATH=str(guard)))
    assert not denied.exists(), denied.read_text()
    assert p.returncode == status, (args, p.returncode)
    assert not list(root.glob(".src-clone-*"))


with tempfile.TemporaryDirectory(dir="/tmp") as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upload) as server:
    root = Path(tmp).resolve()
    os.environ.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1", XDG_RUNTIME_DIR=tmp,
                      GIT_AUTHOR_NAME="Test", GIT_AUTHOR_EMAIL="test@example.org",
                      GIT_COMMITTER_NAME="Test", GIT_COMMITTER_EMAIL="test@example.org")
    guard = root / "guard"
    guard.mkdir()
    denied = guard / "denied"
    for name in ("git", "git-clone", "git-remote-http", "git-remote-https"):
        shim = guard / name
        shim.write_text(f'#!/bin/sh\necho "$0 $*" >> "{denied}"\nexit 91\n')
        shim.chmod(0o755)
    (guard / "git-upload-pack").symlink_to(Path(git(root, "--exec-path")) / "git-upload-pack")
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_port}"
    for fmt in ("sha1", "sha256"):
        source = root / fmt
        git(root, "init", "-q", "-b", "main", "--object-format=" + fmt, source)
        (source / "dir").mkdir()
        script = source / "dir/run"
        script.write_text("first\n")
        script.chmod(0o755)
        (source / "link").symlink_to("dir/run")
        for n in range(192):
            path = source / "dir" / str(n % 8) / str(n)
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(bytes([n]) * (n * 32))
        git(source, "add", ".")
        git(source, "commit", "-qm", "first")
        git(source, "branch", "topic/first")
        git(source, "tag", "-am", "first", "v1")
        script.write_text("second\n")
        git(source, "commit", "-qam", "second")
        git(source, "switch", "-qc", "side", "HEAD^")
        git(source, "commit", "--allow-empty", "-qm", "side")
        git(source, "switch", "-q", "main")
        git(source, "merge", "-qm", "merge", "side")
        git(source, "tag", "-am", "tip", "v2")
        git(source, "pack-refs", "--all")
        url = f"{base}/{fmt}/ok"
        for i, flags in enumerate(((), ("--bare",), ("--no-checkout",), ("--branch", "topic/first"),
                                   ("--origin", "upstream"), ("--origin=mirror", "--single-branch"),
                                   ("--single-branch", "-b", "topic/first"), ("--single-branch", "-b", "main"),
                                   ("--depth=1",), ("--depth", "2", "--no-checkout"),
                                   ("--depth=2", "--bare"), ("--depth", "1", "--single-branch", "--branch", "topic/first"))):
            dest = root / f"copy-{fmt}-{i}"
            control = root / f"git-{fmt}-{i}"
            native(url, dest, *flags)
            git(root, "clone", "-q", *flags, url, control)
            git(dest, "fsck", "--full", "--strict")
            for args in (("show-ref", "--head"), ("symbolic-ref", "HEAD"), ("rev-parse", "--show-object-format")):
                assert git(dest, *args) == git(control, *args), (fmt, flags, args)
            assert config(dest) == config(control), (fmt, flags, config(dest), config(control))
            bare = "--bare" in flags
            metadata = dest if bare else dest / ".git"
            assert (metadata / "packed-refs").is_file()
            boundary = metadata / "shallow"
            expected = (control if bare else control / ".git") / "shallow"
            assert boundary.exists() == expected.exists()
            if expected.exists():
                assert boundary.read_bytes() == expected.read_bytes()
            if not flags or boundary.exists() or "--origin" in flags:
                subprocess.check_call([src, "-C", dest, "fetch", "-q"], timeout=20,
                                      env=dict(os.environ, PATH="", GIT_EXEC_PATH=""))
            if not bare:
                assert git(dest, "status", "--porcelain") == git(control, "status", "--porcelain")
                assert (metadata / "index").exists() == ("--no-checkout" not in flags)
                if "--no-checkout" not in flags:
                    assert os.readlink(dest / "link") == os.readlink(control / "link")
                    for path in (control / "dir").rglob("*"):
                        if path.is_file():
                            copy = dest / path.relative_to(control)
                            assert copy.stat().st_mode == path.stat().st_mode
                            assert copy.read_bytes() == path.read_bytes()
        missing = root / f"missing-{fmt}"
        native(url, missing, "--single-branch", "-b", "absent", status=128)
        assert not missing.exists()
        git(source, "-c", "advice.nestedTag=false", "tag", "-am", "release", "release", "v1")
        tag = root / f"tag-{fmt}"
        native(url, tag, "--single-branch", "-b", "release")
        assert git(tag, "rev-parse", "HEAD") == git(source, "rev-parse", "release^{}")
        assert git(tag, "show-ref") == git(source, "show-ref", "--tags", "v1", "release")
        assert git(tag, "config", "remote.origin.fetch") == "+refs/tags/release:refs/tags/release"
        assert (tag / "dir/run").read_text() == "first\n"
        local_clones(source, fmt)
    for invalid in ("", "-bad", "a..b", "a:b", "a.lock", "a\nb"):
        native(source, root / "invalid", "-o", invalid, status=128)
    native(url, source, status=128)
    assert script.read_text() == "second\n" and not git(source, "status", "--porcelain")
    blob = git(source, "rev-parse", "HEAD:dir/run")
    git(source, "update-index", "--add", "--cacheinfo", f"100644,{blob},DIR/4/other")
    git(source, "commit", "-qm", "shared directory on a case-insensitive filesystem")
    shared = root / "shared"
    native(url, shared)
    assert (shared / "DIR/4/other").read_bytes() == script.read_bytes()
    assert not git(shared, "status", "--porcelain")
    target = subprocess.check_output(["git", "-C", source, "hash-object", "-w", "--stdin"],
                                     input=b"x" * 8192).decode().strip()
    git(source, "update-index", "--add", "--cacheinfo", f"120000,{target},dir/4/invalid-link")
    git(source, "commit", "-qm", "unrepresentable symlink")
    native(url, root / "skip-invalid", "--no-checkout")
    native(url, root / "failed-checkout", status=128)
    assert not (root / "failed-checkout").exists()
    for fault in ("truncate", "corrupt"):
        dest = root / fault
        native(f"{base}/sha1/{fault}", dest, status=128)
        assert not dest.exists()
    bundle = root / "source.bundle"
    git(root / "sha1", "bundle", "create", bundle, "--all")
    for i, args in enumerate(((f"{base}/sha1/v0",), (bundle,))):
        dest = root / f"fallback-{i}"
        subprocess.check_call([src, "clone", "-q", *args, dest], timeout=20)
        git(dest, "fsck", "--full", "--strict")
        assert git(dest, "rev-parse", "HEAD") == git(root / "sha1", "rev-parse", "HEAD")
        assert git(dest, "rev-parse", "--is-shallow-repository") == "false"
    server.shutdown()
