<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/brand/arcadia-mark-white.svg">
    <source media="(prefers-color-scheme: light)" srcset=".github/brand/arcadia-mark-black.svg">
    <img alt="Arcadia" src=".github/brand/arcadia-mark-black.svg" width="80">
  </picture>
  <h1>Arcadia Source</h1>
  <p>Fast, pure-C23 Git for coding agents on macOS and Linux</p>
  <p>
    <a href="#why-source">Why Source</a> |
    <a href="#quick-start">Quick start</a> |
    <a href="#commands">Commands</a> |
    <a href="#agent-workflows">Agent workflows</a> |
    <a href="#benchmarks">Benchmarks</a> |
    <a href="#development">Development</a> |
    <a href="https://source.arcadia.is">Website</a> |
    <a href="https://stack.arcadia.is/source">Arcadia Stack</a>
  </p>
</div>

Arcadia Source is a pure-C23 Git engine built for coding agents on macOS and Linux. It works directly with standard `.git` repositories and GitHub remotes, requires no runtime dependencies, and ships as five stripped binaries under 150 KiB each. Unsupported flags or repository layouts fall back automatically to Git.

## Why Source

Coding agents run hundreds of short Git commands across parallel worktrees. Standard Git optimizes for single interactive checkouts and pays process startup, index reload, and full-tree file copy costs on every step.

Source removes those bottlenecks while staying byte-compatible with Git:

1. **Copy-on-write worktrees:** On APFS, XFS with reflinks, and Btrfs, `src add` shares disk blocks of unchanged tracked files. Each worktree keeps its own index and working directory.
2. **Native C23 reads and writes:** Staging, commits, ref transactions, resets, restores, diffs, history walks, and network sync run in pure C23 with parallel directory scans and SHA-1 or SHA-256 parity.
3. **Zero-checkout commits:** `src commit --tree-only` updates a tree and advances a branch directly in the object database without touching any working copy or index lock.
4. **Persistent warm sessions:** `src batch` serves NDJSON requests over stdin and stdout while keeping the repository index, pack index, and ignore rules warm in memory, running 100 mixed read and write operations 38.7x faster than separate Git processes.

## Quick start

Run `arcadia source` or use the standalone command `src`. The executable is named `src` because `source` is a shell builtin in Bash and Zsh.

To install with Homebrew, add this repository as a tap first:

```sh
brew tap arcadia-eng/source https://github.com/arcadia-eng/source.git
brew install arcadia-eng/source/source
```

| Other methods | Command |
| --- | --- |
| Build with a C23 compiler and Make | `make && sudo make install` |
| Release binaries | [GitHub Releases](https://github.com/arcadia-eng/source/releases/latest) |
| Nix flake | `nix profile install github:arcadia-eng/source` |

```sh
src doctor --json
src add -b feature/parser ../wt-parser
src -C ../wt-parser status --short
src -C ../wt-parser stage -- path/to/file
src -C ../wt-parser commit -m "Parse header fields"
src diff --stat
src dedupe
src gc --dry-run
src remove ../wt-parser
```

Install `src`, `src-sync`, `src-net`, `src-edit`, and `src-batch` together. Run `src` for all commands. It looks for its helper binaries beside itself, then in `../libexec/source/`.

## Commands

| Binary | Group | Subcommands | Notes |
| --- | --- | --- | --- |
| `src` | Worktrees | `add`, `list`, `remove`, `prune`, `lock`, `unlock`, `move`, `repair` | Copy-on-write `add` and Git-compatible worktree management |
| `src` | Storage and diagnostics | `doctor`, `include`, `dedupe`, `gc`, `attic` | Environment checks, ignored-file rules, block deduplication, and cleanup snapshots |
| `src` | Objects and refs | `cat-file`, `show`, `branch`, `tag`, `ls-tree` | Native object inspection and branch, tag, or tree listing |
| `src-net` | Network and lanes | `clone`, `fetch`, `push`, `ls-remote`, `for-each-ref`, `lane` | Swarm-friendly network sync, ref queries, and `lane snapshot` |
| `src-sync` | Working tree and history | `status`, `diff`, `diff-tree`, `switch`, `ls-files`, `log`, `rev-list`, `merge-base`, `rev-parse`, `symbolic-ref`, `show-ref`, `check-ref-format` | Live status, fast diffs, CoW branch switching, and commit-graph history |
| `src-edit` | Native writes | `stage`, `commit`, `update-ref`, `reset`, `restore`, `rm`, `mv`, `clean` | Parallel staging, `commit --tree-only`, atomic `update-ref --stdin`, and fast worktree edits |
| `src-batch` | Warm sessions and plumbing | `batch`, `check-ignore`, `config`, `hash-object`, `write-tree`, `commit-tree`, `read-tree`, `diff-index` | Persistent warm NDJSON session and native Git plumbing |

- `src add --json` reports the new worktree's commit in `checkout.head` and its hash algorithm in `checkout.algorithm`. Source omits `checkout` if it cannot verify `HEAD`.
- `src include` previews or applies `.sourceinclude` and `.worktreeinclude` rules for a worktree path.
- `src dedupe` reports which clean files can share disk blocks. Close editors that can write to those files on APFS before using `--apply`.
- `src prune --dry-run` previews stale registrations. Source also prunes a missing worktree if its lock says `initializing` and is over an hour old. Use `--expire=<time>` to change the cutoff.
- `src gc --attic` saves eligible worktrees with local changes or unmerged commits before removal. Restore a snapshot with `src attic restore <id>`, or remove it with `src attic drop <id>`.
- Native Git commands fall back to Git for unsupported options, filters, or repository layouts.

## Agent workflows

### Persistent warm session with `src batch`

Start one `src batch` process per repository and exchange one JSON object per line over stdin and stdout. The session keeps the object database, index, and ignore rules warm and reloads automatically when files change on disk.

```sh
printf '%s\n' \
  '{"id":1,"op":"rev-parse","args":{"ref":"HEAD"}}' \
  '{"id":2,"op":"dirty","args":{}}' \
  '{"id":3,"op":"check-ignore","args":{"paths":["build/out.js","README.md"]}}' \
  '{"id":4,"op":"quit","args":{}}' | src batch
```

Supported `batch` operations: `ping`, `rev-parse`, `refs`, `cat-file`, `ls-tree`, `ls-files`, `diff-tree`, `check-ignore`, `dirty`, `hash-object`, `update-ref`, and `quit`.

### Zero-checkout commits with `src commit --tree-only`

Write blobs, splice changed paths into an existing tree, create a commit, and advance a branch ref without checking out files or locking `.git/index`:

```sh
src commit --tree-only --from HEAD --ref refs/heads/agent/fix \
  --put src/parser.c=/tmp/parser.c --rm src/old.c \
  -m "Replace parser without a working copy" --json
```

### Drop-in Git acceleration

Give each agent its own branch and worktree with `src add --no-include`. To accelerate existing tools and agents that invoke `git` directly, place the [Git PATH wrapper](contrib/git-wrapper/README.md) first on `PATH`. For automated worktree setup, see the [worktree hook scripts](contrib/worktree-hooks/README.md).

## Benchmarks

### Write, plumbing, and batch operations on `facebook/react`

Measured Source at `c056f92d01df` against Apple Git 2.54.0 on `facebook/react` at `d1a08db8453d` with 7,312 tracked files (including its root `.gitattributes` with `* text=auto`). The Apple M5 ran macOS 27.3 arm64 on a dedicated Spotlight-disabled APFS sparse image with 15 shuffled pairs per operation. All Source commands ran with `PATH=""` to prove zero Git delegation, with full output, index, ref, and strict `git fsck` parity. Source beat Git on all 23 operations:

| Operation | Git (ms) | Source (ms) | Speedup |
| --- | ---: | ---: | ---: |
| `batch` (100 mixed read and write ops) | 1,117.0 | 28.9 | 38.68x |
| `batch` (100 ops with 10 full-tree `dirty` scans) | 1,201.3 | 76.7 | 15.66x |
| `commit --tree-only` (5 direct files vs `add` + `commit`) | 39.1 | 5.0 | 7.82x |
| `commit` (10 staged files) | 26.3 | 7.7 | 3.43x |
| `diff-tree HEAD~10 HEAD` | 19.7 | 7.7 | 2.56x |
| `check-ignore --stdin` (50 paths) | 16.1 | 6.4 | 2.50x |
| `config --get user.name` | 12.5 | 5.0 | 2.49x |
| `write-tree` (7,312 files) | 17.4 | 7.1 | 2.44x |
| `for-each-ref` | 15.6 | 6.5 | 2.40x |
| `hash-object` (JS file) | 15.8 | 6.6 | 2.39x |
| `stage` (25 modified files) | 31.0 | 13.3 | 2.33x |
| `diff-index --cached HEAD` | 15.5 | 6.7 | 2.32x |
| `update-ref` (single ref) | 8.8 | 3.9 | 2.25x |
| `ls-files` (7,312 files) | 21.8 | 9.9 | 2.21x |
| `stage` (25 new files) | 26.0 | 12.9 | 2.01x |
| `reset --hard` (20 modified files) | 28.2 | 15.2 | 1.85x |
| `clean -fd` (50 untracked files) | 29.3 | 15.9 | 1.85x |
| `diff-index HEAD` (working tree, 7,312 files) | 19.9 | 11.5 | 1.73x |
| `mv` / `rm` (20 tracked files) | 15.2 / 15.9 | 9.7 / 10.2 | 1.57x / 1.56x |
| `restore` (20 explicit paths) | 15.3 | 10.3 | 1.49x |

### Worktree creation on `facebook/react`

The [worktree benchmark](bench/bench.py) compared Source 0.2.1 with Apple Git 2.54.0 on `facebook/react` at `d1a08db8453d` with 7,312 tracked files on macOS 27.3 arm64 APFS:

| Tool | Single HEAD (s) | vs Git | Disk (MiB) | 8-worker swarm (s) | Swarm vs Git |
| --- | ---: | ---: | ---: | ---: | ---: |
| `src` | 0.182 | 6.05x | 2.92 | 1.730 | 15.58x |
| `git-cow` | 0.358 | 3.08x | 3.46 | 3.100 | 8.70x |
| `src --verify=hash` | 0.962 | 1.15x | 2.93 | 7.029 | 3.83x |
| `git-coworktree` | 1.081 | 1.02x | 3.45 | 7.306 | 3.69x |
| `git` | 1.104 | 1.00x | 66.00 | 26.954 | 1.00x |
| `git-twig` | 1.977 | 0.56x | 3.50 | 12.872 | 2.09x |

### Sync, network, and history operations

The [native command suite](bench/bench_arcadia.py) compared Source `ea2a7bd65ffe` with Apple Git 2.54.0 on macOS 27.3 arm64 (7 shuffled pairs per operation on an isolated APFS disk image, 16,962 tracked files and 64,141 commits at `93722d816b8a`, and public `arcadia-eng/source` at `ea2a7bd65ffe` for live GitHub HTTPS). Source beat Git on all 27 operations with full output, ref, and strict `git fsck` parity:

| Operation | Git (ms) | Source (ms) | Speedup |
| --- | ---: | ---: | ---: |
| `add` (16,962 files) | 2,576.5 | 557.9 | 4.62x |
| `fetch` HTTP 10-worktree swarm | 90.3 | 31.9 | 2.83x |
| `fetch` warm GitHub HTTPS no-op | 468.0 | 176.4 | 2.65x |
| `clone` live GitHub HTTPS | 1,007.8 | 551.7 | 1.83x |
| `push` HTTP +1 commit | 73.5 | 47.8 | 1.54x |
| `status` clean / dirty warm | 42.8 / 42.8 | 11.1 / 11.2 | 3.85x / 3.81x |
| `status` clean / dirty cold | 49.0 / 49.1 | 30.1 / 29.9 | 1.63x / 1.64x |
| `diff --cached` / `diff --stat` | 10.5 / 22.5 | 3.3 / 14.3 | 3.23x / 1.56x |
| `switch` (20 changed files) | 34.1 | 10.4 | 3.29x |
| `merge-base` / `rev-list --count` | 12.9 / 52.6 | 3.1 / 16.5 | 4.18x / 3.18x |
| `log -n 50 --upstream` | 113.1 | 29.6 | 3.82x |

See the [benchmark guide](bench/README.md) for all 23 React write and batch rows, all 27 sync and network rows, comparison commands, and pinned competitors.

## Development

Source uses pure C23 and system libraries with zero runtime dependencies. Run `make` at the repository root to build `bin/src`, `bin/src-sync`, `bin/src-net`, `bin/src-edit`, and `bin/src-batch`. Run `make size`, `make test`, and `python3 -B tests/check_hygiene.py` before you submit a pull request.

[Report a security issue privately](https://github.com/arcadia-eng/source/security/advisories/new) | [MIT license](LICENSE)
