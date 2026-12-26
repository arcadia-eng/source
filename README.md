<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/brand/arcadia-mark-white.svg">
    <source media="(prefers-color-scheme: light)" srcset=".github/brand/arcadia-mark-black.svg">
    <img alt="Arcadia" src=".github/brand/arcadia-mark-black.svg" width="80">
  </picture>
  <h1>Arcadia Source</h1>
  <p>Create Git worktrees with copy-on-write on macOS and Linux.</p>
  <p>
    <a href="#why-source">Why Source</a> |
    <a href="#quick-start">Quick start</a> |
    <a href="#commands">Commands</a> |
    <a href="#benchmarks">Benchmarks</a> |
    <a href="#coding-agents">Coding agents</a> |
    <a href="#development">Development</a> |
    <a href="https://source.arcadia.is">Website</a> |
    <a href="https://stack.arcadia.is/source">Arcadia Stack</a>
  </p>
</div>

Arcadia Source creates Git worktrees and runs native Git repository operations on macOS and Linux. It works with your existing repositories and needs no background service. On filesystems without copy-on-write support, it uses `git worktree add`.

## Why Source

If five coding agents work on five branches, each needs its own files. Git already shares the commit history, but a normal checkout writes a separate copy of each tracked file.

On APFS, XFS with reflinks, and Btrfs, Source can share the disk blocks of unchanged files. Each checkout still has its own index and working directory. When an agent edits a file, the filesystem gives that checkout its own copy of the changed blocks.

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
src list
src status --short
src diff --stat
src dedupe
src gc --dry-run
src attic list
src remove ../wt-parser
```

Run the example in a repository with at least one commit. It creates a worktree beside the repository, checks status and disk savings, then removes the example worktree.

Install `src`, `src-sync`, and `src-net` together. Run `src` for all commands. It looks for both helpers beside itself, then in `../libexec/source/`.

## Commands

| Group | Subcommands | Notes |
| --- | --- | --- |
| Worktrees | `add`, `list`, `remove`, `prune`, `lock`, `unlock`, `move`, `repair` | Copy-on-write `add` and Git-compatible worktree management |
| Diagnostics and storage | `doctor`, `include`, `dedupe`, `gc`, `attic` | Environment checks, ignored-file rules, block deduplication, and cleanup snapshots |
| Network | `clone`, `fetch`, `push` | Copy a repository, download changes, or send commits to a remote with `src-net` |
| Working tree | `status`, `diff`, `switch` | Check local changes or switch branches with `src-sync` |
| History and lanes | `rev-list`, `log`, `merge-base`, `lane` | Native commit-graph walks and `src -C <dir> lane snapshot --base <ref> --json` via `src-sync` |

- `src add --json` reports the new worktree's final commit in `checkout.head` and its hash algorithm in `checkout.algorithm`. Source omits `checkout` if it cannot verify `HEAD`.
- `src include` previews or applies `.sourceinclude` and `.worktreeinclude` rules for a worktree path.
- `src dedupe` reports which clean files can share disk blocks. Close editors that can write to those files on APFS before using `--apply`.
- `src prune --dry-run` previews stale registrations. Source also prunes a missing worktree if its lock says exactly `initializing` and is over an hour old. Use `--expire=<time>` to change the cutoff. Use a different lock reason for offline worktrees.
- `src gc --dry-run` shows which linked worktrees are eligible for cleanup. The default age is 24 hours.
- `src gc --attic` saves eligible worktrees with local changes or unmerged commits before removal. It does not save ignored files. Restore a snapshot with `src attic restore <id>`, or remove it with `src attic drop <id>`.
- `clone`, `fetch`, `push`, `status`, `diff`, `switch`, `rev-list`, `log`, and `merge-base` use Git for unsupported options or repository layouts.

## Benchmarks

The [benchmark](bench/bench.py) compared Source 0.2.1 with Apple Git 2.54.0 on `facebook/react` at `d1a08db8453d` with 7,312 tracked files. The Apple M5 ran macOS 27.3 arm64 on APFS.

| Tool | Single HEAD (s) | vs Git | Disk (MiB) | 8-worker swarm (s) | Swarm vs Git |
| --- | ---: | ---: | ---: | ---: | ---: |
| `src` | 0.182 | 6.05x | 2.92 | 1.730 | 15.58x |
| `git-cow` | 0.358 | 3.08x | 3.46 | 3.100 | 8.70x |
| `src --verify=hash` | 0.962 | 1.15x | 2.93 | 7.029 | 3.83x |
| `git-coworktree` | 1.081 | 1.02x | 3.45 | 7.306 | 3.69x |
| `git` | 1.104 | 1.00x | 66.00 | 26.954 | 1.00x |
| `git-twig` | 1.977 | 0.56x | 3.50 | 12.872 | 2.09x |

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

See the [benchmark guide](bench/README.md) for all 27 native results, comparison commands, and pinned competitors.

## Coding agents

Give each agent its own branch and worktree. Use `src add --no-include` to start without ignored files. For automatic setup, use the [worktree hook scripts](contrib/worktree-hooks/README.md) or the [Git PATH wrapper](contrib/git-wrapper/README.md).

## Development

Source uses C23 and system libraries. Run `make` at the repository root to build `bin/src`, `bin/src-sync`, and `bin/src-net`. Run `make size` and `make test` before you submit a pull request.

[Report a security issue privately](https://github.com/arcadia-eng/source/security/advisories/new) | [MIT license](LICENSE)
