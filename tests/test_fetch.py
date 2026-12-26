import concurrent.futures
import http.server
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading

src = Path(sys.argv[1]).resolve()
requests = packs = 0
broken = False
fault = None
redirects = {}
traffic = []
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

    def edge(self, code, name, value):
        self.send_response(code)
        self.send_header(name, value)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def record(self):
        traffic.append((self.headers["Host"], self.path, "Authorization" in self.headers))

    def do_GET(self):
        self.record()
        base, _, suffix = self.path.partition("/info/refs")
        if base.startswith("/private") and self.headers.get("Authorization") != "Basic dGVzdDpvaw==":
            self.edge(401, "WWW-Authenticate", 'Basic realm="fetch"')
            return
        if base in redirects:
            code, target = redirects[base]
            self.edge(code, "Location", target + "/info/refs" + suffix)
            return
        self.reply(self.pack("--advertise-refs"), "advertisement")

    def do_POST(self):
        global requests, packs
        self.record()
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
        body = self.pack("--stateless-rpc", data)
        if fault and b"command=fetch" in data:
            start = body.index(b"PACK") + 12
            if fault == "truncate":
                body = body[:-12]
            else:
                body = body[:start] + bytes([body[start] ^ 1]) + body[start + 1:]
        self.reply(body, "result")

    def pack(self, option, data=b""):
        return subprocess.check_output(["git", "upload-pack", option, source], input=data,
            env=dict(os.environ, GIT_PROTOCOL=self.headers.get("Git-Protocol", "")))

    def log_message(self, *args):
        pass


def act_fetch(fmt):
    env = dict(os.environ, GIT_CONFIG_COUNT="6", GIT_OPTIONAL_LOCKS="0", GIT_CONFIG_GLOBAL=os.devnull)
    for i, (key, value) in enumerate((("core.hooksPath", "/dev/null"), ("core.fsmonitor", "false"),
                                      ("maintenance.auto", "false"), ("gc.auto", "0"),
                                      ("core.quotepath", "false"), ("core.lockfilePid", "true"))):
        env[f"GIT_CONFIG_KEY_{i}"] = key
        env[f"GIT_CONFIG_VALUE_{i}"] = value
    client = Path(tmp, "act-" + fmt)
    git(tmp, "init", "-q", "-b", "local", "--object-format=" + fmt, client)
    git(client, "remote", "add", "origin", url)
    git(client, "config", "remote.origin.fetch", "+refs/heads/*:refs/remotes/default/*")
    marker = client / ".git/FETCH_HEAD"
    marker.write_bytes(b"preserve\n")
    args = [src, "-C", client, "fetch", "--quiet", "--no-tags", "--no-recurse-submodules",
            "--no-write-fetch-head", "--refmap=", "--", "origin"]
    dst = "refs/remotes/origin/main"
    spec = "refs/heads/main:" + dst
    native_env = dict(env, PATH="", GIT_EXEC_PATH="")
    subprocess.check_call([*args, "+" + spec], env=native_env, timeout=20)
    tip = git(source, "rev-parse", "main")
    assert git(client, "rev-parse", dst) == tip
    git(source, "branch", "previous", "main^")
    rewind = "refs/heads/previous:" + dst
    result = subprocess.run([*args, rewind], env=native_env, timeout=20, capture_output=True)
    assert result.returncode == 1 and git(client, "rev-parse", dst) == tip, result
    subprocess.check_call([*args[:4], "--force", *args[4:], rewind, spec + "-copy"], env=native_env, timeout=20)
    assert git(client, "rev-parse", dst) == git(source, "rev-parse", "main^")
    assert git(client, "rev-parse", dst + "-copy") == tip
    subprocess.check_call([*args, spec], env=native_env, timeout=20)
    assert git(client, "rev-parse", dst) == tip and not git(client, "for-each-ref", "refs/remotes/default")
    assert marker.read_bytes() == b"preserve\n"
    git(source, "branch", "-D", "previous")
    git(source, "tag", "act")
    subprocess.check_call([*args, "refs/tags/act:refs/tags/copy"], env=native_env, timeout=20)
    assert git(client, "rev-parse", "refs/tags/copy") == tip
    git(source, "tag", "-d", "act")
    for bad in ({"GIT_CONFIG_VALUE_0": "/tmp/evil"}, {"GIT_CONFIG_VALUE_1": "true"},
                {"GIT_CONFIG_KEY_3": "unknown.key"}, {"GIT_CONFIG_COUNT": "6x"},
                {"GIT_CONFIG_COUNT": "7", "GIT_CONFIG_KEY_6": "core.fsmonitor"},
                {"GIT_CONFIG_PARAMETERS": "'core.hooksPath'='/tmp/evil'"}):
        p = subprocess.run([*args, "+" + spec], env=dict(env, PATH=tmp, **bad), timeout=20)
        assert p.returncode == 99 and denied.read_text().endswith("git fetch\n"), (bad, p)
        denied.unlink()
    p = subprocess.run([*args[:8], "--refmap=" + spec, "--", "origin", "+" + spec], env=dict(env, PATH=tmp), timeout=20)
    assert p.returncode == 99 and denied.exists(), p
    denied.unlink()


def config_includes(client):
    dot = (client / ".git").resolve()
    global_config = client / ".gitconfig"
    nested = client / "settings"
    nested.mkdir()
    included = nested / "included"
    (nested / "entry").write_text('[include]\n path = "included"\n')
    env = dict(os.environ, HOME=str(client.resolve()), PATH="", GIT_EXEC_PATH="")
    del env["GIT_CONFIG_GLOBAL"]
    args = [src, "-C", client, "fetch", "origin"]
    with (dot / "config").open("a") as config:
        config.write(f'[includeIf "gitdir:{dot}"]\n path = act-hooks/config\n')
    global_config.write_text('[include]\n path = missing\n[credential "https://github.com"]\n helper = store\n'
                             '[init]\n defaultBranch = main\n[pull]\n rebase = true\n')
    subprocess.check_call(args, env=env, timeout=20)
    global_config.write_text("[include]\n path = ~/settings/entry\n")
    included.write_text("[user]\n name = Test\n[fetch]\n prune = true\n")
    stale = "refs/remotes/origin/obsolete"
    git(client, "update-ref", stale, "HEAD")
    subprocess.check_call(args, env=env, timeout=20)
    assert not git(client, "for-each-ref", stale)

    def delegated():
        p = subprocess.run(args, env=dict(env, PATH=tmp), timeout=20)
        assert p.returncode == 99 and denied.read_text().endswith("git fetch\n"), p
        denied.unlink()

    for setting in ('[url "file:///wrong/"]\n insteadOf = http://', '[http]\n sslVerify = false',
                    '[hook "check"]\n event = pre-push', '[core]\n hooksPath = hooks', '[include]\n path = entry'):
        included.write_text(setting + "\n")
        delegated()
    included.write_text("[http]\n sslVerify = false\n")
    global_config.write_text(f'[includeIf "gitdir:{dot}-other"]\n path = settings/included\n')
    subprocess.check_call(args, env=env, timeout=20)
    for condition in (f"gitdir:{dot}", f"gitdir/i:{str(dot).upper()}", "gitdir:~/", "gitdir:./.git"):
        global_config.write_text(f'[includeIf "{condition}"]\n path = settings/included\n')
        delegated()
    for condition in ("onbranch:main", "hasconfig:remote.*.url:*"):
        global_config.write_text(f'[includeIf "{condition}"]\n path = missing\n')
        delegated()


def remote_sync(fmt):
    client = Path(tmp, "sync-" + fmt)
    git(tmp, "clone", "-q", source, client)
    git(client, "remote", "set-url", "origin", url)
    git(client, "remote", "add", "second", url + "/second")
    dot = client / ".git"
    prefix = "refs/remotes/origin/"
    tip = git(client, "rev-parse", "HEAD")

    def sync(*args, status=0):
        p = subprocess.run([src, "-C", client, "fetch", *args], env=dict(os.environ, PATH="", GIT_EXEC_PATH=""),
                           timeout=20, capture_output=True)
        assert p.returncode == status, (fmt, args, p)

    if fmt == "sha1":
        config_includes(client)
    git(client, "update-ref", prefix + "packed", tip)
    git(client, "tag", "-am", "local", "local")
    git(client, "pack-refs", "--all")
    git(client, "update-ref", prefix + "old/loose", tip)
    git(client, "update-ref", "refs/remotes/second/stale", tip)
    sync("--prune", "origin", "main")
    sync("--prune", "origin", "missing", status=1)
    git(client, "config", "fetch.prune", "true")
    git(client, "config", "remote.origin.prune", "false")
    sync("origin")
    git(client, "config", "remote.origin.prune", "true")
    sync("--no-prune", "origin")
    lock = dot / "packed-refs.lock"
    lock.touch()
    sync("-p", "origin", status=1)
    assert lock.exists() and git(client, "rev-parse", prefix + "packed") == tip
    assert (dot / prefix / "old/loose").exists()
    lock.unlink()
    sync("--all", "--prune")
    assert not (dot / prefix / "old").exists()
    assert not git(client, "for-each-ref", prefix + "packed", "refs/remotes/second/stale")
    assert git(client, "symbolic-ref", prefix + "HEAD") == prefix + "main"
    assert git(client, "rev-parse", "second/main") == tip
    entries = (dot / "FETCH_HEAD").read_text().splitlines()
    assert len(entries) == 2 and entries[1].endswith("/second"), entries
    assert git(client, "tag") == "local"
    sync("-P", "origin")
    assert not git(client, "tag")
    git(client, "config", "remote.origin.fetch", "refs/heads/*:refs/remotes/origin/*")
    git(client, "update-ref", prefix + "stale", tip)
    git(source, "reset", "--hard", "HEAD^")
    sync("-p", "origin", status=1)
    assert git(client, "rev-parse", "origin/main") == git(client, "rev-parse", "origin/stale") == tip
    sync("-f", "origin")
    assert git(client, "rev-parse", "origin/main") == git(source, "rev-parse", "HEAD")
    assert not git(client, "for-each-ref", prefix + "stale")
    git(source, "reset", "--hard", tip)
    git(client, "remote", "set-url", "origin", "http://127.0.0.1:1/missing")
    git(client, "update-ref", "-d", "refs/remotes/second/main")
    sync("--all", status=1)
    assert git(client, "rev-parse", "second/main") == tip
    git(client, "fsck", "--full", "--strict")


def native(repo, *args, status=0):
    p = subprocess.run([src, "-C", repo, "fetch", "-q", *args], timeout=20,
                       env=dict(os.environ, PATH=tmp, GIT_EXEC_PATH=tmp))
    assert not denied.exists(), denied.read_text()
    assert p.returncode == status, (args, p.returncode)


def parity(*args):
    git(control, "-c", "protocol.version=2", "fetch", "-q", *args)
    before = packs
    native(repo, *args)
    expected = (control / ".git" / "FETCH_HEAD").read_bytes()
    assert head.read_bytes() == expected, (head.read_bytes(), expected)
    assert git(repo, "show-ref") == git(control, "show-ref")
    return packs - before


def fetch(repo):
    native(repo, "origin", "main")


def check(*repos):
    oid = git(source, "rev-parse", "main")
    for tree in repos:
        git_dir, tracked = git(tree, "rev-parse", "--absolute-git-dir", "origin/main").splitlines()
        assert tracked == oid
        data = Path(git_dir, "FETCH_HEAD").read_text()
        assert data == f"{oid}\t\tbranch 'main' of {url[:-4]}\n", data
    git(repos[0], "fsck", "--full", "--strict")


with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upload) as server, tempfile.TemporaryDirectory(dir="/tmp") as tmp:
    os.environ.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                      XDG_RUNTIME_DIR=tmp, GIT_AUTHOR_NAME="Test Author", GIT_COMMITTER_NAME="Test Author",
                      GIT_AUTHOR_EMAIL="test@example.invalid", GIT_COMMITTER_EMAIL="test@example.invalid")
    denied = Path(tmp, "denied")
    os.environ.update(GIT_TERMINAL_PROMPT="0", NO_PROXY="*", REAL_GIT=shutil.which("git"))
    shim = Path(tmp, "git")
    shim.write_text('''#!/bin/sh
if [ "${0##*/}" = git ] && [ "$1" = credential ]; then exec "$REAL_GIT" "$@"; fi
echo "$0 $1" >> "$XDG_RUNTIME_DIR/denied"
exit 99
''')
    shim.chmod(0o700)
    for name in ("git-fetch", "git-remote-http", "git-remote-https"):
        Path(tmp, name).symlink_to(shim)
    source = Path(tmp, "source")
    repo = Path(tmp, "clone")
    control = Path(tmp, "control")
    git(tmp, "init", "-q", "-b", "main", source)
    text = "".join(f"line {i}\n" for i in range(5000))
    (source / "file").write_text(text)
    git(source, "add", "file")
    git(source, "commit", "-qm", "base")
    url = f"http://127.0.0.1:{server.server_port}/source.git"
    for clone in (repo, control):
        git(tmp, "clone", "-q", source, clone)
        git(clone, "remote", "set-url", "origin", url)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    head = repo / ".git" / "FETCH_HEAD"
    head.write_text("preserve")
    native(repo, "--no-write-fetch-head", "--no-tags", "origin", "refs/heads/main")
    assert head.read_text() == "preserve"

    (source / "file").write_text(text + "advance\n")
    git(source, "commit", "-qam", "advance")
    fetch(repo)
    check(repo)
    packs_dir = repo / ".git/objects/pack"
    for suffix in ("pack", "idx"):
        received, = packs_dir.glob(f"pack-*.{suffix}")
        assert received.stat().st_mode & 0o777 == 0o600
    git(source, "reset", "--hard", "HEAD^")
    fetch(repo)
    check(repo)

    assert packs == 1
    assert git(repo, "reflog", "show", "-1", "--format=%H", "origin/main") == git(source, "rev-parse", "main")
    git(source, "commit", "--allow-empty", "-qm", "shared")
    trees = [Path(tmp, str(i)) for i in range(10)]
    for tree in trees:
        git(repo, "worktree", "add", "-q", "--detach", tree)
    before = head.read_bytes()
    requests = 0
    gate.clear()
    with concurrent.futures.ThreadPoolExecutor(10) as pool:
        futures = [pool.submit(fetch, tree) for tree in trees]
        threading.Timer(1, gate.set).start()
        for future in futures:
            future.result()
    assert requests == 1 and packs == 2, (requests, packs)
    check(*trees)
    assert head.read_bytes() == before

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
    native(trees[0], "origin", "topic")
    topic_head = Path(git(trees[0], "rev-parse", "--absolute-git-dir"), "FETCH_HEAD")
    assert "\t\tbranch 'topic' of " in topic_head.read_text()
    check(trees[1])
    assert head.read_bytes() == published
    git(source, "commit", "--allow-empty", "-qm", "default")
    parity("origin")

    git(source, "commit", "--allow-empty", "-qm", "rollback")
    pack_dir = repo / ".git" / "objects" / "pack"
    files = set(pack_dir.iterdir())
    refs = git(repo, "show-ref")
    for fault in ("truncate", "corrupt"):
        count = packs
        native(repo, "origin", "main", status=1)
        assert packs == count + 1 and set(pack_dir.iterdir()) == files
        assert git(repo, "show-ref") == refs and not head.read_bytes()
    fault = None

    base = url.removesuffix("/source.git")
    other = base.replace("127.0.0.1", "localhost")
    info = "/info/refs?service=git-upload-pack"
    redirects = {"/old": (301, "/moved"), "/moved": (302, base + "/next"),
                 "/next": (307, "/final"), "/final": (308, other + "/source.git"),
                 "/loop": (302, "/loop"), "/private/moved": (307, other + "/public")}
    traffic.clear()
    native(repo, base + "/old", "main")
    assert [path for _, path, _ in traffic] == [p + info for p in ("/old", "/moved", "/next", "/final", "/source.git")] + [
        "/source.git/git-upload-pack"] * 2, traffic
    traffic.clear()
    native(repo, base + "/loop", "main", status=1)
    assert 1 < len(traffic) <= 21

    log = Path(tmp, "credentials")
    helper = Path(tmp, "helper")
    helper.write_text('''#!/bin/sh
while IFS= read -r field; do
    case "$field" in host=*) host=$field;; esac
done
echo "$1 $host" >> "$XDG_RUNTIME_DIR/credentials"
if [ "$1" = get ]; then echo username=test; echo password="$TEST_PASSWORD"; fi
''')
    helper.chmod(0o700)
    git(repo, "config", "credential.helper", helper)
    host = "host=" + base.removeprefix("http://")
    for name, password, status, action in (("good", "ok", 0, "store"), ("bad", "no", 1, "erase")):
        log.write_text("")
        os.environ["TEST_PASSWORD"] = password
        native(repo, base + "/private/" + name, "main", status=status)
        assert log.read_text().splitlines() == ["get " + host, action + " " + host], log.read_text()
    traffic.clear()
    log.write_text("")
    os.environ["TEST_PASSWORD"] = "ok"
    native(repo, base + "/private/moved", "main")
    assert [auth for _, _, auth in traffic[:2]] == [False, True]
    assert len(traffic) >= 4 and all(h == other.removeprefix("http://") and not auth for h, _, auth in traffic[2:]), traffic
    assert log.read_text().splitlines() == ["get " + host]
    git(repo, "config", "--unset", "credential.helper")

    git(source, "reset", "--hard", "HEAD~2")
    git(source, "commit", "--allow-empty", "-qm", "rewritten")
    other_commit = git(source, "commit-tree", "HEAD^{tree}", "-m", "unrelated")
    git(source, "tag", "other", other_commit)
    git(source, "tag", "light")
    git(source, "tag", "-am", "release", "release")
    git(source, "tag", "-am", "backfill", "backfill", "HEAD^")
    git(source, "commit", "--allow-empty", "-qm", "tip")
    received = parity("origin")
    assert received == 1
    git(source, "tag", "-am", "late", "late", "HEAD^")
    parity("origin", "main")
    parity("origin")
    parity("--tags", "origin")
    git(source, "branch", "stale")
    parity("origin", "topic", "main", "stale", "refs/heads/stale")
    for clone in (repo, control):
        git(clone, "pack-refs", "--all")
    git(source, "commit", "--allow-empty", "-qm", "loose")
    git(source, "branch", "-f", "stale")
    parity("origin", "stale")
    git(source, "branch", "-D", "topic", "stale")
    for clone in (repo, control):
        git(clone, "update-ref", "refs/remotes/custom/stale", "HEAD")
    parity("-p", "origin", "refs/heads/*:refs/remotes/custom/*")
    assert git(repo, "rev-parse", "origin/stale") and not git(repo, "for-each-ref", "refs/remotes/custom/stale")
    parity("--prune", "origin")

    git(source, "tag", "main")
    parity("origin", "main")
    git(repo, "fsck", "--full", "--strict")

    source = Path(tmp, "sha256")
    repo = Path(tmp, "clone256")
    git(tmp, "init", "-q", "-b", "main", "--object-format=sha256", source)
    git(source, "commit", "--allow-empty", "-qm", "base")
    git(tmp, "clone", "-q", source, repo)
    git(repo, "remote", "set-url", "origin", url)
    git(source, "commit", "--allow-empty", "-qm", "advance")
    native(repo)
    check(repo)
    for fmt in ("sha1", "sha256"):
        source = Path(tmp, "history-" + fmt)
        git(tmp, "init", "-q", "-b", "main", "--object-format=" + fmt, source)
        for n in range(4):
            (source / "file").write_text(str(n))
            git(source, "add", "file")
            git(source, "commit", "-qm", str(n))
        act_fetch(fmt)
        remote_sync(fmt)
        repo = Path(tmp, "shallow-" + fmt)
        control = Path(tmp, "reference-" + fmt)
        for tree in (repo, control):
            git(tmp, "clone", "-q", "--depth=1", url, tree)
        boundary = repo / ".git/shallow"
        original = boundary.read_bytes()
        fault = "truncate"
        native(repo, "--depth=2", status=1)
        fault = None
        assert boundary.read_bytes() == original and not boundary.with_suffix(".lock").exists()
        for flags in (("--depth=2",), (), ("--depth", "1"), ("--unshallow",)):
            if not flags:
                git(source, "commit", "--allow-empty", "-qm", "advance")
                lock = repo / ".git/refs/remotes/origin/main.lock"
                lock.touch()
                before = boundary.read_bytes()
                native(repo, "--depth=1", status=1)
                assert boundary.read_bytes() == before and lock.exists()
                lock.unlink()
            git(control, "fetch", "-q", *flags)
            subprocess.check_call([src, "-C", repo, "fetch", "-q", *flags], timeout=20,
                                  env=dict(os.environ, PATH="", GIT_EXEC_PATH=""))
            expected = control / ".git/shallow"
            assert boundary.exists() == expected.exists()
            if expected.exists():
                assert boundary.read_bytes() == expected.read_bytes()
            assert git(repo, "show-ref", "--head") == git(control, "show-ref", "--head")
            assert git(repo, "rev-list", "--all") == git(control, "rev-list", "--all")
            git(repo, "fsck", "--full", "--strict")
    server.shutdown()
