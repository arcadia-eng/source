# Git PATH wrapper

Put this directory first on `PATH` to route supported Git commands through Arcadia Source automatically. The [wrapper script](git) forwards leading `-C <dir>` options, routes compatible commands to `src`, and passes unsupported options, global flags, and help requests directly to the next `git` executable on `PATH`.

## Routed commands

- **Worktree and staging mappings:** `git worktree add` routes to `src add` (preserving Git output streams and skipping `.sourceinclude` caches), and `git add` with paths or staging flags routes to `src stage`.
- **Native Git commands:** `clone`, `fetch`, `push`, `ls-remote`, `for-each-ref`, `switch`, `status` (short and porcelain forms), `diff`, `diff-tree`, `ls-files`, `rev-list`, `log`, `merge-base`, `rev-parse`, `symbolic-ref`, `show-ref`, `check-ref-format`, `commit`, `update-ref`, `reset`, `restore`, `rm`, `mv`, `clean`, `check-ignore`, `config`, `hash-object`, `write-tree`, `commit-tree`, `read-tree`, `diff-index`, `cat-file`, `show`, `branch`, `tag`, and `ls-tree`.
- **Parity guards:** Forms whose default output differs from Git (such as bare `git status` long output or interactive `git add -p`) bypass Source or fall back to Git with `SOURCE_GIT_WRAPPER_ACTIVE=1` set to prevent recursion.

Keep the wrapper off `PATH` for parity checks and [benchmarks](../../bench/README.md). To bypass it once, set `SOURCE_GIT_WRAPPER_ACTIVE=1`.
