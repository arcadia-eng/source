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
        options='-C -h --help -V --version add list remove prune lock unlock move repair doctor include dedupe gc attic clone fetch push status diff switch rev-list log merge-base lane help version'
    else
        case "$prev" in
            --verify) options='stat hash' ;;
            --index-version) options='2 3 4' ;;
            --older-than) options='0 1h 6h 12h 24h 7d' ;;
            =) case "${COMP_WORDS[COMP_CWORD-2]}" in
                   --verify) options='stat hash' ;;
                   --index-version) options='2 3 4' ;;
                   --older-than) options='0 1h 6h 12h 24h 7d' ;;
               esac ;;
            *) case "$cur" in
                   --verify=*) prefix=--verify=; options='stat hash' ;;
                   --index-version=*) prefix=--index-version=; options='2 3 4' ;;
                   --older-than=*) prefix=--older-than=; options='0 1h 6h 12h 24h 7d' ;;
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
                           clone) options='-q --quiet --bare -n --no-checkout --single-branch -b --branch --json' ;;
                           fetch) options='-q --quiet --tags --no-tags --no-write-fetch-head --json' ;;
                           push) options='-q --quiet -n --dry-run -u --set-upstream --delete --atomic -f --force --force-with-lease --json' ;;
                           status) options='-s --short --porcelain --porcelain=v1 -u -uno -unormal -uall --json' ;;
                           diff) options='--stat --name-only' ;;
                           switch) options='-q --quiet --json -c -C -d --detach -f --force' ;;
                           rev-list) options='--count --first-parent --reverse --not -n --max-count=' ;;
                           log) options='--oneline --format=raw -z --first-parent --reverse --not -n --max-count= --max-age= --min-age= --upstream=' ;;
                           merge-base) options='--is-ancestor' ;;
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
