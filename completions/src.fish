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
    complete -c $name -n __src_subcommand -f -a 'add list remove prune lock unlock move repair doctor include dedupe gc attic clone fetch push ls-remote for-each-ref status diff diff-tree ls-files switch rev-list log merge-base rev-parse symbolic-ref show-ref check-ref-format cat-file show branch tag ls-tree stage commit update-ref reset restore rm mv clean batch check-ignore config hash-object write-tree commit-tree read-tree diff-index lane help version'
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
    complete -c $name -n '__src_subcommand ls-remote' -s q -l quiet -s h -l heads -s t -l tags -l refs -l symref -l exit-code
    complete -c $name -n '__src_subcommand for-each-ref' -l format -l count -x
    complete -c $name -n '__src_subcommand for-each-ref' -l sort -x -a 'refname -refname'
    complete -c $name -n '__src_subcommand status' -s s -l short -s b -l branch -s u -o uno -o unormal -o uall -l json
    complete -c $name -n '__src_subcommand status' -l porcelain -a 'v1 v2'
    complete -c $name -n '__src_subcommand status' -l untracked-files -a 'no normal all'
    complete -c $name -n '__src_subcommand status diff diff-tree diff-index' -l no-renames
    complete -c $name -n '__src_subcommand status diff diff-tree diff-index ls-files' -s z
    complete -c $name -n '__src_subcommand diff diff-tree diff-index' -l name-only -l name-status -l quiet
    complete -c $name -n '__src_subcommand diff diff-tree' -l stat -l numstat -s p -l patch -l no-ext-diff -l no-textconv -l no-color -l relative
    complete -c $name -n '__src_subcommand diff diff-tree' -l color -x -a never
    complete -c $name -n '__src_subcommand diff diff-tree' -l ignore-submodules -x -a dirty
    complete -c $name -n '__src_subcommand diff diff-tree' -l diff-filter -x
    complete -c $name -n '__src_subcommand diff' -l cached -l staged
    complete -c $name -n '__src_subcommand diff-tree' -s r -s t -s u -l raw -l no-commit-id -l root -l exit-code
    complete -c $name -n '__src_subcommand ls-files' -s c -l cached -s s -l stage -l full-name -l error-unmatch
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
    complete -c $name -n '__src_subcommand rev-parse' -l verify -s q -l quiet -l short -l end-of-options -l show-toplevel -l git-dir -l git-common-dir -l is-inside-work-tree -l is-bare-repository -l abbrev-ref -l symbolic-full-name
    complete -c $name -n '__src_subcommand symbolic-ref' -s q -l quiet -l short
    complete -c $name -n '__src_subcommand show-ref' -l verify -s q -l quiet
    complete -c $name -n '__src_subcommand check-ref-format' -l branch -l allow-onelevel -l normalize
    complete -c $name -n '__src_subcommand cat-file' -s t -s s -s e -s p -l batch -l batch-check
    complete -c $name -n '__src_subcommand show' -s s -l no-patch
    complete -c $name -n '__src_subcommand branch' -l show-current
    complete -c $name -n '__src_subcommand ls-tree' -s r -s d -s t -l name-only
    complete -c $name -n '__src_subcommand stage commit update-ref reset restore rm mv clean check-ignore config' -l json
    complete -c $name -n '__src_subcommand stage' -s A -l all -s u -l update -l pathspec-file-nul
    complete -c $name -n '__src_subcommand stage' -l pathspec-from-file -x -a '-'
    complete -c $name -n '__src_subcommand stage rm mv clean' -s f -l force
    complete -c $name -n '__src_subcommand commit reset rm clean check-ignore' -s q -l quiet
    complete -c $name -n '__src_subcommand commit' -l amend -l allow-empty -l allow-empty-message -l no-verify -l tree-only
    complete -c $name -n '__src_subcommand commit' -l author -l date -l from -l ref -l put -l mode -l rm -x
    complete -c $name -n '__src_subcommand commit commit-tree' -s F -r
    complete -c $name -n '__src_subcommand commit commit-tree update-ref' -s m -x
    complete -c $name -n '__src_subcommand update-ref' -s d -l no-deref -l create-reflog
    complete -c $name -n '__src_subcommand update-ref check-ignore hash-object' -l stdin
    complete -c $name -n '__src_subcommand update-ref check-ignore config' -s z
    complete -c $name -n '__src_subcommand reset' -l soft -l mixed -l hard
    complete -c $name -n '__src_subcommand restore' -s S -l staged -s W -l worktree
    complete -c $name -n '__src_subcommand restore' -s s -l source -x
    complete -c $name -n '__src_subcommand rm mv clean' -s n -l dry-run
    complete -c $name -n '__src_subcommand rm' -s r -l cached -l ignore-unmatch
    complete -c $name -n '__src_subcommand mv' -s k -s v -l verbose
    complete -c $name -n '__src_subcommand clean' -s d -s x -s X
    complete -c $name -n '__src_subcommand check-ignore' -s v -l verbose -s n -l non-matching -l no-index
    complete -c $name -n '__src_subcommand config' -l local -l global -l system -l get -l get-all -l bool -l path -s l -l list
    complete -c $name -n '__src_subcommand hash-object' -s w -l literally -l no-filters
    complete -c $name -n '__src_subcommand hash-object' -s t -x -a 'blob tree commit tag'
    complete -c $name -n '__src_subcommand write-tree' -l missing-ok
    complete -c $name -n '__src_subcommand write-tree' -l prefix -x
    complete -c $name -n '__src_subcommand commit-tree' -s p -x
    complete -c $name -n '__src_subcommand read-tree' -l empty
    complete -c $name -n '__src_subcommand diff-index' -l cached -l raw
    complete -c $name -n '__src_needs_action lane' -f -a 'snapshot'
    complete -c $name -n '__src_subcommand lane' -l base -x
    complete -c $name -n '__src_subcommand lane' -l json
end
