#!/usr/bin/env python3
import argparse
import http.server
import json
import os
import platform
import random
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


def run(cwd, *args):
    trace = args[0] != GIT and args[1] not in ("add", "--version")
    env = dict(os.environ, GIT_TRACE="1") if trace else None
    result = subprocess.run(args, cwd=cwd, check=True, capture_output=True, timeout=180, env=env)
    if trace:
        require(b"built-in: git " + args[1].encode() not in result.stderr, f"delegated {args[1]} to Git")
    return result.stdout


def git(cwd, *args):
    return run(cwd, GIT, *args)


def rev(cwd, ref="HEAD"):
    return git(cwd, "rev-parse", "--verify", "--end-of-options", ref).strip().decode()


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def timed(jobs):
    gate = threading.Barrier(len(jobs))

    def worker(job):
        gate.wait()
        start = time.perf_counter_ns()
        output = run(*job)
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


class Suite:
    def __init__(self, args):
        self.src = str(args.src.resolve(strict=True))
        self.trials = args.trials
        self.rng = random.Random(args.seed)
        self.rows = {}

    def compare(self, name, sample):
        pairs = []
        order = [GIT, self.src]
        for _ in range(self.trials):
            self.rng.shuffle(order)
            outputs = {}
            pair = {}
            for tool in order:
                ms, outputs[tool] = sample(tool)
                pair["git" if tool == GIT else "src"] = ms
            require(outputs[GIT] == outputs[self.src], f"{name}: output mismatch")
            pairs.append(pair)
        g, s = (statistics.median(p[k] for p in pairs) for k in ("git", "src"))
        self.rows[name] = dict(git_ms=g, src_ms=s, speedup=g / s, parity=True, pairs_ms=pairs)

    def read(self, repo, *args):
        self.compare(" ".join(args), lambda tool: timed([(repo, tool, *args)]))


def history(suite, source, head, upstream):
    for count in (20, 100):
        suite.read(source, "log", "-n", str(count), "--oneline", head, "--")
    suite.read(source, "rev-list", "--count", head, "--")
    suite.read(source, "merge-base", head, upstream)
    review = ("log", "-n", "100", "-z", "--format=%H%x00%s%x00%an%x00%at")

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

    suite.compare("log -n 100 --upstream", sample)


def tracked(tree):
    for entry in git(tree, "ls-files", "-sz").split(b"\0"):
        if entry.startswith((b"100644 ", b"100755 ")):
            path = tree / os.fsdecode(entry.split(b"\t", 1)[1])
            if path.name not in (".gitattributes", ".gitmodules") and not path.is_symlink():
                yield path


def change(path):
    with path.open("ab") as stream:
        stream.write(b"\nbenchmark change\n")


def checkout(suite, root, source, head):
    repo = root / "repo"
    fmt = git(source, "rev-parse", "--show-object-format").decode().strip()
    git(root, "init", "-q", "--template=", f"--object-format={fmt}", repo)
    git(repo, "fetch", "-q", "--no-tags", "--depth=1", source, head)
    git(repo, "switch", "-qc", "base", head)
    path = root / "checkout"

    def add(tool):
        cmd = ("worktree", "add") if tool == GIT else ("add", "--no-include", "--require-cow")
        result = timed([(repo, tool, *cmd, "-q", "--detach", path, "HEAD")])
        require(rev(path) == head and not git(path, "status", "--porcelain"), "incorrect checkout")
        git(repo, "worktree", "remove", path)
        return result

    suite.compare("worktree add", add)
    files = list(islice(tracked(repo), 20))
    require(len(files) == 20, "need 20 tracked regular files")
    git(repo, "switch", "-qc", "changes")
    for f in files:
        change(f)
    git(repo, "commit", "-qam", "changes")
    target = rev(repo)
    git(repo, "switch", "-q", "base")

    def switch(tool):
        result = timed([(repo, tool, "switch", "-q", "changes")])
        require(rev(repo) == target and git(repo, "branch", "--show-current").strip() == b"changes"
                and not git(repo, "status", "--porcelain"), "incorrect branch switch")
        git(repo, "switch", "-q", "base")
        return result

    suite.compare("switch (20 files)", switch)
    for f in files[:3]:
        change(f)
    require(git(repo, "diff"), "missing tracked changes")
    status = ("status", "--short")
    cold = 0

    def first(tool):
        nonlocal repo, cold
        cold += 1
        repo = repo.rename(root / f"cold-{cold}")
        return timed([(repo, tool, *status)])

    suite.compare("status --short (cold)", first)
    require(git(repo, *status) == run(repo, suite.src, *status), "incorrect status")
    suite.compare("status --short (warm)", lambda tool: timed([(repo, tool, *status)]))
    suite.read(repo, "diff")
    git(repo, "fsck", "--full", "--strict")


class Upload(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, flag, kind):
        data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        body = subprocess.check_output([GIT, "upload-pack", flag, self.server.repo], input=data,
                                       env=dict(os.environ, GIT_PROTOCOL=self.headers.get("Git-Protocol", "")))
        self.send_response(200)
        self.send_header("Content-Type", "application/x-git-upload-pack-" + kind)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply("--advertise-refs", "advertisement")

    def do_POST(self):
        self.reply("--stateless-rpc", "result")

    def log_message(self, *args):
        pass


@contextmanager
def local_remote(root):
    repo = root / "remote"
    git(root, "init", "-qb", "main", "--template=", repo)
    for i in range(11):
        (repo / "file").write_text(f"{i}\n")
        git(repo, "add", "file")
        date = f"@{1700000000 + i} +0000"
        subprocess.run([GIT, "commit", "-qm", str(i)], cwd=repo, check=True,
                       env=dict(os.environ, GIT_AUTHOR_DATE=date, GIT_COMMITTER_DATE=date))
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upload) as server:
        server.repo = repo
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}/repo.git"
        finally:
            server.shutdown()
            thread.join()


def fetches(suite, root, url, label):
    remote = root / label
    git(root, "init", "-q", "--template=", remote)
    git(remote, "fetch", "-q", "--no-tags", url, "main")
    tip = rev(remote, "FETCH_HEAD")
    base = rev(remote, tip + "~10")
    for count, start, case in ((1, tip, "no-op"), (1, base, "incremental"), (SWARM, tip, "swarm")):
        if count > 1 and label != "HTTP":
            continue
        seed = root / f"{label}-{case}"
        git(root, "init", "-q", "--template=", seed)
        git(seed, "remote", "add", "origin", url)
        git(seed, "fetch", "-q", "--no-tags", remote, start)
        git(seed, "update-ref", "refs/remotes/origin/main", start)
        (seed / ".git/FETCH_HEAD").unlink()
        if start != tip:
            require(subprocess.run([GIT, "cat-file", "-e", tip], cwd=seed).returncode != 0,
                    "incremental client already has the tip")

        def sample(tool):
            with tempfile.TemporaryDirectory(dir=root) as tmp:
                repo = Path(tmp) / "client"
                shutil.copytree(seed, repo)
                paths = [repo]
                for i in range(1, count):
                    path = Path(tmp) / f"worker-{i}"
                    git(repo, "worktree", "add", "-q", "--no-checkout", "--detach", path, start)
                    paths.append(path)
                cmd = (tool, "fetch", "-q", "--no-tags", "origin", "main")
                result = timed([(p, *cmd) for p in paths])
                require(rev(repo, "refs/remotes/origin/main") == tip, "wrong remote tip")
                for path in paths:
                    require(rev(path, "FETCH_HEAD") == tip, "wrong FETCH_HEAD")
                if start != tip:
                    git(repo, "fsck", "--full", "--strict")
                for path in paths[1:]:
                    git(repo, "worktree", "remove", "--force", path)
                return result

        suite.compare(f"fetch {label} {case} x{count}", sample)
    return tip


def benchmark(args, source, root):
    suite = Suite(args)
    head = rev(source, args.rev)
    upstream = rev(source, head + "~10")
    report = dict(head=head, upstream=upstream, trials=args.trials, seed=args.seed,
                  platform=platform.platform(), results=suite.rows,
                  versions=[run(root, tool, "--version").decode().strip() for tool in (GIT, suite.src)])
    with tempfile.TemporaryDirectory(dir="/tmp") as runtime:
        os.environ["XDG_RUNTIME_DIR"] = runtime
        with local_remote(root) as url:
            report["http"] = fetches(suite, root, url, "HTTP")
        if args.live_github:
            report["github"] = fetches(suite, root, "https://github.com/arcadia-eng/source.git", "GitHub")
    del os.environ["XDG_RUNTIME_DIR"]
    history(suite, source, head, upstream)
    checkout(suite, root, source, head)
    return report


def markdown(report):
    print(f"HEAD {report['head']}, {report['trials']} pairs, seed {report['seed']}, {report['platform']}")
    print(", ".join(report["versions"]))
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
    parser.add_argument("--trials", type=int, default=10)
    parser.add_argument("--rev", default="HEAD")
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--scratch", type=Path, default=Path(tempfile.gettempdir()))
    parser.add_argument("--live-github", action="store_true", help="also fetch public Source main over HTTPS")
    parser.add_argument("--json", action="store_true", help="print JSON instead of Markdown")
    args = parser.parse_args()
    if args.trials < 1:
        parser.error("--trials must be positive")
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
