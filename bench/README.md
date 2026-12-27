# Arcadia Source benchmarks

Use [bench.py](bench.py) to compare worktree creation, first status and disk usage. Use [bench_arcadia.py](bench_arcadia.py) to compare native commands with `/usr/bin/git`.

## Run the native suite

Choose a repository with at least 11 commits on the first-parent chain and 20 regular files. Use a separate APFS volume with at least 4 GiB free.

```sh
make -j2 all
python3 -B bench/bench_arcadia.py --repo "$repo" --rev HEAD --scratch "$scratch" --trials 5 --seed 0
```

Use the printed commit instead of `HEAD` to repeat the run. Add `--json` for the individual pairs. The runner shuffles the command order in each pair. Speedup is the Git median divided by the Source median. A value below 1 means Git was faster.

- History queries read the input repository at the selected commit. For `--upstream`, Git runs `log` and `rev-list`. The timer includes the time to combine their output into Source’s record format.
- All writes use temporary repositories. The suite compares stdout byte for byte. It also checks fetch tips, branch state and worktree contents after quiet commands. Worktree creation uses `src add --require-cow --no-include`.
- Cold status uses a new checkout path for each command. Warm status reuses a running daemon. Neither case flushes disk caches. Dirty status and diff use three modified tracked files.
- Local HTTP serves a fixed 3,033-object repository on loopback for fetch, clone, and push benchmarks. The swarm measures ten simultaneous no-op fetches in worktrees of one client. All Source network commands run with `PATH=""` to prove zero Git delegation.
- Add `--live-github` to benchmark warm fetch and clone against public `arcadia-eng/source` over HTTPS. The suite stops if `main` moves during the measurement.

### Verified native results at `ea2a7bd65ffe`

Measured on macOS 27.3 arm64 (Apple Git 2.54.0, 7 shuffled pairs per operation, seed 0, dedicated 24 GiB APFS disk image with 19 GiB free) against a 16,962-file, 64,141-commit checkout (`93722d816b8a`) and public `arcadia-eng/source` at `ea2a7bd65ffe`. All 189 pairs passed output, ref, checkout, and strict `git fsck` parity checks.

| Group | Operation | Git (ms) | Source (ms) | Speedup |
| --- | --- | ---: | ---: | ---: |
| Worktree | `add` (16,962 files) | 2,576.5 | 557.9 | 4.62x |
| Network | `fetch` HTTP no-op | 46.5 | 23.9 | 1.94x |
| Network | `fetch` HTTP +10 commits | 92.9 | 43.8 | 2.12x |
| Network | `fetch` HTTP 10-worktree swarm | 90.3 | 31.9 | 2.83x |
| Network | `fetch` warm GitHub HTTPS no-op | 468.0 | 176.4 | 2.65x |
| Network | `fetch` warm GitHub HTTPS +10 commits | 725.9 | 381.6 | 1.90x |
| Network | `clone` local HTTP (3,033 objects) | 414.6 | 376.8 | 1.10x |
| Network | `clone` live GitHub HTTPS | 1,007.8 | 551.7 | 1.83x |
| Network | `push` local +1 commit | 42.7 | 35.6 | 1.20x |
| Network | `push` local +10 commits | 73.9 | 67.5 | 1.10x |
| Network | `push` HTTP +1 commit | 73.5 | 47.8 | 1.54x |
| Network | `push` HTTP +10 commits | 101.9 | 81.2 | 1.25x |
| Sync | `status` clean cold | 49.0 | 30.1 | 1.63x |
| Sync | `status` clean warm | 42.8 | 11.1 | 3.85x |
| Sync | `status` 3 modified cold | 49.1 | 29.9 | 1.64x |
| Sync | `status` 3 modified warm | 42.8 | 11.2 | 3.81x |
| Sync | `diff` (3 modified files) | 22.3 | 14.8 | 1.51x |
| Sync | `diff --cached` | 10.5 | 3.3 | 3.23x |
| Sync | `diff --stat` | 22.5 | 14.3 | 1.56x |
| Sync | `switch` (20 changed files) | 34.1 | 10.4 | 3.29x |
| History | `log -n 20 --oneline` | 12.5 | 5.0 | 2.51x |
| History | `log -n 100 --oneline` | 19.0 | 8.4 | 2.25x |
| History | `log -n 50 --upstream` | 113.1 | 29.6 | 3.82x |
| History | `rev-list --count` | 52.6 | 16.5 | 3.18x |
| History | `rev-list --left-right --count` | 13.4 | 4.9 | 2.74x |
| History | `merge-base` | 12.9 | 3.1 | 4.18x |
| History | `merge-base --is-ancestor` | 10.1 | 4.0 | 2.54x |

### Verified write, plumbing, and batch results at `c056f92d01df`

Measured on macOS 27.3 arm64 (Apple Git 2.54.0, 15 shuffled pairs with 2 warmup pairs per operation, dedicated 2 GiB Spotlight-disabled APFS sparse image) against `facebook/react` at `d1a08db8453db70462bb43f156b2b34203d45ca3` (7,312 tracked files, including its root `.gitattributes` with `* text=auto`). All Source commands ran with `PATH=""` to prove zero Git delegation, with full stdout, index, ref, and `git fsck --full --strict --no-dangling` parity. Source beat Git on all 23 operations:

| Group | Operation | Git (ms) | Source (ms) | Speedup | Wins |
| --- | --- | ---: | ---: | ---: | ---: |
| Batch | `batch` (100 mixed read and write ops) | 1,117.0 | 28.9 | 38.68x | 15/15 |
| Batch | `batch` (100 ops incl. 10 full-tree `dirty` scans) | 1,201.3 | 76.7 | 15.66x | 15/15 |
| Write | `commit --tree-only` (5 direct files vs `add` + `commit`) | 39.1 | 5.0 | 7.82x | 15/15 |
| Write | `commit` (10 staged files) | 26.3 | 7.7 | 3.43x | 15/15 |
| Write | `stage` (25 modified files) | 31.0 | 13.3 | 2.33x | 15/15 |
| Write | `stage` (25 new files) | 26.0 | 12.9 | 2.01x | 15/15 |
| Write | `stage` (1 modified file) | 15.7 | 8.8 | 1.79x | 15/15 |
| Write | `update-ref` (single ref) | 8.8 | 3.9 | 2.25x | 15/15 |
| Write | `update-ref --stdin` (100 refs) | 25.1 | 24.1 | 1.04x | 10/15 |
| Write | `reset --hard` (20 modified files) | 28.2 | 15.2 | 1.85x | 15/15 |
| Write | `clean -fd` (50 untracked files) | 29.3 | 15.9 | 1.85x | 14/15 |
| Write | `mv` (20 tracked files) | 15.2 | 9.7 | 1.57x | 15/15 |
| Write | `rm` (20 tracked files) | 15.9 | 10.2 | 1.56x | 15/15 |
| Write | `restore` (20 explicit paths) | 15.3 | 10.3 | 1.49x | 15/15 |
| Plumbing | `diff-tree HEAD~10 HEAD` | 19.7 | 7.7 | 2.56x | 15/15 |
| Plumbing | `check-ignore --stdin` (50 paths) | 16.1 | 6.4 | 2.50x | 15/15 |
| Plumbing | `config --get user.name` | 12.5 | 5.0 | 2.49x | 14/15 |
| Plumbing | `write-tree` (7,312 files) | 17.4 | 7.1 | 2.44x | 15/15 |
| Plumbing | `for-each-ref` | 15.6 | 6.5 | 2.40x | 15/15 |
| Plumbing | `hash-object` (JS file) | 15.8 | 6.6 | 2.39x | 14/15 |
| Plumbing | `diff-index --cached HEAD` | 15.5 | 6.7 | 2.32x | 15/15 |
| Plumbing | `ls-files` (7,312 files) | 21.8 | 9.9 | 2.21x | 14/15 |
| Plumbing | `diff-index HEAD` (working tree, 7,312 files) | 19.9 | 11.5 | 1.73x | 15/15 |

## Run the comparison on React

Use a disposable clone on a [dedicated volume](#volume-isolation-and-fairness-rules). Check free space first. Keep the donor and worktrees on that volume. If Git refuses removal, `bench.py` stops and prints the scratch path. Inspect the retained checkout before you retry.

Build the current checkout with `make bin/src`. For the [published React results](https://stack.arcadia.is/source/docs/benchmarks#worktree-setup), build tag `v0.2.1` with `make` and copy its binary to `tools/src`. Use that path instead of `bin/src` below. Run the current benchmark script in both cases.

Create the `tools` directory. Put the [pinned competitors](#pinned-competitors) in `tools`. Set `scratch` to an empty directory and run these commands from the repository root:

```sh
scratch=/path/to/benchmark-volume
df -k "$scratch"
./bin/src -C "$scratch" doctor --json
repo="$scratch/react"
commit=d1a08db8453db70462bb43f156b2b34203d45ca3
git init -q "$repo"
git -C "$repo" fetch --no-tags --depth=230 https://github.com/facebook/react.git "$commit"
git -C "$repo" checkout -q --detach "$commit"

measure() {
  python3 -B bench/bench.py --repo "$repo" --in-place --scratch "$scratch" \
    --src "$PWD/bin/src" --src-hash --git-cow "$PWD/tools/git-cow" \
    --git-twig "$PWD/tools/git-twig" --git-coworktree "$PWD/tools/git-coworktree" \
    --seed 0 "$@"
}

measure --revs HEAD --runs 10 --json-out head.json
measure --revs HEAD~200 --runs 10 --json-out earlier.json
measure --revs HEAD --runs 3 --swarm 8 --json-out swarm.json
```

The last command also runs three single checkouts per tool. Each concurrent round counts as one batch of eight checkouts. The eight-worker results are under `swarm` in the JSON file. Do not mix the extra single checkouts into the ten-round results.

## Pinned competitors

| Flag | Repository and pinned commit | Build command | Invocation |
| --- | --- | --- | --- |
| --git-coworktree | [dwisiswant0/git-coworktree at 4f5e181](https://github.com/dwisiswant0/git-coworktree/tree/4f5e181061b3fc560f4df61ce510dbbea0a1c417) | Go 1.27.4+: `go build -o git-coworktree .` | `git-coworktree add --detach PATH REV` |
| --git-twig | [leostera/git-twig at 379bfd2](https://github.com/leostera/git-twig/tree/379bfd23e08285eb70bb13d6d1dcb478099c3b83) | Rust 1.95+: `cargo build --release --locked -p git-twig`. Binary: target/release/git-twig | `git-twig new --detach PATH REV` |
| --git-cow | [Roasbeef/git-cow at 800ed76](https://github.com/Roasbeef/git-cow/tree/800ed765949473044dc4c482456e9f6713fc7b50) | Go 1.26+: `go build -o git-cow ./cmd/git-cow` | `git-cow add --detach PATH REV` |

The `--git-cow` flag expects Roasbeef's binary, not [Onni Monni's git-cow](https://github.com/onnimonni/git-cow/tree/0fe8f584675a27d55853d41dfdc34cf0392ac990) wrapper. Keep all Git wrappers off `PATH` during benchmarks so the Git baseline stays unmodified.

## Volume isolation and fairness rules

- **Dedicated CoW volume:** Measure on a quiet, dedicated APFS, XFS (`reflink=1`), or Btrfs volume. Do not use ext4 timings as reflink evidence.
- **APFS container noise:** On macOS, `statvfs` reports space across the whole APFS container. Measure disk deltas on a dedicated Spotlight-disabled APFS sparse image while sibling volumes and background indexers are quiet.
- **File checks:** Report Source with and without `--verify=hash`. Compare the default mode with `git-cow`. Compare hash mode with `git-twig` and `git-coworktree`, which [hashes eligible clones](https://github.com/dwisiswant0/git-coworktree/blob/4f5e181061b3fc560f4df61ce510dbbea0a1c417/seed_index.go#L161-L173). Include Git in both comparisons.
- **First status:** `git-cow` runs status checks during creation. Report creation, first status and their sum. For concurrent batches, the sum uses the median status time, not the time to check every worktree.
- **No synthetic cache flushes:** Do not report disk numbers from a noisy host volume; keep the machine quiet across all interleaved rounds.

## Next.js results for version 0.1.0

The run used `vercel/next.js` at `f9e8eefcd32d` with 35,856 tracked files. The stripped binary was 142,792 bytes.

The host had an Apple M5 with 10 CPUs and 16 GiB of RAM. It ran macOS 27.3 arm64 and Apple Git 2.54.0. Each tool ran one warmup and 10 interleaved rounds with seed 0. Three runs on a dedicated APFS sparse volume with Spotlight off measured disk use.

### Single worktree at HEAD, 35,856 files

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `src` | 0.854 | 0.181 | 1.105 | 5.21x | 754.2 | 1.618 | 3.37 | 16.88 |
| `src --verify=hash` | 1.120 | 0.123 | 1.420 | 3.97x | 553.5 | 1.669 | 3.37 | 16.92 |
| `git-cow` | 2.348 | 0.582 | 3.227 | 1.90x | 493.8 | 2.860 | 5.24 | 18.71 |
| `git-coworktree` | 2.968 | 0.677 | 3.941 | 1.50x | 817.2 | 3.812 | 5.24 | 18.74 |
| `git` | 4.452 | 1.457 | 6.232 | 1.00x | 777.2 | 5.184 | 5.24 | 299.50 |
| `git-twig` | 8.429 | 1.425 | 10.328 | 0.53x | 612.3 | 8.985 | 4.63 | 17.96 |

### Single worktree at HEAD~200, 1,679 changed paths

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `src` | 0.878 | 0.107 | 0.942 | 3.94x | 770.9 | 1.640 | 3.31 | 65.95 |
| `src --verify=hash` | 1.191 | 0.231 | 1.599 | 2.90x | 714.0 | 1.901 | 3.31 | 65.98 |
| `git-cow` | 2.380 | 0.201 | 2.778 | 1.45x | 568.7 | 2.998 | 5.14 | 68.98 |
| `git-coworktree` | 2.866 | 0.625 | 3.664 | 1.21x | 758.3 | 3.576 | 5.14 | 68.93 |
| `git` | 3.456 | 0.716 | 4.529 | 1.00x | 706.7 | 4.165 | 5.14 | 295.42 |
| `git-twig` | 8.178 | 1.911 | 10.312 | 0.42x | 534.1 | 8.697 | 4.54 | 68.47 |

### Three rounds with eight workers at HEAD

| Tool | Batch median (s) | All 3 batches (s) | vs Git | Workers passed |
| --- | ---: | --- | ---: | ---: |
| `src` | 5.685 | 5.635, 5.685, 5.759 | 2.92x | 24/24 |
| `src --verify=hash` | 7.272 | 7.184, 7.272, 7.376 | 2.28x | 24/24 |
| `git-cow` | 10.338 | 9.538, 10.338, 11.427 | 1.61x | 24/24 |
| `git` | 16.611 | 16.042, 16.611, 20.128 | 1.00x | 24/24 |
| `git-coworktree` | 17.509 | 15.835, 17.509, 19.560 | 0.95x | 24/24 |
| `git-twig` | 28.943 | 24.687, 28.943, 31.230 | 0.57x | 24/24 |
