import concurrent.futures
import http.server
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

src = Path(sys.argv[1]).resolve()
requests = packs = 0
broken = False
gate = threading.Event()
gate.set()


def git(repo, *args):
    return subprocess.check_output(["git", "-C", repo, *args], text=True).strip()


class Upload(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, body, kind):
        self.send_response(200)
        self.send_header("Content-Type", "application/x-git-upload-pack-" + kind)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply(self.pack("--advertise-refs"), "advertisement")

    def do_POST(self):
        global requests, packs
        data = self.rfile.read(int(self.headers["Content-Length"]))
        if b"command=ls-refs" in data:
            requests += 1
            if broken:
                stalled.set()
                assert gate.wait(10)
                self.reply(b"zzzz", "result")
                return
            assert gate.wait(10)
        else:
            packs += 1
        self.reply(self.pack("--stateless-rpc", data), "result")

    def pack(self, option, data=b""):
        return subprocess.check_output(["git", "upload-pack", option, source], input=data,
            env=dict(os.environ, GIT_PROTOCOL=self.headers.get("Git-Protocol", "")))

    def log_message(self, *args):
        pass


def native(repo, *args):
    subprocess.check_call([src, "-C", repo, "fetch", "-q", *args], timeout=20,
                          env=dict(os.environ, PATH=""))


def fetch(repo):
    native(repo, "origin", "main")


def check(repo):
    oid = git(source, "rev-parse", "main")
    assert git(repo, "rev-parse", "origin/main") == oid
    data = (Path(git(repo, "rev-parse", "--absolute-git-dir")) / "FETCH_HEAD").read_text()
    assert data == f"{oid}\t\tbranch 'main' of {url[:-4]}\n", data
    git(repo, "fsck", "--full", "--strict")


with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upload) as server, tempfile.TemporaryDirectory(dir="/tmp") as tmp:
    os.environ.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                      XDG_RUNTIME_DIR=tmp, GIT_AUTHOR_NAME="Test Author", GIT_COMMITTER_NAME="Test Author",
                      GIT_AUTHOR_EMAIL="test@example.invalid", GIT_COMMITTER_EMAIL="test@example.invalid")
    source = Path(tmp, "source")
    repo = Path(tmp, "clone")
    git(tmp, "init", "-q", "-b", "main", source)
    text = "".join(f"line {i}\n" for i in range(5000))
    (source / "file").write_text(text)
    git(source, "add", "file")
    git(source, "commit", "-qm", "base")
    git(tmp, "clone", "-q", source, repo)
    url = f"http://127.0.0.1:{server.server_port}/source.git"
    git(repo, "remote", "set-url", "origin", url)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    head = repo / ".git" / "FETCH_HEAD"
    head.write_text("preserve")
    native(repo, "--no-write-fetch-head", "--no-tags", "origin", "refs/heads/main")
    assert head.read_text() == "preserve"

    (source / "file").write_text(text + "advance\n")
    git(source, "commit", "-qam", "advance")
    fetch(repo)
    check(repo)
    git(source, "reset", "--hard", "HEAD^")
    fetch(repo)
    check(repo)

    assert packs == 1
    assert git(repo, "reflog", "show", "-1", "--format=%H", "origin/main") == git(source, "rev-parse", "main")
    git(source, "commit", "--allow-empty", "-qm", "shared")
    trees = [Path(tmp, str(i)) for i in range(10)]
    for tree in trees:
        git(repo, "worktree", "add", "-q", "--detach", tree)
    requests = 0
    gate.clear()
    with concurrent.futures.ThreadPoolExecutor(10) as pool:
        futures = [pool.submit(fetch, tree) for tree in trees]
        threading.Timer(1, gate.set).start()
        for future in futures:
            future.result()
    assert requests == 1 and packs == 2, (requests, packs)
    for tree in trees:
        check(tree)

    broken = True
    args = [src, "-C", repo, "fetch", "-q", "origin", "main"]
    gate.clear()
    stalled = threading.Event()
    with subprocess.Popen(args, env=dict(os.environ, PATH="")) as pending:
        try:
            assert stalled.wait(10)
            assert head.read_bytes() == b""
            subprocess.check_call([src, "-C", repo, "fetch", "-q", source, "main"], timeout=10)
            published = head.read_bytes()
            assert published.startswith(git(source, "rev-parse", "main").encode() + b"\t")
        finally:
            gate.set()
        assert pending.wait(timeout=20) == 1
    assert head.read_bytes() == published
    broken = False

    git(source, "branch", "topic")
    git(source, "commit", "--allow-empty", "-qm", "default")
    native(repo, "origin")
    for branch in ("main", "topic"):
        oid = git(source, "rev-parse", branch)
        assert git(repo, "rev-parse", "origin/" + branch) == oid
        assert oid in head.read_text()
    git(repo, "fsck", "--full", "--strict")

    git(source, "tag", "main")
    fetch(repo)
    assert "\t\ttag 'main' of " in head.read_text()
    source = Path(tmp, "sha256")
    repo = Path(tmp, "clone256")
    git(tmp, "init", "-q", "-b", "main", "--object-format=sha256", source)
    git(source, "commit", "--allow-empty", "-qm", "base")
    git(tmp, "clone", "-q", source, repo)
    git(repo, "remote", "set-url", "origin", url)
    git(source, "commit", "--allow-empty", "-qm", "advance")
    native(repo)
    check(repo)
    server.shutdown()
