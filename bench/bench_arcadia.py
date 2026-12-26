#!/usr/bin/env python3
import argparse
import hashlib
import http.server
import json
import os
import platform
import random
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from itertools import islice
from pathlib import Path


GIT = "/usr/bin/git"
SWARM = 10
PRUNE = "fetch --prune HTTP"
DELETE = "push --delete HTTP"
DELTA = "push HTTP thin-delta"


def run(cwd, *args, data=None):
    status = args[0] != GIT and args[1] == "status"
    env = None
    if args[0] != GIT:
        env = dict(os.environ, GIT_TRACE="1") if status else dict(os.environ, PATH="")
    result = subprocess.run(args, cwd=cwd, input=data, check=True, capture_output=True, timeout=900, env=env)
    if status:
        require(b"built-in: git status" not in result.stderr, "delegated status to Git")
    return result.stdout


def git(cwd, *args):
    return run(cwd, GIT, *args)


def rev(cwd, ref="HEAD"):
    return git(cwd, "rev-parse", "--verify", "--end-of-options", ref).strip().decode()


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def timed(jobs, data=None):
    gate = threading.Barrier(len(jobs))

    def worker(job):
        gate.wait()
        start = time.perf_counter_ns()
        output = run(*job, data=data)
        return start, time.perf_counter_ns(), output

    if len(jobs) == 1:
        results = [worker(jobs[0])]
    else:
        with ThreadPoolExecutor(len(jobs)) as pool:
            try:
                results = list(pool.map(worker, jobs))
            finally:
                gate.abort()
    starts, ends, outputs = zip(*results)
    return (max(ends) - min(starts)) / 1e6, outputs


def refs(repo):
    return git(repo, "for-each-ref", "--format=%(refname) %(objectname) %(symref)")


def fsck(repo):
    git(repo, "fsck", "--full", "--strict", "--no-dangling")


def checked_tree(repo, head):
    require(rev(repo) == head and not git(repo, "status", "--porcelain"), "incorrect checkout")
    fsck(repo)
    index = git(repo, "ls-files", "-sz")
    digest = hashlib.sha256()
    for entry in index.split(b"\0")[:-1]:
        path = repo / os.fsdecode(entry.split(b"\t", 1)[1])
        data = os.fsencode(os.readlink(path)) if path.is_symlink() else path.read_bytes()
        digest.update(hashlib.sha256(data).digest())
    return refs(repo), index, digest.digest()


class Suite:
    def __init__(self, args):
        self.src = str(args.src.resolve(strict=True))
        self.sync = str(args.src.with_name("src-sync").resolve(strict=True))
        self.net = str(args.src.with_name("src-net").resolve(strict=True))
        self.trials = args.trials
        self.warmup = args.warmup
        self.only = args.only
        self.rng = random.Random(args.seed)
        self.rows = {}

    def selected(self, *names):
        return any(self.only.search(name) for name in names)

    def compare(self, name, sample, binary):
        if not self.selected(name):
            return
        pairs = []
        order = [GIT, binary]
        for i in range(-self.warmup, self.trials):
            self.rng.shuffle(order)
            outputs = {}
            pair = {}
            for tool in order:
                try:
                    ms, outputs[tool] = sample(tool)
                except subprocess.CalledProcessError as error:
                    detail = (error.stderr or b"").decode(errors="replace").strip()
                    raise RuntimeError(f"{name}: {detail or error}") from error
                pair["git" if tool == GIT else "src"] = ms
            require(outputs[GIT] == outputs[binary], f"{name}: output mismatch")
            if i >= 0:
                pairs.append(pair)
        g, s = (statistics.median(p[k] for p in pairs) for k in ("git", "src"))
        print(f"{name}: {g:.6f} / {s:.6f} ms", file=sys.stderr, flush=True)
        self.rows[name] = dict(git_ms=g, src_ms=s, speedup=g / s, parity=True, pairs_ms=pairs)

    def read(self, repo, *args, binary=None, data=None, name=None):
        name = name or " ".join(args)
        if not self.selected(name):
            return
        before = refs(repo)
        self.compare(name, lambda tool: timed([(repo, tool, *args)], data), binary or self.sync)
        require(refs(repo) == before, "read changed refs")
        git(repo, "fsck", "--connectivity-only", "--no-dangling")


def history(suite, source, head, upstream):
    for count in (20, 100):
        suite.read(source, "log", "-n", str(count), "--oneline", head, "--")
    suite.read(source, "rev-list", "--count", head, "--")
    suite.read(source, "rev-list", "--left-right", "--count", upstream + "..." + head, "--")
    suite.read(source, "merge-base", head, upstream)
    suite.read(source, "merge-base", "--is-ancestor", upstream, head)
    review = ("log", "-n", "50", "-z", "--format=%H%x00%s%x00%an%x00%at")

    def sample(tool):
        if tool != GIT:
            return timed([(source, tool, *review, "--upstream=" + upstream, head, "--")])
        start = time.perf_counter_ns()
        fields = git(source, *review, head, "--").split(b"\0")[:-1]
        pushed = set(git(source, "rev-list", upstream, "--").splitlines())
        records = []
        for i in range(0, len(fields), 4):
            records.extend(fields[i:i + 4])
            records.append(b"1" if fields[i] in pushed else b"0")
        output = b"\0".join([*records, b""])
        return (time.perf_counter_ns() - start) / 1e6, (output,)

    if not suite.selected("log -n 50 --upstream"):
        return
    before = refs(source)
    suite.compare("log -n 50 --upstream", sample, suite.sync)
    require(refs(source) == before, "log changed refs")
    fsck(source)


def tracked(tree):
    for entry in git(tree, "ls-files", "-sz").split(b"\0"):
        if entry.startswith((b"100644 ", b"100755 ")):
            path = tree / os.fsdecode(entry.split(b"\t", 1)[1])
            if path.name not in (".gitattributes", ".gitmodules") and not path.is_symlink():
                yield path


def change(path):
    with path.open("ab") as stream:
        stream.write(b"\nbenchmark change\n")


def commit(repo, message, offset=0):
    date = f"@{1700000000 + offset} +0000"
    subprocess.run([GIT, "-c", "maintenance.auto=false", "commit", "-qam", message], cwd=repo, check=True,
                   env=dict(os.environ, GIT_AUTHOR_DATE=date, GIT_COMMITTER_DATE=date))


def pinned(root, source, head, branch, *options):
    repo = root / branch
    fmt = git(source, "rev-parse", "--show-object-format").decode().strip()
    git(root, "init", "-q", "--template=", f"--object-format={fmt}", repo)
    git(repo, "fetch", "-q", "--no-tags", *options, source, head)
    git(repo, "switch", "-qc", branch, head)
    return repo


def checkout(suite, root, source, head):
    statuses = {count: (f"status --short ({state}, cold)", f"status --short ({state}, warm)")
                for count, state in ((0, "clean"), (3, "3 modified"))}
    diffs = ("diff", "diff --stat", "diff --cached")
    remaining = ("switch (20 files)", *statuses[0], *statuses[3], *diffs)
    if not suite.selected("worktree add", *remaining):
        return
    repo = pinned(root, source, head, "base", "--depth=1")
    path = root / "checkout"

    def add(tool):
        cmd = ("worktree", "add") if tool == GIT else ("add", "--no-include", "--require-cow")
        elapsed, output = timed([(repo, tool, *cmd, "-q", "--detach", path, "HEAD")])
        tree = checked_tree(path, head)
        require(not git(path, "branch", "--show-current").strip(), "checkout is not detached")
        git(repo, "worktree", "remove", path)
        return elapsed, (output, tree)

    suite.compare("worktree add", add, suite.src)
    if not suite.selected(*remaining):
        return
    files = [p.relative_to(repo) for p in islice(tracked(repo), 20)]
    require(len(files) == 20, "need 20 tracked regular files")
    git(repo, "switch", "-qc", "changes")
    for f in files:
        change(repo / f)
    commit(repo, "changes")
    target = rev(repo)
    git(repo, "switch", "-q", "base")

    def switch(tool):
        elapsed, output = timed([(repo, tool, "switch", "-q", "changes")])
        tree = checked_tree(repo, target)
        require(git(repo, "branch", "--show-current").strip() == b"changes", "incorrect branch")
        git(repo, "switch", "-q", "base")
        return elapsed, (output, tree)

    suite.compare("switch (20 files)", switch, suite.sync)
    status = ("status", "--short")
    cold = 0

    def first(tool):
        nonlocal repo, cold
        cold += 1
        repo = repo.rename(root / f"cold-{cold}")
        return timed([(repo, tool, *status)])

    for count, (first_name, warm_name) in statuses.items():
        for f in files[:count]:
            change(repo / f)
        if not suite.selected(first_name, warm_name):
            continue
        before = refs(repo)
        expected = git(repo, *status)
        require(len(expected.splitlines()) == count, "wrong number of changes")
        suite.compare(first_name, first, suite.sync)
        require(refs(repo) == before and rev(repo) == head, "cold status changed refs")
        fsck(repo)
        if not suite.selected(warm_name):
            continue
        repo = repo.rename(root / f"warm-{count}")
        require(git(repo, *status) == run(repo, suite.sync, *status) == expected, "incorrect warm status")
        suite.compare(warm_name, lambda tool: timed([(repo, tool, *status)]), suite.sync)
        require(refs(repo) == before and rev(repo) == head and git(repo, *status) == expected,
                "warm status changed checkout")
        fsck(repo)
    suite.read(repo, "diff")
    suite.read(repo, "diff", "--stat")
    if not suite.selected("diff --cached"):
        return
    git(repo, "add", "--", *files[:3])
    require(git(repo, "diff", "--cached"), "missing staged changes")
    suite.read(repo, "diff", "--cached")
    fsck(repo)


class SmartHTTP(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, post):
        receive = self.path.endswith("git-receive-pack")
        service = "receive-pack" if receive else "upload-pack"
        repo = self.server.receiver if receive else self.server.remote
        data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        command = [GIT, service, "--stateless-rpc"]
        if not post:
            command.append("--advertise-refs")
        protocol = self.headers.get("Git-Protocol", "")
        body = subprocess.check_output([*command, repo], input=data, stderr=subprocess.PIPE,
                                       env=dict(os.environ, GIT_PROTOCOL=protocol))
        if not post and (receive or not protocol):
            header = f"# service=git-{service}\n".encode()
            body = b"%04x" % (len(header) + 4) + header + b"0000" + body
        kind = "result" if post else "advertisement"
        self.send_response(200)
        self.send_header("Content-Type", f"application/x-git-{service}-{kind}")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply(False)

    def do_POST(self):
        self.reply(True)

    def log_message(self, *args):
        pass


def seed_remote(root, repo):
    git(root, "init", "-qb", "main", "--template=", repo)
    for i in range(3000):
        (repo / f"item-{i}").write_text(f"item {i}\n")
    git(repo, "add", ".")
    for i in range(11):
        (repo / "file").write_text(f"{i}\n")
        git(repo, "add", "file")
        commit(repo, str(i), i)
    git(repo, "gc", "--quiet")


@contextmanager
def local_remote(repo, receiver):
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), SmartHTTP) as server:
        server.remote = repo
        server.receiver = receiver
        thread = threading.Thread(target=server.serve_forever, args=(0.05,))
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}/repo.git"
        finally:
            server.shutdown()
            thread.join()


def ten_behind(repo, tip):
    for distance in range(1, 11):
        base = rev(repo, f"{tip}~{distance}")
        count = int(git(repo, "rev-list", "--count", f"{base}..{tip}"))
        if count == 10:
            return base
        if count > 10:
            break
    raise RuntimeError("no first-parent base exactly ten commits behind main")


def fetch_cases(label):
    cases = [("no-op", 1), ("+10", 1)]
    if label == "HTTP":
        cases.append(("swarm", SWARM))
    return {f"fetch {label} {case} x{count}": (case, count) for case, count in cases}


def downloads(suite, root, url, label):
    remote = root / label
    git(root, "init", "-qb", "main", "--template=", remote)
    git(remote, "fetch", "-q", "--no-tags", url, "main")
    tip = rev(remote, "FETCH_HEAD")
    base = ten_behind(remote, tip)
    for name, (case, count) in fetch_cases(label).items():
        if not suite.selected(name):
            continue
        start = base if case == "+10" else tip
        seed = root / f"{label}-{case}"
        git(root, "init", "-qb", "main", "--template=", seed)
        git(seed, "remote", "add", "origin", url)
        git(seed, "fetch", "-q", "--no-tags", remote, start)
        git(seed, "update-ref", "refs/remotes/origin/main", start)
        (seed / ".git/FETCH_HEAD").unlink()
        if start != tip:
            require(subprocess.run([GIT, "cat-file", "-e", tip], cwd=seed).returncode != 0,
                    "incremental client already has the tip")

        warm = label != "HTTP"

        def sample(tool):
            repo = root / "warm-client" if warm else Path(tempfile.mkdtemp(dir=root))
            shutil.copytree(seed, repo, dirs_exist_ok=True)
            paths = [repo]
            for i in range(1, count):
                path = root / f"worker-{i}"
                git(repo, "worktree", "add", "-q", "--no-checkout", "--detach", path, start)
                paths.append(path)
            cmd = (tool, "fetch", "-q", "--no-tags", "origin", "main")
            elapsed, output = timed([(p, *cmd) for p in paths])
            require(rev(repo, "refs/remotes/origin/main") == tip, "wrong remote tip")
            for path in paths:
                require(rev(path, "FETCH_HEAD") == tip, "wrong FETCH_HEAD")
            fsck(repo)
            for path in paths[1:]:
                git(repo, "worktree", "remove", "--force", path)
            result = output, refs(repo)
            shutil.rmtree(repo)
            return elapsed, result

        if warm:
            require(sample(GIT)[1] == sample(suite.net)[1], "warm fetch mismatch")
        suite.compare(name, sample, suite.net)

    compare_clone(suite, root, url, tip, f"clone {label}")
    objects = len(git(remote, "rev-list", "--objects", tip).splitlines())
    return dict(tip=tip, base=base, objects=objects)


def pushes(suite, root, repo, receiver, url):
    tip = rev(repo)
    for count in (1, 10):
        if not suite.selected(f"push local +{count}", f"push HTTP +{count}"):
            continue
        seed = root / f"push-{count}"
        git(root, "init", "-qb", "main", "--bare", "--template=", seed)
        base = rev(repo, f"{tip}~{count}")
        git(seed, "fetch", "-q", "--no-tags", repo, f"{base}:refs/heads/main")
        for label, destination in (("local", receiver), ("HTTP", url)):
            def sample(tool):
                shutil.copytree(seed, receiver)
                elapsed, output = timed([(repo, tool, "push", "-q", destination, "main")])
                require(rev(receiver) == tip, "incorrect push tip")
                fsck(receiver)
                result = output, refs(receiver), refs(repo)
                shutil.rmtree(receiver)
                return elapsed, result

            suite.compare(f"push {label} +{count}", sample, suite.net)


def wave_reads(suite, repo, upstream, head):
    suite.read(repo, "rev-parse", "--verify", "HEAD")
    suite.read(repo, "rev-parse", "--short", "HEAD")
    suite.read(repo, "symbolic-ref", "--short", "HEAD")
    suite.read(repo, "show-ref", "--verify", "--quiet", "refs/heads/main")
    suite.read(repo, "check-ref-format", "refs/heads/lane/example")
    suite.read(repo, "cat-file", "-p", "HEAD", binary=suite.src)
    batch = "cat-file --batch-check (50 commits)"
    if suite.selected(batch):
        data = git(repo, "rev-list", "-n", "50", "HEAD")
        require(len(data.splitlines()) == 50, "cat-file --batch-check needs 50 commits")
        suite.read(repo, "cat-file", "--batch-check", binary=suite.src, data=data, name=batch)
    path = next(tracked(repo))
    suite.read(repo, "show", f"HEAD:{path.relative_to(repo)}", binary=suite.src)
    suite.read(repo, "branch", "--show-current", binary=suite.src)
    suite.read(repo, "branch", binary=suite.src)
    suite.read(repo, "tag", binary=suite.src)
    suite.read(repo, "ls-tree", "-r", "--name-only", "HEAD", binary=suite.src)
    suite.read(repo, "diff", "--quiet", "HEAD")
    if suite.selected("diff --name-status -z HEAD"):
        change(path)
        suite.read(repo, "diff", "--name-status", "-z", "HEAD")
        git(repo, "restore", "--", path)
    suite.read(repo, "diff", "--stat", f"{upstream}..{head}")


def wave_switches(suite, repo, head):
    def sample(tool, create):
        if not create:
            git(repo, "switch", "-qc", "topic")
        args = ("-c", "topic") if create else ("-",)
        elapsed, output = timed([(repo, tool, "switch", "-q", *args)])
        branch = git(repo, "symbolic-ref", "--short", "HEAD")
        require(branch == (b"topic\n" if create else b"main\n"), "incorrect switch target")
        tree = checked_tree(repo, head)
        if create:
            git(repo, "switch", "-q", "-")
        git(repo, "branch", "-d", "topic")
        return elapsed, (output, branch, tree)

    suite.compare("switch -c topic", lambda tool: sample(tool, True), suite.sync)
    suite.compare("switch -", lambda tool: sample(tool, False), suite.sync)


def compare_clone(suite, root, origin, head, name, shallow=False):
    def sample(tool):
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            dest = Path(tmp) / "clone"
            options = ("--depth=1",) if shallow else ()
            elapsed, output = timed([(root, tool, "clone", "-q", *options, origin, dest)])
            marker = dest / ".git/shallow"
            boundary = marker.read_bytes() if marker.exists() else b""
            require(boundary == (f"{head}\n".encode() if shallow else b""), "incorrect clone depth")
            return elapsed, (output, checked_tree(dest, head), git(dest, "symbolic-ref", "HEAD"), boundary)

    suite.compare(name, sample, suite.net)


def wave_prune(suite, root, repo, head, url):
    def sample(tool):
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            client = Path(tmp) / "client"
            git(root, "clone", "-q", "--no-checkout", repo, client)
            git(client, "remote", "set-url", "origin", url)
            git(client, "update-ref", "refs/remotes/origin/stale", head)
            elapsed, output = timed([(client, tool, "fetch", "-q", "--prune", "origin")])
            require(not git(client, "for-each-ref", "refs/remotes/origin/stale"), "stale branch not pruned")
            require(rev(client, "FETCH_HEAD") == head, "wrong FETCH_HEAD")
            fsck(client)
            return elapsed, (output, refs(client), (client / ".git/FETCH_HEAD").read_bytes())

    suite.compare(PRUNE, sample, suite.net)


def wave_pushes(suite, root, repo, receiver, url):
    def sample(tool, seed, tip, *args):
        git(root, "clone", "-q", "--bare", seed, receiver)
        if args[0] == "--delete":
            git(receiver, "branch", "stale")
        elapsed, output = timed([(repo, tool, "push", "-q", *args)])
        require(rev(receiver) == tip, "incorrect push tip")
        require(not git(receiver, "for-each-ref", "refs/heads/stale"), "remote branch not deleted")
        fsck(receiver)
        result = output, refs(receiver), refs(repo)
        shutil.rmtree(receiver)
        return elapsed, result

    if suite.selected(DELETE):
        tip = rev(repo)
        suite.compare(DELETE, lambda tool: sample(tool, repo, tip, "--delete", url, "stale"), suite.net)
    if suite.selected(DELTA):
        blob = repo / "bench-blob"
        with blob.open("xb") as stream:
            stream.write(random.Random(0).randbytes(512 * 1024))
        git(repo, "add", "-f", "--", blob)
        commit(repo, "base blob")
        seed = root / "push-seed"
        git(root, "clone", "-q", "--bare", repo, seed)
        change(blob)
        commit(repo, "edit blob", 1)
        tip = rev(repo)
        suite.compare(DELTA, lambda tool: sample(tool, seed, tip, url, "main"), suite.net)


def wave_c(suite, root, source, head, upstream):
    repo = pinned(root, source, head, "main")
    git(repo, "branch", "review", upstream)
    git(repo, "tag", "base", upstream)
    wave_reads(suite, repo, upstream, head)
    wave_switches(suite, repo, head)
    compare_clone(suite, root, repo, head, "clone local CoW (non-bare)")
    bare = "clone local CoW (bare)"
    if suite.selected(bare):
        origin = root / "bare.git"
        git(root, "clone", "-q", "--bare", repo, origin)
        compare_clone(suite, root, origin, head, bare)
    shallow = "clone --depth=1 HTTP"
    if suite.selected(shallow, PRUNE, DELTA, DELETE):
        receiver = root / "wave-receiver"
        with local_remote(repo, receiver) as url:
            compare_clone(suite, root, url, head, shallow, shallow=True)
            wave_prune(suite, root, repo, head, url)
            wave_pushes(suite, root, repo, receiver, url)


def benchmark(args, source, root):
    suite = Suite(args)
    head = rev(source, args.rev)
    upstream = rev(source, head + "~10")
    report = dict(head=head, upstream=upstream, trials=args.trials, seed=args.seed,
                  platform=platform.platform(), results=suite.rows,
                  versions=[run(root, tool, "--version").decode().strip() for tool in (GIT, suite.src)])
    report["files"] = git(source, "ls-tree", "-rz", head).count(b"\0")
    report["source"] = rev(Path(suite.src).parent)
    with tempfile.TemporaryDirectory(dir="/tmp") as runtime:
        os.environ["XDG_RUNTIME_DIR"] = runtime
        if args.suite != "wave-c":
            remote, receiver = root / "remote", root / "receiver"
            push_names = [f"push {label} +{count}" for label in ("local", "HTTP") for count in (1, 10)]
            http = suite.selected(*fetch_cases("HTTP"), "clone HTTP")
            if http or suite.selected(*push_names):
                seed_remote(root, remote)
                with local_remote(remote, receiver) as url:
                    if http:
                        report["http"] = downloads(suite, root, url, "HTTP")
                    pushes(suite, root, remote, receiver, url)
            if args.live_github and suite.selected(*fetch_cases("GitHub HTTPS"), "clone GitHub HTTPS"):
                report["github"] = downloads(suite, root, "https://github.com/arcadia-eng/source", "GitHub HTTPS")
            history(suite, source, head, upstream)
            checkout(suite, root, source, head)
        if args.suite != "core":
            wave_c(suite, root, source, head, upstream)
    require(suite.rows, "no operations matched --only in the selected suite")
    return report


def markdown(report):
    print(f"HEAD {report['head']}, {report['trials']} pairs, seed {report['seed']}, {report['platform']}")
    print(", ".join(report["versions"]))
    print("Source", report["source"], "files", report["files"])
    if "http" in report:
        print("HTTP", report["http"])
    if "github" in report:
        print("GitHub", report["github"])
    print("\n| Operation | Git ms | Source ms | Git/Source | stdout bytes |")
    print("|---|---:|---:|---:|---|")
    for name, row in report["results"].items():
        name = name.replace(report["head"], "HEAD").replace(report["upstream"], "HEAD~10")
        print(f"| {name} | {row['git_ms']:.3f} | {row['src_ms']:.3f} | {row['speedup']:.3f}x | equal |")


def main():
    parser = argparse.ArgumentParser(description="Compare Arcadia Source and stock Git on a copy of HEAD.")
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--src", type=Path, default=Path(__file__).resolve().parents[1] / "bin" / "src")
    parser.add_argument("--suite", choices=("all", "core", "wave-c"), default="all")
    parser.add_argument("--only", default="", help="run operations whose names match this regular expression")
    parser.add_argument("--trials", "--runs", type=int, default=10)
    parser.add_argument("--warmup", type=int, default=0)
    parser.add_argument("--rev", default="HEAD")
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--scratch", type=Path, default=Path(tempfile.gettempdir()))
    parser.add_argument("--live-github", action="store_true", help="also fetch and clone public Source over HTTPS")
    parser.add_argument("--json", action="store_true", help="print JSON instead of Markdown")
    args = parser.parse_args()
    if args.trials < 1 or args.warmup < 0:
        parser.error("need at least one pair and a nonnegative warmup count")
    try:
        args.only = re.compile(args.only)
    except re.error as error:
        parser.error(f"invalid --only pattern: {error}")
    for key in list(os.environ):
        if key.startswith(("GIT_", "SOURCE_")):
            del os.environ[key]
    os.environ.update(PATH="/usr/bin:/bin", GIT_NO_LAZY_FETCH="1",
                      GIT_TERMINAL_PROMPT="0", GIT_CONFIG_NOSYSTEM="1",
                      GIT_AUTHOR_NAME="bench", GIT_AUTHOR_EMAIL="bench@localhost",
                      GIT_COMMITTER_NAME="bench", GIT_COMMITTER_EMAIL="bench@localhost")
    source = Path(os.fsdecode(git(args.repo, "rev-parse", "--show-toplevel").rstrip(b"\n")))
    scratch = args.scratch.resolve(strict=True)
    require(source != scratch and source not in scratch.parents, "scratch must be outside the input repository")
    require(shutil.disk_usage(scratch).free >= 4 * 1024**3, "need 4 GiB free on the scratch volume")
    with tempfile.TemporaryDirectory(prefix="src-", dir=scratch) as tmp:
        os.environ.update(HOME=tmp, XDG_CONFIG_HOME=tmp, TMPDIR=tmp)
        report = benchmark(args, source, Path(tmp))
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        markdown(report)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except subprocess.CalledProcessError as error:
        sys.exit((error.stderr or b"").decode(errors="replace").strip() or str(error))
    except (OSError, RuntimeError) as error:
        sys.exit(str(error))
