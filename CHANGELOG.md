# Changelog

## 0.3.0

Arcadia Source 0.3.0 adds native `src fetch`, `src status`, `src diff`, and `src switch` in the companion `src-sync` binary and ships Debian 12 compatible Linux binaries (`GLIBC <= 2.34`).

### Highlights

- Add `src fetch` with persistent HTTPS `stateless-connect` and OpenSSH `ControlMaster`, narrow Protocol v2 `ls-refs`, native ref and object checks, and shared single-flight `flock` request coalescing across worktrees.
- Add resident `src status` and `src diff` backed by FSEvents on macOS and inotify on Linux, plus native Myers unified diff rendering in `src-sync`.
- Add `src switch` with changed-only two-tree diffing, copy-on-write file materialization, in-place index patching, and parallel staging.
- Add `checkout.head` and `checkout.algorithm` to `src add --json` output when `HEAD` resolves to a valid commit.
- Shrink the `source-worktree.lock` critical section and wait while lock holders make progress under multi-worker load.
- Rename the tool, binary, formula, man page, shell completions, and 25-page documentation set to Arcadia Source (`src` and `src-sync`).
- Build Linux release archives in Debian 12 (`glibc <= 2.36`, verified `<= GLIBC_2.34`) while keeping both stripped binaries under 153,600 bytes across macOS and Linux.

### Benchmarks

Measured on macOS 27.3 arm64 APFS (Apple Git 2.54.0, 5 interleaved trials, `git fsck --full --strict` passed) on a shallow copy of an internal 19,382-file monorepo at commit `39a41d18bcd3` using Source revision `b56db15a9b3e` (`bin/src` 139,872 bytes, `bin/src-sync` 124,248 bytes). See [docs/benchmarks.md](https://github.com/arcadia-eng/source/blob/v0.3.0/docs/benchmarks.md) for the full protocol, p95 values, and `facebook/react` competitor comparisons.

| Operation | Git median | Source median | Git/Source |
| --- | ---: | ---: | ---: |
| `add HEAD x1` | 1735.9 ms | 574.1 ms | 3.02x |
| `add HEAD x10` | 11902.3 ms | 6440.8 ms | 1.85x |
| `status --porcelain` (clean) | 104.1 ms | 30.5 ms | 3.41x |
| `status --porcelain` (dirty) | 90.3 ms | 12.1 ms | 7.44x |
| `diff` (clean) | 36.0 ms | 13.6 ms | 2.65x |
| `diff` (dirty) | 43.0 ms | 16.1 ms | 2.68x |
| `diff --name-only` (clean) | 35.8 ms | 11.9 ms | 3.00x |
| `diff --name-only` (dirty) | 44.1 ms | 19.0 ms | 2.32x |
| `switch` (20 files) | 57.8 ms | 25.0 ms | 2.32x |
| `switch` (200 files) | 104.5 ms | 65.5 ms | 1.60x |
| `fetch main x1` (warm SSH) | 1856.8 ms | 566.6 ms | 3.28x |
| `fetch main x10` (warm SSH, 45/50 shared) | 1975.4 ms | 527.3 ms | 3.75x |
| `fetch main x1` (warm HTTPS vs cold SSH) | 2273.0 ms | 214.6 ms | 10.59x (2.87x vs HTTPS) |
| `fetch main x10` (warm HTTPS vs cold SSH, 44/50 shared) | 2411.0 ms | 237.5 ms | 10.15x (3.14x vs HTTPS) |

Prebuilt archives cover macOS and Linux on Arm64 and x86-64. Verify downloads against `SHA256SUMS`.

## 0.2.2

- Reduce registration scans and `realpath` calls in repositories with hundreds of worktrees.
- Record lock holder details in `source-worktree.lock`. On timeout, report the holder PID, status, and lock path.
- Prune expired `initializing` locks only when the worktree directory is missing. Keep user locks.

## 0.2.1

Source 0.2.1 improves worktree creation on APFS and protects concurrent changes.

- Limit concurrent APFS clones and read file names and metadata in one pass.
- Check source files again before use and remove clones that fail verification.
- Protect branch updates and worktree registration when other processes change the repository.
- Preserve concurrent changes if checkout fails, report the first worker error, and honor cancellation during checkout.
- Use hardware SHA-1 instructions on supported Arm processors while keeping collision detection enabled.
- Leave unrelated worktrees intact when benchmarks run in an existing checkout.

## 0.2.0

Source 0.2.0 adds tools to reclaim space and recover work from old checkouts.

- Run `src dedupe` to find identical tracked files that can share disk blocks. Add `--apply` to deduplicate them.
- Preview cleanup with `src gc --dry-run`. Source keeps dirty and unmerged worktrees by default.
- Use `src gc --attic` to save eligible changes before removal. List snapshots with `src attic list` and recover one with `src attic restore <id>`. Ignored files are not included.
- Protect nested checkouts, branches without a first commit and active branches on case-insensitive disks.
- Preserve file contents when a donor has local Git filters. Avoid a second branch reset when checkout fails.
- Verify large snapshots without rescanning the file list for each entry.

Source builds now use C23. Prebuilt archives cover macOS and Linux on Arm64 and x86-64. Verify downloads against `SHA256SUMS`.

## 0.1.0

Initial release.

- Create linked worktrees with APFS clones or Linux XFS and Btrfs reflinks. Fall back to Git when needed, or require CoW with `--require-cow`.
- Verify donor files with index stat metadata or content hashing. Write a Git index with cache-tree data on the native path.
- Reuse ignored caches from `.sourceinclude` or `.worktreeinclude` with configuration and per-command opt-outs.
- Inspect filesystem support with `src doctor` and use standard Git worktree commands for listing, locking, moving and removal.
- Install through Homebrew, Nix or a verified release tarball, or build from source. Optional worktree lifecycle hook scripts and a Git PATH wrapper are included in the repository.
