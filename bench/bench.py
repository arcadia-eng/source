#!/usr/bin/env python3
import argparse
import json
import math
import os
import platform
import random
import shlex
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path
from threading import Event


MIB = 1024 ** 2
COMPETITORS = {"git-coworktree": "add", "git-twig": "new", "git-cow": "add"}
METRICS = ("wall_s", "total_s", "disk_mib", "status_ms", "index_mib")


@dataclass(frozen=True)
class Tool:
    name: str
    command: tuple
    env: dict


def run_cmd(cmd, cwd=None, env=None, allowed=(0,)):
    result = subprocess.run(
        cmd, cwd=cwd, env=env, capture_output=True, text=True, errors="replace"
    )
    if result.returncode not in allowed:
        detail = (result.stderr or result.stdout).strip()
        raise RuntimeError(f"{shlex.join(map(str, cmd))} exited {result.returncode}: {detail}")
    return result


def git_output(repo, env, *args):
    return run_cmd(["git", *args], cwd=repo, env=env).stdout.rstrip("\n")


def used_bytes(path):
    os.sync()
    st = os.statvfs(path)
    return (st.f_blocks - st.f_bfree) * st.f_frsize


def mann_whitney_u_p(xs, ys):
    n1, n2 = len(xs), len(ys)
    combined = sorted([(v, True) for v in xs] + [(v, False) for v in ys])
    n = len(combined)
    ranks = []
    observed = 0
    tie_correction = 0
    i = 0
    while i < n:
        j = i + 1
        while j < n and combined[j][0] == combined[i][0]:
            j += 1
        rank2 = i + j + 1
        ranks.extend([rank2] * (j - i))
        observed += rank2 * sum(in_first for _, in_first in combined[i:j])
        tie_correction += (j - i) ** 3 - (j - i)
        i = j

    center = n1 * (n + 1)
    distance = abs(observed - center)
    if n <= 30:
        counts = [Counter() for _ in range(n1 + 1)]
        counts[0][0] = 1
        for seen, rank2 in enumerate(ranks, 1):
            for size in range(min(seen, n1), 0, -1):
                for total, count in counts[size - 1].items():
                    counts[size][total + rank2] += count
        extreme = sum(count for total, count in counts[n1].items()
                      if abs(total - center) >= distance)
        return extreme / math.comb(n, n1)

    variance = n1 * n2 / 12 * (n + 1 - tie_correction / (n * (n - 1)))
    if variance <= 0:
        return 1.0
    z = max(0.0, (distance / 2 - 0.5) / math.sqrt(variance))
    return math.erfc(z / math.sqrt(2))


def percentile(sorted_vals, pct):
    idx = (len(sorted_vals) - 1) * pct
    lo = math.floor(idx)
    hi = math.ceil(idx)
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (idx - lo)


def summarize(vals):
    s = sorted(vals)
    return {
        "median": statistics.median(s),
        "iqr": percentile(s, 0.75) - percentile(s, 0.25),
        "p95": percentile(s, 0.95),
        "min": s[0],
        "max": s[-1],
    }


def make_synthetic_repo(root, num_files, base_env):
    root.mkdir()
    env = dict(base_env)
    env.update(
        {
            "GIT_AUTHOR_DATE": "2000-01-01T00:00:00Z",
            "GIT_COMMITTER_DATE": "2000-01-01T00:00:00Z",
            "GIT_AUTHOR_NAME": "bench",
            "GIT_AUTHOR_EMAIL": "bench@localhost",
            "GIT_COMMITTER_NAME": "bench",
            "GIT_COMMITTER_EMAIL": "bench@localhost",
        }
    )
    run_cmd(["git", "init", "-b", "main", "--object-format=sha1", "--template=", "-q"], cwd=root, env=env)
    payload_base = ("0123456789abcdef" * 128 + "\n").encode()
    dirs = 64
    per_dir = max(1, num_files // dirs)
    for d in range(dirs):
        sub = os.path.join(root, f"pkg_{d // 8:02d}", f"mod_{d:03d}")
        os.makedirs(sub, exist_ok=True)
        for f in range(per_dir):
            p = os.path.join(sub, f"file_{f:04d}.txt")
            with open(p, "wb") as fp:
                fp.write(f"hdr {d} {f}\n".encode())
                fp.write(payload_base)
    run_cmd(["git", "add", "-A"], cwd=root, env=env)
    run_cmd(["git", "commit", "-q", "-m", "initial corpus"], cwd=root, env=env)

    for c in range(1, 12):
        cd = (c * 5) % dirs
        changed_dir = os.path.join(root, f"pkg_{cd // 8:02d}", f"mod_{cd:03d}")
        for f in range(min(40, per_dir)):
            p = os.path.join(changed_dir, f"file_{f:04d}.txt")
            with open(p, "wb") as fp:
                fp.write(f"commit {c} changed {f}\n".encode())
                fp.write(payload_base)
        run_cmd(["git", "add", "-A"], cwd=root, env=env)
        run_cmd(["git", "commit", "-q", "-m", f"commit {c}"], cwd=root, env=env)

    run_cmd(["git", "gc", "--quiet"], cwd=root, env=env)
    run_cmd(["git", "multi-pack-index", "write"], cwd=root, env=env)


def worktree_metrics(tool, path, commit):
    started = time.perf_counter()
    status = git_output(path, tool.env, "status", "--porcelain")
    status_ms = (time.perf_counter() - started) * 1000
    if status:
        raise RuntimeError(f"{tool.name} produced dirty status in {path}: {status[:200]}")
    if not (path / ".git").is_file():
        raise RuntimeError(f"{tool.name} did not create a linked worktree in {path}")
    if git_output(path, tool.env, "rev-parse", "HEAD") != commit:
        raise RuntimeError(f"{tool.name} did not check out {commit} in {path}")
    ref = run_cmd(["git", "symbolic-ref", "-q", "HEAD"], cwd=path, env=tool.env, allowed=(0, 1))
    if ref.returncode != 1:
        raise RuntimeError(f"{tool.name} did not detach HEAD in {path}")
    index = Path(git_output(path, tool.env, "rev-parse", "--path-format=absolute", "--git-path", "index"))
    return {"status_ms": status_ms, "index_mib": index.stat().st_size / MIB}


def create_worktree(repo, tool, path, commit):
    started = time.perf_counter()
    run_cmd([*tool.command, "--detach", path, commit], cwd=repo, env=tool.env)
    return time.perf_counter() - started


def create_batch(repo, tool, paths, commit):
    if len(paths) == 1:
        elapsed = create_worktree(repo, tool, paths[0], commit)
        return elapsed, [elapsed]

    start = Event()

    def create(path):
        start.wait()
        return create_worktree(repo, tool, path, commit)

    with ThreadPoolExecutor(max_workers=len(paths)) as executor:
        try:
            futures = [executor.submit(create, path) for path in paths]
        finally:
            started = time.perf_counter()
            start.set()
        walls = [future.result() for future in futures]
        return time.perf_counter() - started, walls


def measure_batch(repo, tool, paths, commit):
    before = used_bytes(paths[0].parent)
    try:
        elapsed, walls = create_batch(repo, tool, paths, commit)
    except RuntimeError as err:
        listed = git_output(repo, tool.env, "worktree", "list", "--porcelain", "-z").split("\0")
        interrupted = []
        for path in paths:
            if f"worktree {path}" not in listed:
                if os.path.lexists(path):
                    raise RuntimeError(f"Unregistered benchmark directory: {path}")
                continue
            link = path / ".git"
            if path.is_symlink() or link.is_symlink():
                raise RuntimeError(f"Unexpected symlink in benchmark worktree: {path}")
            if not link.exists():
                common = git_output(repo, tool.env, "rev-parse", "--path-format=absolute", "--git-common-dir")
                admin = Path(common) / "worktrees" / path.name
                if (admin / "gitdir").read_bytes() != os.fsencode(link) + b"\n":
                    raise RuntimeError(f"Unmatched worktree registration: {path}")
                with link.open("xb") as file:
                    file.write(b"gitdir: " + os.fsencode(admin) + b"\n")
            worktree_metrics(tool, path, commit)
            interrupted.append(path)
        paths = interrupted
        result = None, str(err)
    else:
        disk = (used_bytes(paths[0].parent) - before) / MIB
        metrics = [
            {"wall_s": wall, **worktree_metrics(tool, path, commit)}
            for path, wall in zip(paths, walls)
        ]
        status_med = statistics.median(m["status_ms"] for m in metrics)
        sample = {
            "wall_s": elapsed,
            "total_s": elapsed + status_med / 1000.0,
            "disk_mib": disk,
            "status_ms": status_med,
            "index_mib": statistics.median(m["index_mib"] for m in metrics),
        }
        if len(paths) > 1:
            sample["workers"] = metrics
        result = sample, None
    for path in paths:
        git_output(repo, tool.env, "worktree", "remove", "--", path)
    return result


def benchmark(repo, commit, tools, runs, scratch, rng, workers=1):
    order = list(tools)
    rng.shuffle(order)
    orders = []
    results = {tool.name: [] for tool in tools}
    failures = {tool.name: [] for tool in tools}

    def measure(tool, round_no):
        paths = [scratch / f"wt-{round_no}-{tool.name}-{i}" for i in range(workers)]
        sample, error = measure_batch(repo, tool, paths, commit)
        if workers == 1 and error is not None:
            raise RuntimeError(error)
        return sample, error

    warmups = {}
    for tool in order[-1:] + order[:-1]:
        sample, err = measure(tool, "warmup")
        warmups[tool.name] = sample if err is None else {"error": err}

    for round_no in range(runs):
        offset = round_no % len(order)
        round_order = order[offset:] + order[:offset]
        orders.append([tool.name for tool in round_order])
        for tool in round_order:
            sample, err = measure(tool, round_no)
            if err is None:
                results[tool.name].append(sample)
            else:
                failures[tool.name].append({"round": round_no, "error": err})

    src_walls = [m["wall_s"] for m in results["src"]]
    git_walls = [m["wall_s"] for m in results["git"]]
    git_median = statistics.median(git_walls) if git_walls else None
    rows = {}
    for name, samples in results.items():
        row = {
            "passed": len(samples),
            "runs": runs,
            "failures": failures[name],
            "samples": samples,
        }
        if samples:
            for metric in METRICS:
                row[metric] = summarize(m[metric] for m in samples)
            row["speedup_vs_git"] = (
                None if git_median is None else git_median / row["wall_s"]["median"]
            )
            row["mwu_p_vs_src"] = (
                None if name == "src" or not src_walls else
                mann_whitney_u_p(src_walls, [m["wall_s"] for m in samples])
            )
        else:
            for metric in METRICS:
                row[metric] = None
            row["speedup_vs_git"] = None
            row["mwu_p_vs_src"] = None
        rows[name] = row
    return {"commit": commit, "tools": rows, "warmup": warmups, "round_order": orders}


def markdown(report):
    lines = [
        "# Worktree benchmark",
        "",
        f"- Host: {report['host']}, {report['platform']} ({report['cpu_count']} CPUs)",
        f"- Git: {report['git_version']}; src: {report['src_version']}",
        f"- Filesystem: {report['filesystem']}; CoW supported: {report['cow_supported']}",
        f"- Source HEAD: {report['source_head']} ({report['tracked_files']} tracked paths)",
        f"- Schedule: one warmup, {report['runs']} timed rounds, seed {report['seed']}",
        "",
        "Disk is the synced filesystem used-block delta for creation, before first status.",
        "The p-value compares creation time with src (two-sided Mann-Whitney U, unadjusted).",
        "Speedup is Git median divided by tool median. Swarm wall time is per batch.",
    ]

    def table(title, batch, is_swarm=False):
        pass_hdr = " Pass |" if is_swarm else ""
        pass_sep = " ---: |" if is_swarm else ""
        lines.extend([
            "",
            f"## {title}",
            "",
            f"| Tool |{pass_hdr} Wall median (s) | IQR (s) | p95 (s) | Speedup vs Git | p vs src | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |",
            f"| --- |{pass_sep} ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ])
        for name, row in batch["tools"].items():
            pass_cell = f" {row['passed']}/{row['runs']} |" if is_swarm else ""
            wall = row["wall_s"]
            if wall is None:
                lines.append(f"| {name} |{pass_cell} FAIL | - | - | - | - | - | - | - | - |")
                continue
            p = row["mwu_p_vs_src"]
            p_display = "-" if p is None else f"{p:.4g}"
            sp = row["speedup_vs_git"]
            sp_display = "-" if sp is None else f"{sp:.2f}x"
            lines.append(
                f"| {name} |{pass_cell} {wall['median']:.4f} | {wall['iqr']:.4f} | {wall['p95']:.4f} "
                f"| {sp_display} | {p_display} "
                f"| {row['status_ms']['median']:.3f} | {row['total_s']['median']:.4f} "
                f"| {row['index_mib']['median']:.4f} | {row['disk_mib']['median']:.3f} |"
            )

    for rev, batch in report["revisions"].items():
        table(f"Revision {rev} ({batch['commit'][:12]})", batch, False)
    for count, batch in report["swarm"].items():
        table(f"Swarm of {count} at {batch['commit'][:12]}", batch, True)
    return "\n".join(lines) + "\n"


def positive(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("must be a positive integer")
    return number


def csv(value):
    entries = [item.strip() for item in value.split(",")]
    if not all(entries) or len(set(entries)) != len(entries):
        raise argparse.ArgumentTypeError("expected a comma-separated list of distinct values")
    return entries


def swarm_counts(value):
    counts = [positive(entry) for entry in csv(value)]
    if len(set(counts)) != len(counts):
        raise argparse.ArgumentTypeError("expected distinct worker counts")
    return counts


def parse_args():
    parser = argparse.ArgumentParser(description="Run interleaved detached worktree benchmarks")
    parser.add_argument("--src", default="./bin/src", help="Path to src")
    for name in COMPETITORS:
        project = "Roasbeef/git-cow" if name == "git-cow" else name
        parser.add_argument(f"--{name}", metavar="BIN", help=f"Path to {project}")
    parser.add_argument("--repo", type=Path, help="Local Git repository to clone")
    parser.add_argument("--in-place", action="store_true", help="Use --repo without cloning it")
    parser.add_argument("--revs", type=csv, default="HEAD", help="Revisions, e.g. HEAD,HEAD~200")
    parser.add_argument("--runs", type=positive, default=10, help="Timed rounds per scenario (default: 10)")
    parser.add_argument("--seed", type=int, default=0, help="Tool order seed (default: 0)")
    parser.add_argument("--synthetic", type=positive, default=8000, help="File count without --repo")
    parser.add_argument("--scratch", type=Path, help="Parent directory on the benchmark filesystem")
    parser.add_argument("--src-hash", action="store_true",
                        help="Also benchmark src with --verify=hash to compare tools that check file hashes")
    parser.add_argument("--swarm", type=swarm_counts, default=[], help="Worker counts, e.g. 4,8,16")
    parser.add_argument("--json-out", type=Path, help="Write the full report to this file")
    args = parser.parse_args()
    if args.in_place and not args.repo:
        parser.error("--in-place requires --repo")
    return args


def executable(name):
    resolved = shutil.which(name)
    if not resolved:
        raise ValueError(f"Executable not found: {name}")
    return str(Path(resolved).absolute())


def select_tools(args, env):
    tools = [
        Tool("git", (executable("git"), "worktree", "add", "-q"), env),
        Tool("src", (executable(args.src), "add", "-q"), env),
    ]
    if args.src_hash:
        tools.append(Tool("src-hash", (executable(args.src), "add", "-q", "--verify=hash"), env))
    for name, subcommand in COMPETITORS.items():
        binary = getattr(args, name.replace("-", "_"))
        if binary is not None:
            tools.append(Tool(name, (executable(binary), subcommand), env))
    return tools


def prepare_repo(args, scratch, env):
    repo = scratch / "repo"
    if args.in_place:
        repo = args.repo.resolve()
    elif args.repo:
        run_cmd(["git", "clone", "-q", "--no-hardlinks", "--", args.repo.resolve(), repo], env=env)
    else:
        make_synthetic_repo(repo, args.synthetic, env)
    repo = Path(git_output(repo, env, "rev-parse", "--show-toplevel"))
    common_dir = Path(git_output(repo, env, "rev-parse", "--path-format=absolute", "--git-common-dir"))
    if len({path.stat().st_dev for path in (repo, common_dir, scratch)}) != 1:
        raise ValueError("Source, Git metadata and worktrees must be on the same filesystem; use --scratch")
    return repo


def make_report(args, scratch, env, tools):
    repo = prepare_repo(args, scratch, env)
    doc = json.loads(run_cmd([tools[1].command[0], "doctor", "--json"], cwd=repo, env=env).stdout)

    commits = {rev: git_output(repo, env, "rev-parse", "--verify", "--end-of-options", rev + "^{commit}")
               for rev in args.revs}
    report = {
        "host": platform.node(),
        "platform": platform.platform(),
        "cpu_count": os.cpu_count(),
        "filesystem": doc["filesystem"],
        "cow_supported": doc["cow_supported"],
        "src_version": doc["version"],
        "git_version": git_output(repo, env, "--version"),
        "source_head": git_output(repo, env, "rev-parse", "HEAD"),
        "tracked_files": git_output(repo, env, "ls-files", "-z").count("\0"),
        "tool_commands": {tool.name: list(tool.command) for tool in tools},
        "seed": args.seed,
        "runs": args.runs,
        "revisions": {},
        "swarm": {},
    }
    rng = random.Random(args.seed)
    for rev, commit in commits.items():
        report["revisions"][rev] = benchmark(repo, commit, tools, args.runs, scratch, rng)
    for count in args.swarm:
        report["swarm"][str(count)] = benchmark(
            repo, next(iter(commits.values())), tools, args.runs, scratch, rng, workers=count
        )
    return report


def write_report(path, data):
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent, delete=False) as out:
        temporary = Path(out.name)
        try:
            out.write(data)
            out.close()
            temporary.replace(path)
        finally:
            temporary.unlink(missing_ok=True)


def main():
    args = parse_args()
    env = dict(os.environ)
    env.pop("SOURCE_ALLOW_COPY_FALLBACK", None)
    if args.scratch:
        args.scratch.mkdir(parents=True, exist_ok=True)
    tools = select_tools(args, env)
    root = Path(tempfile.mkdtemp(prefix="source-bench-", dir=args.scratch)).resolve()
    try:
        report = make_report(args, root, env, tools)
        if not args.in_place:
            shutil.rmtree(root / "repo")
        root.rmdir()
    except BaseException:
        print(f"Benchmark scratch directory retained: {root}", file=sys.stderr)
        raise
    rendered = markdown(report)
    if args.json_out:
        write_report(args.json_out, json.dumps(report, indent=2, allow_nan=False) + "\n")
    print(rendered, end="")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError) as err:
        sys.exit(f"bench: {err}")
