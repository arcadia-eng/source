#ifndef SOURCE_UTIL_H
#define SOURCE_UTIL_H

#include "source.h"
#include <dirent.h>
#include <stdarg.h>

#if defined(__clang__)
#define SOURCE_COLD __attribute__((cold, minsize))
#else
#define SOURCE_COLD __attribute__((cold))
#endif

void source_buf_free(source_buf *b);
void source_buf_reset(source_buf *b);
int source_buf_reserve(source_buf *b, size_t add);
int source_buf_append(source_buf *b, const void *data, size_t len);
int source_buf_append_str(source_buf *b, const char *s);
int source_buf_append_ch(source_buf *b, char c);
int source_buf_vappendf(source_buf *b, const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));
int source_buf_appendf(source_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

void source_arena_free(source_arena *a);
void *source_arena_alloc(source_arena *a, size_t size, size_t align);
char *source_arena_strndup(source_arena *a, const char *s, size_t len);

uint16_t source_get_be16(const uint8_t *p);
uint32_t source_get_be32(const uint8_t *p);
uint64_t source_get_be64(const uint8_t *p);
void source_put_be16(uint8_t *p, uint16_t v);
void source_put_be32(uint8_t *p, uint32_t v);
void source_put_be64(uint8_t *p, uint64_t v);

bool source_append_path(source_buf *out, const char *name, char end, bool quote_path);
size_t source_quote_path(char *out, const char *name, char side, bool quote_path);
bool source_author_header(source_buf *out, const char *author);
void source_oid_to_hex(const source_oid *oid, char *out);
int source_oid_from_hex(const char *hex, size_t hex_len, source_hash_alg alg, source_oid *out);
bool source_oid_eq(const source_oid *a, const source_oid *b);
bool source_oid_is_zero(const source_oid *oid);
int source_oid_cmp(const source_oid *a, const source_oid *b);

double source_now_ms(void);
void source_bump_nofile(void);
int source_cpu_count(void);

bool source_path_is_safe(const char *path, size_t len);
size_t source_path_trim_len(const char *s);
int source_path_join(char *out, size_t out_sz, const char *a, const char *b);
char *source_path_join_alloc(const char *a, const char *b);
int source_path_dirname(const char *path, char *out, size_t out_sz);
int source_path_realpath(const char *path, char *out, size_t out_sz);
void source_canonicalize_path_best(const char *path, char *out, size_t out_sz);
int source_path_make_abs(const char *path, char *out, size_t out_sz);
void source_normalize_abs(char *buf);
bool source_path_is_within(const char *root_abs, const char *candidate_abs);
bool source_symlink_within_root(const char *root_real, const char *rel_path, const char *link_target);
bool source_gitignore_match_path(const char *pattern, const char *rel_path, bool anchored, bool is_dir, bool dir_only);
bool source_gitignore_prefix_could_match(const char *pattern, const char *dir_rel, bool anchored);

int source_mkdir_p(const char *path, mode_t mode);
DIR *source_opendir_at(int parent_fd, const char *name);
int source_empty_dir(DIR *d);
int source_rm_rf(const char *path);
int source_mkdir_parent(char *path);
int source_write_lock(const char *path, const void *data, size_t len, mode_t mode, bool dotlock, source_buf *stage);
int source_finish_lock(const char *lock, const char *path, bool publish);
int source_write_file_dotlock(const char *path, const void *data, size_t len, mode_t mode);
int source_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode);
bool source_stat_matches(const struct stat *st, const struct stat *expected, bool moved);
int source_hash_blob_at(int parent, const char *path, source_hash_alg alg, uint64_t size, bool detect_collision, source_oid *oid);
int source_mmap_readonly(const char *path, size_t min_size, uint8_t **map_out, size_t *len_out, struct stat *st_out);
ssize_t source_read_prefix(const char *path, uint8_t *buf, size_t max_len);
int source_read_entire_file(const char *path, uint8_t **out_data, size_t *out_len);
int source_write_all(int fd, const void *data, size_t len);

int source_error(bool json_output, const char *err_msg, int code);
int source_run_git(const char *cwd, const char *const *argv, source_buf *stdout_buf, source_buf *stderr_buf, const void *stdin_data, size_t stdin_len);
int source_helper_main(int argc, char **argv, int (*dispatch)(int, char **));
_Noreturn void source_exec_git(char **argv);
_Noreturn void source_exec_git_worktree(int argc, char **argv);
void source_json_append_escaped(source_buf *out, const char *s);
void source_json_append_kv(source_buf *out, const char *prefix, const char *val);
void source_copy_cstr(char *dst, size_t dst_sz, const char *src);
void source_trim_ws_end(char *s);
bool source_read_trimmed_file(const char *path, char *out, size_t out_sz);
bool source_str_eq_ci(const char *a, const char *b);
bool source_str_eq_ci_n(const char *a, size_t alen, const char *b);
bool source_str_prefix_ci(const char *s, const char *pref);
bool source_vec_grow(void **ptr, size_t *cap, size_t need, size_t elem_sz, size_t init_cap);
char *source_strdup_n(const char *s, size_t len);
bool source_next_line(const uint8_t *raw, size_t len, size_t *pos_io, const uint8_t **line_out, size_t *line_len_out);
int source_word_index(const char *s, const char *words);
int source_word_index_ci(const char *s, const char *words);
int source_parse_git_bool(const char *v, bool allow_unit_suffix);
bool source_resolve_tilde_path(const char *raw_path, const char *base_dir, bool require_home, char *out, size_t out_sz);
bool source_env_any(const char *names);
bool source_git_wrapper_active(void);
bool source_repo_env(void);
const char *source_getenv_nonempty(const char *name);
int source_str_index(const char *s, const char *const *list, size_t n, bool icase);
bool source_path_join_rel(const char *base_dir, const char *rel, char *out, size_t out_sz);
bool source_path_is_abs_or_tilde(const char *p);
bool source_joined_stat(const char *dir, const char *name, struct stat *st_out, bool follow);
int source_joined_unlink(const char *dir, const char *name);
int source_read_joined_file(const char *dir, const char *name, uint8_t **out_data, size_t *out_len);
char *source_read_joined_trimmed_alloc(const char *dir, const char *name);
char *source_read_ref_alloc(const char *dir, const char *name);
void source_oid_zero_hex(source_hash_alg alg, char *out);
bool source_lines_contain(const char *buf, size_t buf_len, const char *item, size_t item_len);
void source_ascii_tolower_buf(char *s, size_t len);
bool source_xdg_git_path(const char *name, char *out, size_t out_sz);
bool source_is_dot_dir(const char *name);
DIR *source_opendir_joined(const char *dir, const char *name, char *path_out, size_t path_sz);
const char *source_readdir_joined(DIR *d, const char *dir, char *path_out, size_t path_sz);
const char *source_strip_key_prefix(const char *s, const char *prefix);

bool source_read_symref_joined(const char *dir, const char *name, char *out, size_t out_sz);
void source_flush_buf_stdout(source_buf *b);
bool source_resolve_admin_wt_root(const char *admin, unsigned flags, char *wt_root, size_t wt_sz);
bool source_path_step_parent(char *buf, size_t sz);
int source_run_git_capture(const char *cwd, const char *const *argv, bool silence_err, source_buf *out);
bool source_run_git_trimmed(const char *cwd, const char *const *argv, bool silence_err, source_buf *out);
bool source_read_head_symref(const char *git_dir, char *short_out, size_t short_sz, char *full_out, size_t full_sz);
int source_scan_packed_refs(const char *common_dir, const char *refname, int mode, int alg, source_oid *oid_out);

typedef struct {
    char *pat;
    size_t pat_len;
    bool negated;
    bool leading_slash;
    bool anchored;
    bool dir_only;
    unsigned line;
} source_pattern_rule;

#define SOURCE_RULE_SPARSE_MODE 1u
#define SOURCE_RULE_IGNORE_CASE 2u

int source_parse_pattern_rules(
    const uint8_t *raw,
    size_t len,
    unsigned flags,
    source_pattern_rule **rules_out,
    size_t *count_out,
    bool *has_empty_slash_out
);
void source_free_pattern_rules(source_pattern_rule *rules, size_t count);
bool source_has_complex_wildmatch(const char *p, size_t len, bool icase);

bool source_check_ignore(const source_buf *paths, source_buf *ignored);

#endif
