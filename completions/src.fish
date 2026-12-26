function __src_subcommand
    set -l words (commandline -opc)
    set -e words[1]
    while test (count $words) -ge 2; and test "$words[1]" = -C
        set -e words[1..2]
    end
    if test (count $words) -eq 0
        test (count $argv) -eq 0
    else
        contains -- "$words[1]" $argv
    end
end

function __src_needs_action
    set -l words (commandline -opc)
    set -e words[1]
    while test (count $words) -ge 2; and test "$words[1]" = -C
        set -e words[1..2]
    end
    test (count $words) -eq 1; and test "$words[1]" = "$argv[1]"
end

for name in src git-src
    complete -c $name -n __src_subcommand -f -a 'add list remove prune lock unlock move repair doctor include dedupe gc attic clone fetch push status diff switch rev-list log merge-base lane help version'
    complete -c $name -n __src_subcommand -s C -x -a '(__fish_complete_directories)'
    complete -c $name -n __src_subcommand -s h -l help
    complete -c $name -n __src_subcommand -s V -l version
    complete -c $name -n '__src_subcommand add' -s b -x
    complete -c $name -n '__src_subcommand add' -s B -x
    complete -c $name -n '__src_subcommand add' -s f
    complete -c $name -n '__src_subcommand add' -o ff
    complete -c $name -n '__src_subcommand add' -l force
    complete -c $name -n '__src_subcommand add' -s d
    complete -c $name -n '__src_subcommand add' -l detach
    complete -c $name -n '__src_subcommand add' -s q
    complete -c $name -n '__src_subcommand add' -l quiet
    complete -c $name -n '__src_subcommand add' -l checkout
    complete -c $name -n '__src_subcommand add' -l no-checkout
    complete -c $name -n '__src_subcommand add' -l lock
    complete -c $name -n '__src_subcommand add' -l reason -x
    complete -c $name -n '__src_subcommand add' -l orphan
    complete -c $name -n '__src_subcommand add' -l track
    complete -c $name -n '__src_subcommand add' -l no-track
    complete -c $name -n '__src_subcommand add' -l guess-remote
    complete -c $name -n '__src_subcommand add' -l no-guess-remote
    complete -c $name -n '__src_subcommand add' -l relative-paths
    complete -c $name -n '__src_subcommand add' -l no-relative-paths
    complete -c $name -n '__src_subcommand add' -l include
    complete -c $name -n '__src_subcommand add' -l no-include
    complete -c $name -n '__src_subcommand add' -l json
    complete -c $name -n '__src_subcommand add' -l verify -x -a 'stat hash'
    complete -c $name -n '__src_subcommand add' -l index-version -x -a '2 3 4'
    complete -c $name -n '__src_subcommand add' -l require-cow
    complete -c $name -n '__src_subcommand list' -l porcelain
    complete -c $name -n '__src_subcommand list' -s z
    complete -c $name -n '__src_subcommand list' -s v
    complete -c $name -n '__src_subcommand list' -l verbose
    complete -c $name -n '__src_subcommand list' -l expire -x
    complete -c $name -n '__src_subcommand lock' -l reason -x
    complete -c $name -n '__src_subcommand move' -s f
    complete -c $name -n '__src_subcommand move' -l force
    complete -c $name -n '__src_subcommand remove' -s f
    complete -c $name -n '__src_subcommand remove' -l force
    complete -c $name -n '__src_subcommand prune' -s n
    complete -c $name -n '__src_subcommand prune' -l dry-run
    complete -c $name -n '__src_subcommand prune' -s v
    complete -c $name -n '__src_subcommand prune' -l verbose
    complete -c $name -n '__src_subcommand prune' -l expire -x
    complete -c $name -n '__src_subcommand doctor' -l json
    complete -c $name -n '__src_subcommand doctor' -s h -l help
    complete -c $name -n '__src_subcommand include' -l json
    complete -c $name -n '__src_subcommand include' -s h -l help
    complete -c $name -n '__src_subcommand dedupe' -l apply
    complete -c $name -n '__src_subcommand dedupe' -l json
    complete -c $name -n '__src_subcommand dedupe' -s q
    complete -c $name -n '__src_subcommand dedupe' -l quiet
    complete -c $name -n '__src_subcommand dedupe' -s h -l help
    complete -c $name -n '__src_subcommand gc' -s n -l dry-run
    complete -c $name -n '__src_subcommand gc' -l older-than -x -a '0 1h 6h 12h 24h 7d'
    complete -c $name -n '__src_subcommand gc' -l attic
    complete -c $name -n '__src_subcommand gc' -l json
    complete -c $name -n '__src_subcommand gc' -s h -l help
    complete -c $name -n '__src_needs_action attic' -f -a 'list restore drop'
    complete -c $name -n '__src_subcommand attic' -l json
    complete -c $name -n '__src_subcommand attic' -s h -l help
    complete -c $name -n '__src_subcommand repair' -l relative-paths
    complete -c $name -n '__src_subcommand repair' -l no-relative-paths
    complete -c $name -n '__src_subcommand clone fetch push' -s q -l quiet
    complete -c $name -n '__src_subcommand clone fetch push' -l json
    complete -c $name -n '__src_subcommand clone' -l bare
    complete -c $name -n '__src_subcommand clone' -s n -l no-checkout
    complete -c $name -n '__src_subcommand clone' -l single-branch
    complete -c $name -n '__src_subcommand clone' -s b -l branch -x
    complete -c $name -n '__src_subcommand fetch' -l tags
    complete -c $name -n '__src_subcommand fetch' -l no-tags
    complete -c $name -n '__src_subcommand fetch' -l no-write-fetch-head
    complete -c $name -n '__src_subcommand push' -s n -l dry-run
    complete -c $name -n '__src_subcommand push' -s u -l set-upstream
    complete -c $name -n '__src_subcommand push' -l delete
    complete -c $name -n '__src_subcommand push' -l atomic
    complete -c $name -n '__src_subcommand push' -s f -l force
    complete -c $name -n '__src_subcommand push' -l force-with-lease
    complete -c $name -n '__src_subcommand status' -s s
    complete -c $name -n '__src_subcommand status' -l short
    complete -c $name -n '__src_subcommand status' -l porcelain
    complete -c $name -n '__src_subcommand status' -s u
    complete -c $name -n '__src_subcommand status' -o uno
    complete -c $name -n '__src_subcommand status' -o unormal
    complete -c $name -n '__src_subcommand status' -o uall
    complete -c $name -n '__src_subcommand status' -l json
    complete -c $name -n '__src_subcommand diff' -l stat
    complete -c $name -n '__src_subcommand diff' -l name-only
    complete -c $name -n '__src_subcommand switch' -s q
    complete -c $name -n '__src_subcommand switch' -l quiet
    complete -c $name -n '__src_subcommand switch' -l json
    complete -c $name -n '__src_subcommand switch' -s c -x
    complete -c $name -n '__src_subcommand switch' -s C -x
    complete -c $name -n '__src_subcommand switch' -s d
    complete -c $name -n '__src_subcommand switch' -l detach
    complete -c $name -n '__src_subcommand switch' -s f
    complete -c $name -n '__src_subcommand switch' -l force
    complete -c $name -n '__src_subcommand rev-list' -l count
    complete -c $name -n '__src_subcommand rev-list' -l first-parent
    complete -c $name -n '__src_subcommand rev-list' -l reverse
    complete -c $name -n '__src_subcommand rev-list' -l not
    complete -c $name -n '__src_subcommand rev-list' -s n -x
    complete -c $name -n '__src_subcommand rev-list' -l max-count -x
    complete -c $name -n '__src_subcommand log' -l oneline
    complete -c $name -n '__src_subcommand log' -l format -x -a 'raw'
    complete -c $name -n '__src_subcommand log' -s z
    complete -c $name -n '__src_subcommand log' -l first-parent
    complete -c $name -n '__src_subcommand log' -l reverse
    complete -c $name -n '__src_subcommand log' -l not
    complete -c $name -n '__src_subcommand log' -s n -x
    complete -c $name -n '__src_subcommand log' -l max-count -x
    complete -c $name -n '__src_subcommand log' -l max-age -x
    complete -c $name -n '__src_subcommand log' -l min-age -x
    complete -c $name -n '__src_subcommand log' -l upstream -x
    complete -c $name -n '__src_subcommand merge-base' -l is-ancestor
    complete -c $name -n '__src_needs_action lane' -f -a 'snapshot'
    complete -c $name -n '__src_subcommand lane' -l base -x
    complete -c $name -n '__src_subcommand lane' -l json
end
