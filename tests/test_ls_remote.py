import http.server
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading


SRC_BIN = Path(sys.argv[1]).resolve()
env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_AUTHOR_NAME="Source", GIT_AUTHOR_EMAIL="source@example.org",
           GIT_COMMITTER_NAME="Source", GIT_COMMITTER_EMAIL="source@example.org")


def git(repo, *args):
    subprocess.run(["git", "-C", repo, *args], env=env, check=True)


def compare(repo, *args, status=0, native=True, upload=None):
    cmd = ["-C", repo, "ls-remote", *args]
    expected = subprocess.run(["git", *cmd], env=env, capture_output=True, timeout=10)
    assert expected.returncode == status, (cmd, expected.stderr)
    local = dict(env, PATH="") if native else env
    if upload is not None:
        trace = root / "git.trace"
        trace.unlink(missing_ok=True)
        local["GIT_TRACE2_EVENT"] = str(trace)
    actual = subprocess.run([SRC_BIN, *cmd], env=local, capture_output=True, timeout=10)
    if upload is not None:
        assert (trace.exists() and "upload-pack" in trace.read_text()) == upload, cmd
    assert (actual.returncode, actual.stdout, actual.stderr) == (status, expected.stdout, expected.stderr), (
        cmd, expected, actual)


class Upload(http.server.BaseHTTPRequestHandler):
    def respond(self, option, kind):
        _, fmt, version, _ = self.path.split("/", 3)
        protocol = "version=" + version if version != "0" else ""
        data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        body = subprocess.check_output(["git", "upload-pack", option, root / fmt], input=data,
                                       env=dict(env, GIT_PROTOCOL=protocol))
        if kind == "advertisement":
            if protocol:
                assert body.startswith(b"000eversion " + version.encode() + b"\n")
            if version != "2":
                body = b"001e# service=git-upload-pack\n0000" + body
        self.send_response(200)
        self.send_header("Content-Type", "application/x-git-upload-pack-" + kind)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.respond("--advertise-refs", "advertisement")

    def do_POST(self):
        self.respond("--stateless-rpc", "result")

    def log_message(self, *args):
        pass


with tempfile.TemporaryDirectory(dir="/tmp") as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upload) as web:
    root = Path(tmp).resolve()
    threading.Thread(target=web.serve_forever, daemon=True).start()
    for fmt in ("sha1", "sha256"):
        repo = root / fmt
        git(root, "init", "-q", "-b", "main", "--object-format=" + fmt, repo)
        compare(root, "--exit-code", repo, status=2, upload=False)
        git(repo, "commit", "-qm", "base", "--allow-empty")
        git(repo, "branch", "topic/nested")
        git(repo, "tag", "-am", "release", "v1")
        git(repo, "-c", "advice.nestedTag=false", "tag", "-am", "nested", "v2", "v1")
        git(repo, "tag", "plain")
        git(repo, "update-ref", "refs/archive/release", "v2")
        git(repo, "symbolic-ref", "refs/aliases/current", "refs/heads/main")
        git(repo, "update-ref", "refs/notes/test", "HEAD")
        urls = [f"http://127.0.0.1:{web.server_port}/{fmt}/{v}" for v in (2, 0, 1)]
        for url in (repo, repo.as_uri(), *urls):
            compare(root, "--symref", url)
        for url in (urls[0], urls[1]):
            compare(root, "--refs", url)
            compare(root, "--tags", url, "v[0-9]*")
            compare(root, "--exit-code", url, "v1^{}")
        compare(root, "--heads", "--", repo, "nest?d", "refs/heads/ma*")
        compare(root, "-q", "-t", "-h", urls[0], "topic/*", "plain")
        compare(root, "--exit-code", repo.as_uri(), "ested", status=2)
        git(repo, "pack-refs", "--all")
        git(repo, "commit", "-qm", "override packed main", "--allow-empty")
        compare(root, "--symref", fmt, upload=False)
        compare(root, "--refs", repo / ".git", upload=False)
        compare(root, "--tags", repo.as_uri(), "v2^{}", upload=False)
        bare = root / (fmt + " bare.git")
        git(root, "clone", "-q", "--bare", repo, bare)
        compare(root, "--symref", bare.as_uri(), upload=False)
        git(bare, "update-ref", "--no-deref", "HEAD", "main")
        compare(root, "--symref", bare, upload=False)
        git(bare, "symbolic-ref", "HEAD", "refs/tags/v2")
        compare(root, bare, "HEAD*", upload=False)
        git(bare, "config", "transfer.hideRefs", "refs/tags/")
        compare(root, "--symref", bare, upload=True)
        git(repo, "config", "uploadpack.hideRefs", "refs/archive/")
        compare(root, repo.as_uri(), upload=True)
        git(repo, "config", "--unset", "uploadpack.hideRefs")
        compare(root, "--sort=-refname", repo, native=False)
        compare(root, "--get-url", repo, native=False)
    compare(root, "sha1/.git/objects", status=128)
    compare(root, "./missing", status=128)
    compare(root, (root / "missing").as_uri(), status=128)
    client = root / "client"
    git(root, "init", "-q", "-b", "main", client)
    git(client, "remote", "add", "origin", str(root / "sha1"))
    compare(client)
    (root / "remotes").write_text('[remote "team"]\n url = local:repo/sha256\n'
                                  '[branch "main"]\n remote = team\n')
    (root / "rules").write_text(f'[url "{root}/"]\n insteadOf = local:repo/\n'
                               '[url "wrong/"]\n insteadOf = local:\n')
    git(client, "config", "include.path", str(root / "rules"))
    git(client, "config", f"includeIf.gitdir:{client}/.path", str(root / "remotes"))
    compare(client, "--symref", "team")
    compare(client, "local:repo/sha1", "main")
    compare(client)
    compare(client, "--quiet")
    web.shutdown()
