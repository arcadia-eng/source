#ifdef __linux__
#define _GNU_SOURCE
#else
#include <mach-o/dyld.h>
#endif
#include "source.h"
#include "util.h"
#include "dedupe.h"
#include "gc.h"
#include "show.h"
#include "worktree.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static SOURCE_COLD void print_usage(void) {
    puts(
        "Run Arcadia Source as 'src' or 'arcadia source'. Bash and zsh have a 'source' builtin.\n"
        "usage: src [-C <dir>] <cmd> [args]\n"
        "add|list|lock|unlock|move|remove|repair|prune|clone|fetch|push|ls-remote|switch|status|diff|diff-tree|ls-files|include|doctor|dedupe|gc|attic\n"
        "add: --verify=stat|hash --[no-]include --require-cow --index-version=2|3|4 --json\n"
        "dedupe: --apply --json -q\n"
        "gc: -n --dry-run --older-than <dur> --attic --json | attic: list|restore|drop"
    );
}

static SOURCE_COLD bool opt_val(char ***arg, const char *name, const char **out) {
    const char *a = **arg;
    while (*name != '\0') {
        if (*a++ != *name++) {
            return false;
        }
    }
    if (*a == '=') {
        *out = a + 1;
    } else if (*a == '\0') {
        (*arg)++;
        *out = **arg;
    } else {
        return false;
    }
    return true;
}

static SOURCE_COLD int delegate_cli_add(const source_add_opts *o, char **rest, const char *reason) {
    bool require_cow = o->require_cow;
    bool json_out = o->json_output;
    for (; *rest; rest++) {
        int si = source_word_index(*rest, "--\0--require-cow\0--json\0");
        if (si == 0) {
            break;
        }
        if (si == 1) {
            require_cow = true;
        } else if (si == 2) {
            json_out = true;
        }
    }
    if (require_cow) {
        return source_refuse_require_cow(json_out, reason);
    }
    source_exec_git_worktree(o->orig_argc, o->orig_argv);
}

static SOURCE_COLD int parse_and_run_add(int argc, char **argv) {
    source_add_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.orig_argc = argc;
    opts.orig_argv = argv;

    bool end_of_opts = false;
    unsigned bmask = 0;
    const char *bad_opt = NULL;

    for (char **arg = argv + 2; *arg; arg++) {
        const char *a = *arg;
        bad_opt = a;
        if (!end_of_opts && a[0] == '-' && a[1] != '\0') {
            if (a[1] == '-' && a[2] == '\0') {
                end_of_opts = true;
                continue;
            }
            if (a[1] != '-') {
                for (size_t j = 1; a[j] != '\0'; j++) {
                    char c = a[j];
                    if (c == 'f') {
                        opts.force++;
                    } else if (c == 'd') {
                        opts.detach = true;
                    } else if (c == 'q') {
                        opts.quiet = true;
                    } else if (c == 'b' || c == 'B') {
                        bmask |= c == 'B' ? 2u : 1u;
                        opts.force_branch = c == 'B';
                        opts.new_branch = a[j + 1] != '\0' ? a + j + 1 : *++arg;
                        if (opts.new_branch == NULL) {
                            goto bad129;
                        }
                        break;
                    } else {
                    delegate_flag:
                        return delegate_cli_add(&opts, arg + 1, "flag_delegated");
                    }
                }
                continue;
            }
            static const char k_bool_names[] =
                "force\0detach\0quiet\0lock\0orphan\0require-cow\0json\0"
                "checkout\0track\0guess-remote\0relative-paths\0include\0";
            static const uint8_t k_val_off[11] = {
                (uint8_t)offsetof(source_add_opts, detach),
                (uint8_t)offsetof(source_add_opts, quiet),
                (uint8_t)offsetof(source_add_opts, lock),
                (uint8_t)offsetof(source_add_opts, orphan),
                (uint8_t)offsetof(source_add_opts, require_cow),
                (uint8_t)offsetof(source_add_opts, json_output),
                (uint8_t)offsetof(source_add_opts, no_checkout),
                (uint8_t)offsetof(source_add_opts, tracking_explicit),
                (uint8_t)offsetof(source_add_opts, tracking_explicit),
                (uint8_t)offsetof(source_add_opts, relative_paths_value),
                (uint8_t)offsetof(source_add_opts, include_ignored)
            };
            _Static_assert(offsetof(source_add_opts, relative_paths_explicit) + 1 == offsetof(source_add_opts, relative_paths_value), "layout");
            _Static_assert(offsetof(source_add_opts, include_explicit) + 1 == offsetof(source_add_opts, include_ignored), "layout");
            bool neg = strncmp(a + 2, "no-", 3) == 0;
            int bi = source_word_index(a + (neg ? 5 : 2), k_bool_names);
            if (bi >= 0 && (!neg || bi >= 7)) {
                if (bi == 0) {
                    opts.force++;
                } else {
                    bool *slot = (bool *)((char *)&opts + k_val_off[bi - 1]);
                    *slot = bi == 7 ? neg : bi == 8 || bi == 9 || !neg;
                    if (bi >= 10) {
                        slot[-1] = true;
                    }
                }
                continue;
            }
            static const char *const k_val_opts[3] = {"--reason", "--verify", "--index-version"};
            for (int k = 0;; k++) {
                if (k == 3) {
                    goto delegate_flag;
                }
                const char *v = NULL;
                if (!opt_val(&arg, k_val_opts[k], &v)) {
                    continue;
                }
                if (v == NULL) {
                    goto bad129;
                }
                if (k == 0) {
                    opts.lock_reason = v;
                } else if (k == 1) {
                    int vm = source_word_index(v, "stat\0hash\0");
                    if (vm < 0) {
                            goto bad129;
                    }
                    opts.verify_mode = (source_verify_mode)vm;
                } else {
                    if ((unsigned)(v[0] - '2') > 2u || v[1] != '\0') {
                            goto bad129;
                    }
                    opts.index_version_override = v[0] - '0';
                }
                break;
            }
            continue;
        }
        if (opts.dest_path == NULL) {
            opts.dest_path = a;
        } else if (opts.commit_ish == NULL) {
            opts.commit_ish = a;
        } else {
            goto delegate_flag;
        }
    }

    const char *emsg = (bmask == 3u || (opts.detach && opts.new_branch != NULL))
        ? "options '-b', '-B', and '--detach' cannot be used together"
        : (opts.lock_reason != NULL && !opts.lock ? "the option '--reason' requires '--lock'" : NULL);
    if (emsg != NULL) {
        return source_error(false, emsg, 128);
    }
    if (opts.dest_path == NULL) {
        return delegate_cli_add(&opts, argv + argc, "missing_path");
    }
    return source_cmd_add(&opts);
bad129: {
    static char eb[256];
    snprintf(eb, sizeof(eb), "invalid value for '%s'", bad_opt);
    return source_error(false, eb, 129);
}
}

static int run_local(int ci, int argc, char **argv);

SOURCE_COLD int main(int argc, char **argv) {
    for (int fd = 0; fd < 3; fd++) {
        if (fcntl(fd, F_GETFD) < 0 && open("/dev/null", O_RDWR) != fd) {
            return 128;
        }
    }
    int cmd = 1;
    while (cmd < argc && !strncmp(argv[cmd], "-C", 2)) {
        cmd += argv[cmd][2] ? 1 : 2;
    }
    int ci = cmd < argc ? source_word_index(argv[cmd],
        "-h\0--help\0help\0-V\0--version\0version\0add\0dedupe\0doctor\0include\0gc\0attic\0prune\0"
        "clone\0fetch\0push\0lane\0ls-remote\0switch\0status\0diff\0diff-tree\0ls-files\0rev-list\0log\0merge-base\0rev-parse\0"
        "symbolic-ref\0show-ref\0check-ref-format\0cat-file\0show\0branch\0tag\0ls-tree\0for-each-ref\0") : -1;
    if (ci > 12 && ci < 30) {
        bool network = ci < 18;
        char path[SOURCE_PATH_MAX];
#ifdef __APPLE__
        uint32_t size = sizeof(path);
        char raw[SOURCE_PATH_MAX];
        if (_NSGetExecutablePath(raw, &size) || !realpath(raw, path)) return 1;
#else
        if (!realpath("/proc/self/exe", path)) return 1;
#endif
        char *base = strrchr(path, '/') + 1;
        if ((size_t)(base - path) + sizeof("../libexec/source/src-sync") > sizeof(path)) return 1;
        const char *helper = network ? "src-net" : "src-sync";
        strcpy(base, helper);
        execv(path, argv);
        strcpy(base, "../libexec/source/");
        strcat(base, helper);
        execv(path, argv);
        return source_error(false, network ? "cannot execute src-net" : "cannot execute src-sync", 1);
    }
    for (int argi = 1; argi < cmd; argi++) {
        const char *dir = argv[argi][2] != '\0' ? argv[argi] + 2 : argv[++argi];
        if (dir == NULL) {
            return source_error(false, "No directory given for -C.", 129);
        }
        if (dir[0] != '\0' && chdir(dir) != 0) {
            return source_error(false, strerror(errno), 128);
        }
    }
    if (cmd >= argc) {
        print_usage();
        return 1;
    }
    argv[cmd - 1] = argv[0];
    argv += cmd - 1;
    argc -= cmd - 1;

    if (ci >= 30) {
        int show_rc = source_show_main(argv + 1);
        if (show_rc >= 0) return show_rc;
        argv[0] = "git";
        execvp("git", argv);
        return 127;
    }
    if (ci < 0 || ci == 12) {
        if (ci == 12) {
            bool dry = false;
            bool verbose = false;
            const char *expire = "1.hour.ago";
            char **arg = argv + 2;
            for (; *arg; arg++) {
                const char *a = *arg;
                if (strcmp(a, "--dry-run") == 0) {
                    dry = true;
                } else if (strcmp(a, "--verbose") == 0) {
                    verbose = true;
                } else if (a[0] == '-' && a[1] && !a[1 + strspn(a + 1, "nv")]) {
                    dry |= strchr(a, 'n') != NULL;
                    verbose |= strchr(a, 'v') != NULL;
                } else if (!opt_val(&arg, "--expire", &expire) || !expire) {
                    break;
                }
            }
            if (!*arg && expire != NULL) {
                return source_cmd_prune(argv, dry, verbose, expire);
            }
        }
        source_exec_git_worktree(argc, argv);
    }
    if (ci < 6) {
        if (ci < 3) {
            print_usage();
        } else {
            puts("src " SOURCE_VERSION);
        }
        return 0;
    }
    return run_local(ci, argc, argv);
}

static SOURCE_COLD __attribute__((noinline)) int run_local(int ci, int argc, char **argv) {
    if (ci == 6) {
        return parse_and_run_add(argc, argv);
    }

    uint64_t older_than = 86400ULL;
    const char *pos[2] = {NULL, NULL};
    int npos = 0;
    const char *bad = NULL;
    bool end_opts = false;
    uint16_t seen = 0;
    int start = 2;
    int sub = -1;
    int max_pos = ci == 9 ? 1 : 0;

    if (ci == 11) {
        if (argc < 3) {
            return source_error(false, "missing attic subcommand", 128);
        }
        sub = source_word_index(argv[2], "list\0restore\0drop\0");
        if (sub >= 0) {
            start = 3;
            max_pos = sub ? 3 - sub : 0;
        } else {
            bad = argv[2];
        }
    }

    for (char **arg = argv + start; *arg; arg++) {
        const char *a = *arg;
        if (!end_opts) {
            if (max_pos > 0 && strcmp(a, "--") == 0) {
                end_opts = true;
                continue;
            }
            int di = source_word_index(a, "--json\0-h\0--help\0--apply\0-q\0--quiet\0--dry-run\0-n\0--attic\0");
            if (di >= 0 && (di < 3 || (di < 6 ? ci == 7 : ci == 10))) {
                seen |= (uint16_t)(1u << (unsigned)di);
                continue;
            }
            const char *v = NULL;
            if (ci == 10 && opt_val(&arg, "--older-than", &v)) {
                if (v == NULL) {
                    if (bad == NULL) {
                        bad = a;
                    }
                    break;
                }
                if (source_parse_duration(v, &older_than) != SOURCE_OK) {
                    a = v;
                    goto bad_opt;
                }
                continue;
            }
            if (a[0] == '-' && a[1] != '\0') {
                goto bad_opt;
            }
        }
        if (npos < max_pos) {
            pos[npos++] = a;
            continue;
        }
    bad_opt:
        if (bad == NULL) {
            bad = a;
        }
    }

    if ((seen & 6u) != 0u) {
        print_usage();
        return 0;
    }
    bool json_out = (seen & 1u) != 0u;
    if (bad != NULL) {
        static char eb[256];
        snprintf(eb, sizeof(eb), "unknown option '%s' for 'src %s'", bad, argv[1]);
        return source_error(json_out, eb, 128);
    }
    if (ci == 7) {
        source_dedupe_opts dopts = {(seen & 8u) != 0u, json_out, (seen & 0x30u) != 0u};
        return source_cmd_dedupe(&dopts);
    }
    if (ci == 8) {
        return source_cmd_doctor(json_out);
    }
    if (ci == 9) {
        return pos[0] == NULL ? source_error(json_out, "usage: src include [--json] <path>", 1) : source_cmd_include(pos[0], json_out);
    }
    if (ci == 10) {
        source_gc_opts gopts;
        gopts.dry_run = (seen & 0x0c0u) != 0u;
        gopts.attic = (seen & 0x100u) != 0u;
        gopts.json_output = json_out;
        gopts.older_than_seconds = older_than;
        return source_cmd_gc(&gopts);
    }
    if (sub > 0 && pos[0] == NULL) {
        return source_error(json_out, "missing snapshot id", 128);
    }
    source_attic_opts aopts;
    aopts.action = (source_attic_action)sub;
    aopts.json_output = json_out;
    aopts.id = pos[0];
    aopts.dest_path = pos[1];
    return source_cmd_attic(&aopts);
}
