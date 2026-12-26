import base64
import http.server
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import threading
import zlib


def git(repo, *args):
    return subprocess.check_output(["git", "-C", repo, *args], text=True).strip()


class Receive(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, code, name, value, body=b""):
        self.send_response(code)
        self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def serve(self, post):
        suffix = "/git-receive-pack" if post else "/info/refs?service=git-receive-pack"
        assert self.path.endswith(suffix)
        route = self.path.removesuffix(suffix)
        auth = self.headers.get("Authorization")
        self.server.clients.append(self.client_address)
        self.server.requests.append((route, post, auth))
        data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if route == "/delta":
            env = dict(os.environ, GIT_PROJECT_ROOT=str(self.server.repo.parent), GIT_HTTP_EXPORT_ALL="1",
                       REQUEST_METHOD=self.command, PATH_INFO=self.path.split("?")[0],
                       QUERY_STRING=self.path.partition("?")[2], CONTENT_LENGTH=str(len(data)),
                       CONTENT_TYPE=self.headers.get("Content-Type", ""))
            if post:
                self.server.post = data
            response = subprocess.check_output(["git", "http-backend"], input=data, env=env)
            headers, body = response.split(b"\r\n\r\n", 1)
            kind = headers.split(b"Content-Type: ")[1].split(b"\r\n")[0].decode()
            self.reply(200, "Content-Type", kind, body)
            return
        if route in ("/private", "/move") and auth != basic("right"):
            self.reply(401, "WWW-Authenticate", 'Basic realm="push"')
            return
        if route == "/move":
            self.reply(307, "Location", self.server.destination + "/repo" + suffix)
            return
        args = ["git", "receive-pack", "--stateless-rpc"]
        if not post:
            args.append("--advertise-refs")
        body = subprocess.check_output([*args, self.server.repo], input=data, stderr=subprocess.PIPE)
        if not post:
            body = b"001f# service=git-receive-pack\n0000" + body
        if route == "/lost" and post:
            self.close_connection = True
            return
        if route == "/idle" and not post:
            self.close_connection = True
        kind = "result" if post else "advertisement"
        self.reply(200, "Content-Type", "application/x-git-receive-pack-" + kind, body)

    def do_GET(self):
        self.serve(False)

    def do_POST(self):
        self.serve(True)

    def log_message(self, *args):
        pass


def basic(password):
    return "Basic " + base64.b64encode(f"test:{password}".encode()).decode()


def start(server, repo):
    server.repo = repo
    server.requests = []
    server.clients = []
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return f"http://127.0.0.1:{server.server_port}"


def script(path, body):
    path.write_text("#!/bin/sh\n" + body)
    path.chmod(0o700)


def act_push(src, repo, remote, server, base, new):
    env = dict(os.environ, GIT_CONFIG_COUNT="6", GIT_OPTIONAL_LOCKS="0", GIT_CONFIG_GLOBAL=os.devnull)
    for i, (key, value) in enumerate((("core.hooksPath", "/dev/null"), ("core.fsmonitor", "false"),
                                      ("maintenance.auto", "false"), ("gc.auto", "0"),
                                      ("core.quotepath", "false"), ("core.lockfilePid", "true"))):
        env[f"GIT_CONFIG_KEY_{i}"] = key
        env[f"GIT_CONFIG_VALUE_{i}"] = value
    ref = "refs/heads/review"
    control = repo.parent / "control"
    git(repo, "init", "-q", "--bare", "--object-format=" + git(repo, "rev-parse", "--show-object-format"), control)
    for value in (base, new, new, base, "+" + base, "+" + new, "", "f" * len(base), git(repo, "rev-parse", "HEAD^{tree}")):
        if value == "+" + base:
            git(repo, "config", "core.abbrev", "11")
        args = ["-C", repo, "push", "--porcelain", "--", "origin", value + ":" + ref]
        server.repo = control
        expected = subprocess.run([os.environ["REAL_GIT"], *args], env=env, capture_output=True, timeout=30)
        server.repo = remote
        actual = subprocess.run([src, *args], env=dict(env, PATH="", GIT_EXEC_PATH=""), capture_output=True, timeout=30)
        assert (actual.returncode, actual.stdout) == (expected.returncode, expected.stdout), (expected, actual)
        assert git(remote, "for-each-ref", ref) == git(control, "for-each-ref", ref)
    assert not (repo / "hook-input").exists()
    git(repo, "config", "--unset", "core.abbrev")
    shim = repo.parent / "git"
    script(shim, 'test "$1" = push && exit 99\n')
    for bad in ({"GIT_CONFIG_VALUE_0": "/tmp/evil"}, {"GIT_CONFIG_VALUE_1": "true"},
                {"GIT_CONFIG_KEY_3": "unknown.key"}, {"GIT_CONFIG_COUNT": "6x"},
                {"GIT_CONFIG_COUNT": "7", "GIT_CONFIG_KEY_6": "core.fsmonitor"},
                {"GIT_CONFIG_PARAMETERS": "'core.hooksPath'='/tmp/evil'"}):
        p = subprocess.run([src, *args], env=dict(env, PATH=str(repo.parent), **bad), timeout=20)
        assert p.returncode == 99, (bad, p)
    shim.unlink()


def check_deltas(post, raw, count):
    pack = post[post.index(b"PACK"):]
    entries = pack[12:]
    depths = {}
    for _ in range(int.from_bytes(pack[8:12], "big")):
        start = len(pack) - len(entries)
        kind = entries[0] >> 4 & 7
        pos = 0
        while entries[pos] & 128:
            pos += 1
        pos += 1
        if kind == 7:
            depths[start] = 1
            pos += raw
        elif kind == 6:
            distance = entries[pos] & 127
            while entries[pos] & 128:
                pos += 1
                distance = (distance + 1) * 128 + (entries[pos] & 127)
            pos += 1
            depths[start] = depths[start - distance] + 1
        stream = zlib.decompressobj()
        stream.decompress(entries[pos:])
        entries = stream.unused_data
    assert len(entries) == raw
    assert sorted(depths.values()) == sorted(list(range(1, count + 1)) * 2), depths


def delta_push(src, root, fmt, url, server):
    repo, remote, checkout = root / "edits", root / "delta", root / "checkout"
    checkout.mkdir()
    git(root, "init", "-q", "-b", "main", "--object-format=" + fmt, repo)
    git(root, "init", "-q", "-b", "main", "--object-format=" + fmt, "--bare", remote)
    git(remote, "config", "http.receivepack", "true")
    git(repo, "remote", "add", "origin", url + "/delta" if url else remote)
    folder = repo / "nested"
    folder.mkdir()
    for i in range(20):
        (folder / str(i)).touch()
    data = bytearray(random.Random(3316).randbytes(256 * 1024))
    edit = random.Random(7).randbytes(128).hex().encode()
    for count in (0, 1, 3):
        for i in range(max(count, 1)):
            if count:
                pos = (i + count) * 32767
                data[pos:pos + 5] = edit
            (folder / "data").write_bytes(data)
            git(repo, "add", "nested")
            git(repo, "commit", "-qm", "edit")
        subprocess.run([src, "-C", repo, "push", "--quiet", "origin", "main"], check=True,
                       env=dict(os.environ, PATH=""), timeout=30)
        git(remote, "fsck", "--full", "--strict")
        git(remote, "--work-tree=" + str(checkout), "checkout", "-f", "main", "--", "nested/data")
        assert (checkout / "nested/data").read_bytes() == data
        if count and server:
            assert len(server.post) < len(data) // 20, len(server.post)
            check_deltas(server.post, len(git(repo, "rev-parse", "HEAD")) // 2, count)


def exercise(src, root, fmt, server=None, other=None):
    url = start(server, root / "remote") if server else None
    delta_push(src, root, fmt, url, server)
    repo, remote = root / "client", root / "remote"
    for directory, extra in ((repo, []), (remote, ["--bare"])):
        git(root, "init", "-q", "-b", "main", "--object-format=" + fmt, *extra, directory)

    def push(*args, status=0, path=""):
        result = subprocess.run([src, "-C", root, "-Cclient", "push", *args], env=dict(os.environ, PATH=path),
                                capture_output=True, timeout=30)
        assert result.returncode == status, (fmt, url, args, result)

    def tip(directory, ref="main"):
        return git(directory, "rev-parse", ref)

    git(repo, "remote", "add", "origin", url + "/repo" if url else remote)
    git(repo, "config", "branch.main.description", "preserve me")
    git(repo, "config", "branch.main.remote", "old")
    git(repo, "config", "branch.main.merge", "refs/heads/old")
    config = repo / ".git/config"
    config.chmod(0o600)
    block = random.Random(3316).randbytes(65535)
    (repo / "data").write_bytes(block + bytes(range(256)) * 300 + block)
    (repo / "shared").mkdir()
    (repo / "shared/empty").touch()
    git(repo, "add", "data", "shared")
    git(repo, "commit", "-qm", "base")
    base = tip(repo)
    if not server:
        private = git(repo, "commit-tree", "HEAD^{tree}", "-m", "private")
        git(repo, "update-ref", "refs/heads/private", private)
        git(repo, "repack", "-adq")
        global_config = root / ".gitconfig"
        global_config.write_text('[include]\n path = missing\n')
        with config.open("a") as f:
            f.write(f'[includeIf "gitdir:{repo.resolve()}/"]\n path = ../../local\n')
        local = root / "local"
        local.write_text('[hook "check"]\n event = pre-push\n')
        guard = root / "guard"
        guard.mkdir()
        script(guard / "git", 'test "$1" = push && exit 99\n')
        push("origin", "main", path=str(guard), status=99)
        assert not git(remote, "for-each-ref")
        local.write_text("[user]\n name = Test\n")
    before = config.read_bytes()
    push("--dry-run", "-u", "origin", "main")
    assert config.read_bytes() == before and not git(remote, "for-each-ref")
    push("-u", "origin", "main")
    assert tip(remote) == tip(repo, "origin/main") == base
    if not server:
        assert git(repo, "config", "--get", "user.name") == "Test"
        push()
        global_config.unlink()
        assert subprocess.run(["git", "-C", remote, "cat-file", "-e", private]).returncode == 1
    else:
        assert server.clients[-2] == server.clients[-1]
        push(url + "/idle", "main:idle")
        assert server.clients[-2] != server.clients[-1] and tip(remote, "idle") == base
        push(url + "/lost", "main:lost", status=1)
        assert tip(remote, "lost") == base
        assert server.requests.count(("/lost", True, None)) == 1, server.requests
    assert config.stat().st_mode & 0o777 == 0o600
    for key, value in (("remote", "origin"), ("merge", "refs/heads/main"), ("description", "preserve me")):
        assert git(repo, "config", "--get-all", "branch.main." + key) == value

    (repo / "data").write_text("new content")
    git(repo, "commit", "-qam", "next")
    new = tip(repo)
    update = remote / "hooks/update"
    script(update, 'test "$1" != refs/heads/second\n')
    push("--atomic", "origin", "HEAD", "HEAD:second", status=1)
    assert tip(remote) == tip(repo, "origin/main") == base
    assert not git(remote, "for-each-ref", "refs/heads/second")
    update.unlink()
    push("--atomic", "origin", "HEAD", "HEAD:second")
    assert tip(remote) == tip(remote, "second") == new
    assert tip(repo, "origin/second") == new
    rewind = base + ":main"
    push("origin", rewind, status=1)
    push("--force-with-lease=main:" + base, "origin", rewind, status=1)
    assert tip(remote) == tip(repo, "origin/main") == new
    push("--force-with-lease=main:" + new, "origin", rewind)
    assert tip(remote) == tip(repo, "origin/main") == base
    git(remote, "update-ref", "refs/heads/main", new)
    push("--force-with-lease", "origin", rewind, status=1)
    assert tip(remote) == new and tip(repo, "origin/main") == base
    push("--force-with-lease=main:origin/main", "origin", rewind, status=1)
    assert tip(remote) == new and tip(repo, "origin/main") == base
    push("--force-with-lease=refs/heads/main:refs/heads/main", "origin", rewind)
    assert tip(remote) == tip(repo, "origin/main") == base
    git(repo, "pack-refs", "--all")
    push("--delete", "origin", "second")
    assert not git(remote, "for-each-ref", "refs/heads/second")
    assert not git(repo, "for-each-ref", "refs/remotes/origin/second")
    assert tip(repo, "origin/main") == base

    git(repo, "branch", "nested/loose")
    git(repo, "tag", "local-only")
    push("--all", "origin", "main", status=128)
    push("--all", "--tags", status=128)
    push("--all")
    if not server:
        git(repo, "config", "--unset", f"includeIf.gitdir:{repo.resolve()}/.path")
    assert tip(remote) == tip(remote, "nested/loose") == tip(repo, "origin/nested/loose") == new
    assert not git(remote, "for-each-ref", "refs/tags/local-only")
    git(remote, "tag", "nested/loose", new)
    git(remote, "tag", "remote-only", new)
    push("-d", "origin", "nested/loose", status=1)
    push("--delete", "origin", "remote-only", "missing", status=1)
    assert tip(remote, "refs/tags/remote-only") == tip(remote, "refs/tags/nested/loose") == new
    push("-d", "origin", "refs/tags/nested/loose", "remote-only", "refs/heads/nested/loose")
    assert not git(remote, "for-each-ref", "refs/tags", "refs/heads/nested/loose")
    assert not git(repo, "for-each-ref", "refs/remotes/origin/nested/loose")
    git(remote, "update-ref", "refs/heads/main", base)
    git(repo, "remote", "rename", "origin", "upstream")
    git(repo, "config", "push.default", "simple")
    git(repo, "config", "branch.main.merge", "refs/heads/other")
    push(status=1)
    assert tip(remote) == base and not git(remote, "for-each-ref", "refs/heads/other")
    git(repo, "config", "branch.main.merge", "refs/heads/main")
    push()
    assert tip(remote) == tip(repo, "upstream/main") == new
    git(repo, "remote", "rename", "upstream", "origin")
    git(repo, "config", "push.default", "current")
    git(repo, "config", "--unset", "branch.main.merge")
    git(remote, "update-ref", "refs/heads/main", base)
    push("origin")
    assert tip(remote) == new
    git(repo, "config", "--unset", "push.default")
    git(repo, "tag", "-am", "release", "release/v1", base)
    git(repo, "pack-refs", "--all")
    git(repo, "tag", "latest")
    git(repo, "tag", "-am", "blob", "data", "HEAD:data")
    push("origin", "--tags")
    for tag in ("release/v1", "latest", "data"):
        assert tip(remote, "refs/tags/" + tag) == tip(repo, "refs/tags/" + tag)
    assert tip(remote, "release/v1^{}") == base
    assert tip(remote, "data^{}") == tip(repo, "HEAD:data")
    git(repo, "tag", "-f", "latest", base)
    push("origin", "--tags", status=1)
    assert tip(remote, "latest") == new
    push("--force", "origin", rewind)
    assert tip(remote) == base

    hook = repo / ".git/hooks/pre-push"
    script(hook, 'cat >hook-input\nexit 1\n')
    if server:
        act_push(src, repo, remote, server, base, new)
    push("origin", "main", status=1, path=os.environ["PATH"])
    assert (repo / "hook-input").read_text().split() == ["refs/heads/main", new, "refs/heads/main", base]
    assert tip(remote) == base
    hook.unlink()
    if url:
        credentials(repo, root, url, push, remote, base, new, server, other)
    for directory in (remote, repo):
        git(directory, "fsck", "--full", "--strict")


def credentials(repo, root, url, push, remote, base, new, server, other):
    helper = root / "helper"
    script(helper, '''while IFS= read -r field; do
    case "$field" in
        host=*) host=$field;;
        username=*) user=$field;;
        password=*) pass=$field;;
    esac
done
echo "$1 $host $user $pass" >> "$HOME/credentials"
if [ "$1" = get ]; then echo username=test; echo password="$TEST_PASSWORD"; fi
''')
    git(repo, "config", "credential.helper", helper)
    tools = root / "tools"
    tools.mkdir()
    script(tools / "git", 'test "$1" = credential || exit 99\nexec "$REAL_GIT" "$@"\n')
    log = root / "credentials"
    host = "host=" + url.removeprefix("http://")
    for password, status, action in (("wrong", 1, "erase"), ("right", 0, "store")):
        os.environ["TEST_PASSWORD"] = password
        log.write_text("")
        server.requests.clear()
        push(url + "/private", "main", status=status, path=str(tools))
        assert server.requests[:2] == [("/private", False, None), ("/private", False, basic(password))]
        assert log.read_text().splitlines() == [f"get {host}  ", f"{action} {host} username=test password={password}"]
        assert git(remote, "rev-parse", "main") == (base if status else new)
    server.requests.clear()
    push(url + "/move", "main:redirected", path=str(tools))
    assert server.requests == [("/move", False, None), ("/move", False, basic("right"))]
    assert other.requests == [("/repo", False, None), ("/repo", True, None)]
    assert git(remote, "rev-parse", "redirected") == new


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve()
    real_git = shutil.which("git")
    for key in list(os.environ):
        if key.startswith("GIT_"):
            del os.environ[key]
    os.environ.update(GIT_CONFIG_NOSYSTEM="1", GIT_TERMINAL_PROMPT="0", REAL_GIT=real_git,
                      GIT_AUTHOR_NAME="Test", GIT_COMMITTER_NAME="Test",
                      GIT_AUTHOR_EMAIL="test@example.org", GIT_COMMITTER_EMAIL="test@example.org")
    for algorithm in ("sha1", "sha256"):
        for web in (False, True):
            with tempfile.TemporaryDirectory() as tmp:
                os.environ.update(HOME=tmp, XDG_CONFIG_HOME=tmp)
                folder = Path(tmp)
                if not web:
                    exercise(binary, folder, algorithm)
                    continue
                address = ("127.0.0.1", 0)
                with http.server.ThreadingHTTPServer(address, Receive) as server, \
                        http.server.ThreadingHTTPServer(address, Receive) as other:
                    server.destination = start(other, folder / "remote")
                    try:
                        exercise(binary, folder, algorithm, server, other)
                    finally:
                        server.shutdown()
                        other.shutdown()
