_src_complete() {
    local cur="${COMP_WORDS[COMP_CWORD]}" prev="${COMP_WORDS[COMP_CWORD-1]}" i=1 options prefix=
    COMPREPLY=()
    while (( i < COMP_CWORD )) && [[ "${COMP_WORDS[i]}" == -C ]]; do
        (( i += 2 ))
    done
    if (( i > COMP_CWORD )); then
        local dir
        while IFS= read -r dir; do
            COMPREPLY+=("$dir/")
        done < <(compgen -d -- "$cur")
        return 0
    elif (( i == COMP_CWORD )); then
        options='-C -h --help -V --version add list remove prune lock unlock move repair doctor include dedupe gc attic clone fetch push ls-remote for-each-ref status diff diff-tree ls-files switch rev-list log merge-base rev-parse symbolic-ref show-ref check-ref-format cat-file show branch tag ls-tree stage commit update-ref reset restore rm mv clean batch check-ignore config hash-object write-tree commit-tree read-tree diff-index lane help version'
    else
        case "$prev" in
            --verify) options='stat hash' ;;
            --index-version) options='2 3 4' ;;
            --older-than) options='0 1h 6h 12h 24h 7d' ;;
            --filter) options='blob:none tree:0' ;;
            =) case "${COMP_WORDS[COMP_CWORD-2]}" in
                   --verify) options='stat hash' ;;
                   --index-version) options='2 3 4' ;;
                   --older-than) options='0 1h 6h 12h 24h 7d' ;;
                   --porcelain) options='v1 v2' ;;
                   --untracked-files) options='no normal all' ;;
                   --sort) options='refname -refname' ;;
                   --pathspec-from-file) options='-' ;;
                   --filter) options='blob:none tree:0' ;;
               esac ;;
            *) case "$cur" in
                   --verify=*) prefix=--verify=; options='stat hash' ;;
                   --index-version=*) prefix=--index-version=; options='2 3 4' ;;
                   --older-than=*) prefix=--older-than=; options='0 1h 6h 12h 24h 7d' ;;
                   --porcelain=*) prefix=--porcelain=; options='v1 v2' ;;
                   --untracked-files=*) prefix=--untracked-files=; options='no normal all' ;;
                   --sort=*) prefix=--sort=; options='refname -refname' ;;
                   --pathspec-from-file=*) prefix=--pathspec-from-file=; options='-' ;;
                   --filter=*) prefix=--filter=; options='blob:none tree:0' ;;
                   -*) case "${COMP_WORDS[i]}" in
                           add) options='-b -B -f -ff --force -d --detach -q --quiet --checkout --no-checkout --lock --reason --orphan --track --no-track --guess-remote --no-guess-remote --relative-paths --no-relative-paths --include --no-include --json --verify --index-version --require-cow' ;;
                           list) options='--porcelain -z -v --verbose --expire' ;;
                           lock) options='--reason' ;;
                           move) options='-f --force' ;;
                           remove) options='-f --force' ;;
                           prune) options='-n --dry-run -v --verbose --expire' ;;
                           doctor) options='--json -h --help' ;;
                           include) options='--json -h --help' ;;
                           dedupe) options='--apply --json -q --quiet -h --help' ;;
                           gc) options='--dry-run -n --older-than --attic --json -h --help' ;;
                           attic) options='--json -h --help' ;;
                           repair) options='--relative-paths --no-relative-paths' ;;
                           clone) options='-q --quiet --bare -n --no-checkout --single-branch -b --branch -o --origin --depth= --filter= --json' ;;
                           fetch) options='-q --quiet -p --prune -P --prune-tags -f --force --all --tags --no-tags --depth= --unshallow --no-recurse-submodules --refmap= --no-write-fetch-head --json' ;;
                           push) options='-q --quiet -n --dry-run -u --set-upstream -d --delete --all --tags --porcelain --atomic -f --force --force-with-lease --json' ;;
                           ls-remote) options='-q --quiet -h --heads -t --tags --refs --symref --exit-code' ;;
                           for-each-ref) options='--format= --count= --sort=refname --sort=-refname' ;;
                           status) options='-s --short --porcelain --porcelain=v1 --porcelain=v2 -b --branch -z --no-renames -u -uno -unormal -uall --untracked-files=no --untracked-files=normal --untracked-files=all --json' ;;
                           diff) options='--cached --staged --stat --numstat --name-only --name-status --quiet -z --no-ext-diff --no-textconv --no-renames --no-color --relative --ignore-submodules=dirty --diff-filter=' ;;
                           diff-tree) options='-r -t --raw --no-commit-id --root -p -u --patch --stat --numstat --name-only --name-status --quiet --exit-code -z --no-ext-diff --no-textconv --no-renames --no-color --color=never --relative --ignore-submodules=dirty --diff-filter=' ;;
                           ls-files) options='-c --cached -s --stage --full-name --error-unmatch -z' ;;
                           switch) options='-q --quiet --json -c --create -C --force-create -d --detach -f --force --no-guess --no-recurse-submodules' ;;
                           rev-list) options='--count --first-parent --merges --no-merges --reverse --not -n --max-count= --author= --grep= --since= --until=' ;;
                           log) options='--oneline --format= --pretty= -z --first-parent --merges --no-merges --reverse --not -n --max-count= --max-age= --min-age= --author= --grep= --since= --until= --upstream=' ;;
                           merge-base) options='--is-ancestor --all' ;;
                           rev-parse) options='--verify -q --quiet --short --end-of-options --show-toplevel --git-dir --git-common-dir --is-inside-work-tree --is-bare-repository --abbrev-ref --symbolic-full-name' ;;
                           symbolic-ref) options='-q --quiet --short' ;;
                           show-ref) options='--verify -q --quiet' ;;
                           check-ref-format) options='--branch --allow-onelevel --normalize' ;;
                           cat-file) options='-t -s -e -p --batch --batch-check' ;;
                           show) options='-s --no-patch' ;;
                           branch) options='--show-current' ;;
                           ls-tree) options='-r -d -t --name-only' ;;
                           stage) options='-A --all -u --update -f --force --pathspec-from-file=- --pathspec-file-nul --json' ;;
                           commit) options='-m -F -q --quiet --amend --allow-empty --allow-empty-message --no-verify --author= --date= --tree-only --from --ref --put --mode --rm --json' ;;
                           update-ref) options='-d -m --stdin -z --no-deref --create-reflog --json' ;;
                           reset) options='-q --quiet --soft --mixed --hard --json' ;;
                           restore) options='-S --staged -W --worktree -s --source --json' ;;
                           rm) options='-n --dry-run -f --force -q --quiet -r --cached --ignore-unmatch --json' ;;
                           mv) options='-n --dry-run -f --force -k -v --verbose --json' ;;
                           clean) options='-n --dry-run -f --force -q --quiet -d -x -X --json' ;;
                           check-ignore) options='-q --quiet -v --verbose -n --non-matching -z --stdin --no-index --json' ;;
                           config) options='--local --global --system --get --get-all --bool --path -l --list -z --json' ;;
                           hash-object) options='-w -t --stdin --literally --no-filters' ;;
                           write-tree) options='--missing-ok --prefix=' ;;
                           commit-tree) options='-p -m -F' ;;
                           read-tree) options='--empty' ;;
                           diff-index) options='--cached --name-only --name-status --raw --no-renames -z --quiet' ;;
                           lane) options='--base --json' ;;
                       esac ;;
                   *) if [[ "${COMP_WORDS[i]}" == attic ]] && (( COMP_CWORD == i + 1 )); then
                          options='list restore drop'
                      elif [[ "${COMP_WORDS[i]}" == lane ]] && (( COMP_CWORD == i + 1 )); then
                          options='snapshot'
                      fi ;;
               esac ;;
        esac
    fi
    local candidate
    for candidate in $options; do
        [[ $prefix$candidate == "$cur"* ]] && COMPREPLY+=("$prefix$candidate")
    done
    return 0
}
complete -o default -F _src_complete src git-src
