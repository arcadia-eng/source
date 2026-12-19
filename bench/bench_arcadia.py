#!/usr/bin/env python3
import argparse
import json
import math
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from itertools import islice
from pathlib import Path


GIT = "/usr/bin/git"
SWARM = 10


def run(cwd, *args):
    return subprocess.run(args, cwd=cwd, check=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE).stdout


def git(cwd, *args):
    return run(cwd, GIT, *args)


def rev(cwd, ref="HEAD"):
    return git(cwd, "rev-parse", "--verify", ref).strip().decode()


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


def measure(tools, trials, sample):
    samples = {name: [] for name in tools}
    for i in range(trials):
        for name in reversed(tools) if i % 2 else tools:
            samples[name].append(sample(tools[name], i))
    result = {}
    for name, times in samples.items():
        result[name] = {
            "samples_ms": times,
            "median_ms": statistics.median(times),
            "p95_ms": sorted(times)[math.ceil(0.95 * trials) - 1],
        }
    result["speedup"] = result["git"]["median_ms"] / result["src"]["median_ms"]
    return result


def add(repo, paths, head, tool):
    cmd = (tool, "worktree", "add") if tool == GIT else (tool, "add", "--no-include")
    elapsed, _ = timed([(repo, *cmd, "-q", "--detach", path, "HEAD") for path in paths])
    for path in paths:
        require((path / ".git").is_file() and rev(path) == head and
                not git(path, "status", "--porcelain"), "incorrect worktree at HEAD")
        git(repo, "worktree", "remove", path)
    return elapsed


def tracked(tree):
    for entry in git(tree, "ls-files", "-sz").split(b"\0"):
        if entry.startswith((b"100644 ", b"100755 ")):
            path = tree / os.fsdecode(entry.split(b"\t", 1)[1])
            if path.name not in (".gitattributes", ".gitmodules") and not path.is_symlink():
                yield path


def change(path):
    with path.open("ab") as stream:
        stream.write(b"\nbenchmark change\n")


def reads(tree, dirty, tools, trials, rows):
    state = "dirty" if dirty else "clean"
    for cmd in (("status", "--porcelain"), ("diff",), ("diff", "--name-only")):
        name = f"{' '.join(cmd)} ({state})"
        expected = git(tree, *cmd)
        require(bool(expected) == dirty, f"unexpected Git output for {name}")

        def sample(tool, i):
            elapsed, (output,) = timed([(tree, tool, *cmd)])
            require(output == expected, f"output mismatch for {name}")
            return elapsed

        for tool in tools.values():
            sample(tool, -1)
        rows[name] = measure(tools, trials, sample)


def switches(tree, files, count, tools, trials):
    branch = f"changes-{count}"
    git(tree, "switch", "-qc", branch)
    for path in files[:count]:
        change(path)
    if len(files) < count:
        extra = Path(tempfile.mkdtemp(dir=tree))
        for i in range(count - len(files)):
            change(extra / str(i))
        git(tree, "add", "-f", "--", extra)
    git(tree, "commit", "-qam", branch)
    require(git(tree, "diff", "--name-only", "-z", "base", branch, "--").count(b"\0") == count,
            f"expected {count} changed files")
    target = rev(tree)
    git(tree, "switch", "-q", "base")

    def sample(tool, i):
        elapsed, _ = timed([(tree, tool, "switch", "-q", branch)])
        require(rev(tree) == target and git(tree, "branch", "--show-current").strip() == branch.encode()
                and not git(tree, "status", "--porcelain"), f"incorrect switch to {branch}")
        git(tree, "switch", "-q", "base")
        return elapsed

    return measure(tools, trials, sample)


def fetches(repo, paths, url, tools, trials, rows):
    git(repo, "remote", "add", "upstream", url)
    git(repo, "fetch", "-q", "--no-tags", "upstream", "main")
    tip = rev(repo, "FETCH_HEAD")
    for path in paths:
        git(repo, "worktree", "add", "-q", "--no-checkout", "--detach", path, "HEAD")

    heads = [Path(os.fsdecode(git(path, "rev-parse", "--absolute-git-dir").strip())) / "FETCH_HEAD"
             for path in paths]
    for count in (1, SWARM):
        for warm in (False, True):
            name = f"fetch main x{count} ({'warm' if warm else 'cold'})"

            shared = []

            def sample(tool, i):
                remote = f"bench-{count}-{int(warm)}-{i}-{int(tool == GIT)}"
                git(repo, "remote", "add", remote, url)
                git(repo, "update-ref", f"refs/remotes/{remote}/main", tip)
                cmd = (tool, "fetch", "-q", "--no-tags", remote, "main")
                if tool != GIT:
                    cmd += ("--json",)
                if warm:
                    run(paths[0], *cmd)
                for head in heads[:count]:
                    head.unlink(missing_ok=True)
                elapsed, outputs = timed([(path, *cmd) for path in paths[:count]])
                if tool != GIT:
                    shared.append(sum(json.loads(out).get("shared", False) for out in outputs))
                for path in paths[:count]:
                    require(rev(path, "FETCH_HEAD") == tip, "main moved or fetch returned the wrong tip")
                return elapsed

            rows[name] = measure(tools, trials, sample)
            rows[name]["src"]["shared"] = shared
    for path in paths:
        git(repo, "worktree", "remove", "--force", path)
    return tip


def benchmark(args, source, root):
    tools = {"git": GIT, "src": str(args.src.resolve(strict=True))}
    head = rev(source)
    report = {
        "head": head, "trials": args.trials, "platform": platform.platform(),
        "versions": {k: run(root, v, "--version").decode().strip() for k, v in tools.items()},
        "results": {},
    }
    rows = report["results"]
    repo = root / "repo"
    tree = root / "work"
    paths = [root / f"worker-{i}" for i in range(SWARM)]
    fmt = git(source, "rev-parse", "--show-object-format").decode().strip()
    git(root, "init", "-q", "--template=", f"--object-format={fmt}", repo)
    git(repo, "fetch", "-q", "--no-tags", "--depth=1", source, head)
    git(repo, "switch", "-q", "--detach", head)
    for count in (1, SWARM):
        rows[f"add HEAD x{count}"] = measure(
            tools, args.trials, lambda tool, i: add(repo, paths[:count], head, tool))

    git(repo, "worktree", "add", "-q", "-b", "base", tree, head)
    files = list(islice(tracked(tree), 200))
    require(files, "HEAD needs at least one tracked regular file")
    reads(tree, False, tools, args.trials, rows)
    change(files[0])
    reads(tree, True, tools, args.trials, rows)
    git(tree, "restore", "--", files[0])
    for count in (20, 200):
        rows[f"switch ({count} files)"] = switches(tree, files, count, tools, args.trials)
    git(repo, "worktree", "remove", tree)

    if args.with_network:
        url = git(source, "remote", "get-url", "origin").decode().strip()
        report["main"] = fetches(repo, paths, url, tools, args.trials, rows)
    report["fsck"] = subprocess.run([GIT, "fsck", "--full", "--strict"], cwd=repo,
                                    stdout=subprocess.DEVNULL).returncode == 0
    return report


def markdown(report):
    print(f"HEAD {report['head']}, {report['trials']} trials, {report['platform']}")
    print(", ".join(report["versions"].values()))
    if "main" in report:
        print(f"main {report['main']}, cold uses a fresh remote, warm follows one fetch")
    print()
    print("| Operation | Git median ms | Git p95 ms | Source median ms | Source p95 ms | Git/Source |")
    print("|---|---:|---:|---:|---:|---:|")
    for name, row in report["results"].items():
        g, c = row["git"], row["src"]
        if "shared" in c and f"x{SWARM}" in name:
            name += f", {sum(c['shared'])}/{SWARM * report['trials']} shared"
        print(f"| {name} | {g['median_ms']:.2f} | {g['p95_ms']:.2f} | "
              f"{c['median_ms']:.2f} | {c['p95_ms']:.2f} | {row['speedup']:.2f}x |")
    print(f"\ngit fsck --full --strict: {'PASS' if report['fsck'] else 'FAIL'}")


def main():
    parser = argparse.ArgumentParser(description="Compare Arcadia Source and stock Git on a copy of HEAD.")
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--src", type=Path, default=Path(__file__).resolve().parents[1] / "bin" / "src")
    parser.add_argument("--trials", type=int, default=10)
    parser.add_argument("--with-network", action="store_true",
                        help="check origin/main with a fresh remote (cold) or after one fetch (warm)")
    parser.add_argument("--json", action="store_true", help="print JSON instead of Markdown")
    args = parser.parse_args()
    if args.trials < 1:
        parser.error("--trials must be positive")
    for key in list(os.environ):
        if key.startswith(("GIT_", "SOURCE_")):
            del os.environ[key]
    os.environ.update(PATH="/usr/bin:" + os.environ["PATH"], GIT_NO_LAZY_FETCH="1",
                      GIT_TERMINAL_PROMPT="0", GIT_CONFIG_NOSYSTEM="1",
                      GIT_AUTHOR_NAME="bench", GIT_AUTHOR_EMAIL="bench@localhost",
                      GIT_COMMITTER_NAME="bench", GIT_COMMITTER_EMAIL="bench@localhost")
    source = Path(os.fsdecode(git(args.repo, "rev-parse", "--show-toplevel").rstrip(b"\n")))
    require(source != source.parent and source.parent.stat().st_dev == source.stat().st_dev,
            "need space for a sibling directory on the repository volume")
    tmp = tempfile.mkdtemp(prefix="source-bench-", dir=source.parent)
    os.environ.update(HOME=tmp, XDG_CONFIG_HOME=tmp, TMPDIR=tmp)
    report = None
    try:
        report = benchmark(args, source, Path(tmp))
    finally:
        if report is None or not report["fsck"]:
            print(f"Benchmark scratch directory retained: {tmp}", file=sys.stderr)
        else:
            shutil.rmtree(tmp)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        markdown(report)
    return int(not report["fsck"])


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except subprocess.CalledProcessError as error:
        sys.exit(error.stderr.decode(errors="replace").strip() or f"{error.cmd[0]} failed")
    except (OSError, RuntimeError) as error:
        sys.exit(str(error))
