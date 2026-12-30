
/*
 * gitignore.c — Gitignore-style pattern matching.
 *
 * Implements the core gitignore pattern matching algorithm:
 *   - * matches anything except /
 *   - ** as a whole path component matches any number of components; inside
 *     a component it is an ordinary *
 *   - ? matches any single character except /
 *   - [abc] and [a-z] character classes
 *   - a backslash makes the next character literal
 *   - ! prefix for negation
 *   - trailing / for directory-only matching
 *   - patterns with / are rooted (anchored to base)
 */
#include "foundation/constants.h"
#include "foundation/compat_fs.h"

enum { GI_INIT_CAP = 16, GI_CHAR_IDX1 = 1 };
#include "discover/discover.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Pattern representation ──────────────────────────────────────── */

typedef struct {
    char *pattern; /* the glob pattern (normalized) */
    bool negated;  /* starts with ! */
    bool dir_only; /* ends with / */
    bool rooted;   /* contains / (anchored to root) */
} gi_pattern_t;

struct cbm_gitignore {
    gi_pattern_t *patterns;
    int count;
    int capacity;
};

/* ── Pattern matching engine ─────────────────────────────────────── */

/* Forward declaration for recursive calls. */
static bool glob_match(const char *pat, const char *str); // NOLINT(misc-no-recursion)

/* Match a ** (doublestar-slash) pattern: try rest at every / boundary. */
static bool glob_match_doublestar_slash(const char *pat, // NOLINT(misc-no-recursion)
                                        const char *str) {
    if (glob_match(pat, str)) {
        return true;
    }
    for (const char *s = str; *s; s++) {
        if (*s == '/' && glob_match(pat, s + SKIP_ONE)) {
            return true;
        }
    }
    return false;
}

/* Match a ** (doublestar) followed by non-slash: try at every position. */
static bool glob_match_doublestar_any(const char *pat, // NOLINT(misc-no-recursion)
                                      const char *str) {
    for (const char *s = str;; s++) {
        if (glob_match(pat, s)) {
            return true;
        }
        if (!*s) {
            return false;
        }
    }
}

/* Match a * (single star): match any sequence not containing /. */
static bool glob_match_star(const char *pat, const char *str) { // NOLINT(misc-no-recursion)
    for (const char *s = str;; s++) {
        if (glob_match(pat, s)) {
            return true;
        }
        if (!*s || *s == '/') {
            return false;
        }
    }
}

/* Match a [...] character class at current position.
 * Returns true if matched. Advances *pat_out past the closing ']'. */
static bool glob_match_charclass(const char *pat, char ch, const char **pat_out) {
    bool negate_class = false;
    if (*pat == '!' || *pat == '^') {
        negate_class = true;
        pat++;
    }
    bool matched = false;
    char prev = 0;
    while (*pat && *pat != ']') {
        bool range = *pat == '-' && prev && pat[GI_CHAR_IDX1] && pat[GI_CHAR_IDX1] != ']';
        if (range) {
            pat++;
        }
        if (*pat == '\\') { /* the next character is literal, a ']' included */
            pat++;
            if (!*pat) {
                return false;
            }
        }
        if (range ? (ch >= prev && ch <= *pat) : ch == *pat) {
            matched = true;
        }
        prev = *pat;
        pat++;
    }
    if (*pat != ']') {
        return false; /* unterminated: the pattern matches nothing, as in git */
    }
    pat++;
    *pat_out = pat;
    return negate_class ? !matched : matched;
}

/*
 * Match a glob pattern against a string.
 * Handles: * (non-slash), ** (any path), ? (single non-slash), [class]
 */
/* pat is at a '*'. As in git, a run of two or more stars crosses '/' only when
 * it is a whole path component; any other run is an ordinary '*'. Like git, an
 * escaped '/' also ends the component, but the run then matches at least up to
 * a '/' and never zero directories. */
static bool glob_match_stars(const char *pat, const char *str, // NOLINT(misc-no-recursion)
                             bool component_start) {
    const char *end = pat;
    while (*end == '*') {
        end++;
    }
    if (component_start && end - pat > 1) {
        if (*end == '\0') {
            return true;
        }
        if (*end == '/') {
            return glob_match_doublestar_slash(end + SKIP_ONE, str);
        }
        if (*end == '\\' && end[GI_CHAR_IDX1] == '/') {
            return glob_match_doublestar_any(end, str);
        }
    }
    return glob_match_star(end, str);
}

static bool glob_match(const char *pat, const char *str) { // NOLINT(misc-no-recursion)
    const char *start = pat;
    while (*pat && *str) {
        if (*pat == '*') {
            /* A recursive call never starts inside a run of stars, so a run at
             * `start` follows a '/' or begins the pattern. */
            return glob_match_stars(pat, str, pat == start || pat[-1] == '/');
        }

        if (*pat == '?') {
            if (*str == '/') {
                return false;
            }
            pat++;
            str++;
            continue;
        }

        if (*pat == '[') {
            const char *new_pat = NULL;
            if (*str == '/' || !glob_match_charclass(pat + SKIP_ONE, *str, &new_pat)) {
                return false;
            }
            pat = new_pat;
            str++;
            continue;
        }

        /* A backslash makes the next character literal; a trailing one leaves
         * the NUL here, which matches nothing. */
        if (*pat == '\\') {
            pat++;
        }
        if (*pat != *str) {
            return false;
        }
        pat++;
        str++;
    }

    while (*pat == '*') {
        pat++;
    }
    return *pat == '\0' && *str == '\0';
}

/* ── Pattern parsing ─────────────────────────────────────────────── */

/* An odd number of backslashes before a character escapes it. */
static bool gi_escaped(const char *line, int at) {
    int first = at;
    while (first > 0 && line[first - SKIP_ONE] == '\\') {
        first--;
    }
    return (at - first) % PAIR_LEN != 0;
}

static void gi_add_pattern(cbm_gitignore_t *gi, const char *line, int len) {
    /* Trim trailing whitespace, but keep a space quoted with a backslash */
    while (len > 0 && (line[len - SKIP_ONE] == ' ' || line[len - SKIP_ONE] == '\t' ||
                       line[len - SKIP_ONE] == '\r')) {
        if (line[len - SKIP_ONE] == ' ' && gi_escaped(line, len - SKIP_ONE)) {
            break;
        }
        len--;
    }
    if (len == 0) {
        return;
    }

    gi_pattern_t p = {0};

    /* Check for negation */
    const char *start = line;
    if (*start == '!') {
        p.negated = true;
        start++;
        len--;
    }

    if (len == 0) {
        return;
    }

    /* Check for trailing / (directory-only) */
    if (start[len - SKIP_ONE] == '/') {
        p.dir_only = true;
        len--;
    }

    if (len == 0) {
        return;
    }

    /* Check for leading / (rooted) */
    if (*start == '/') {
        p.rooted = true;
        start++;
        len--;
    }

    if (len == 0) {
        return;
    }

    /* Check if pattern contains / anywhere (makes it rooted) */
    if (!p.rooted) {
        for (int i = 0; i < len; i++) {
            if (start[i] == '/') {
                p.rooted = true;
                break;
            }
        }
    }

    /* Copy pattern */
    p.pattern = (__typeof__(p.pattern))malloc(len + SKIP_ONE);
    if (!p.pattern) {
        return;
    }
    memcpy(p.pattern, start, len);
    p.pattern[len] = '\0';

    /* Grow array if needed */
    if (gi->count >= gi->capacity) {
        int new_cap = gi->capacity ? gi->capacity * PAIR_LEN : GI_INIT_CAP;
        gi_pattern_t *new_patterns =
            (gi_pattern_t *)realloc(gi->patterns, new_cap * sizeof(gi_pattern_t));
        if (!new_patterns) {
            free(p.pattern);
            return;
        }
        gi->patterns = new_patterns;
        gi->capacity = new_cap;
    }

    gi->patterns[gi->count++] = p;
}

/* ── Public API ──────────────────────────────────────────────────── */

cbm_gitignore_t *cbm_gitignore_parse(const char *content) {
    if (!content) {
        return NULL;
    }

    cbm_gitignore_t *gi = (cbm_gitignore_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_gitignore_t));
    if (!gi) {
        return NULL;
    }

    const char *line = content;
    while (*line) {
        /* Find end of line */
        const char *eol = strchr(line, '\n');
        int len = eol ? (int)(eol - line) : (int)strlen(line);

        /* Skip comments and blank lines */
        if (len > 0 && line[0] != '#') {
            gi_add_pattern(gi, line, len);
        }

        if (!eol) {
            break;
        }
        line = eol + SKIP_ONE;
    }

    return gi;
}

cbm_gitignore_t *cbm_gitignore_load(const char *path) {
    if (!path) {
        return NULL;
    }

    FILE *f = cbm_fopen(path, "r");
    if (!f) {
        return NULL;
    }

    /* Read entire file */
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);

    if (size <= 0) {
        (void)fclose(f);
        return cbm_gitignore_parse("");
    }

    char *buf = (char *)malloc(size + SKIP_ONE);
    if (!buf) {
        (void)fclose(f);
        return NULL;
    }

    size_t n = fread(buf, SKIP_ONE, size, f);
    buf[n] = '\0';
    (void)fclose(f);

    cbm_gitignore_t *gi = cbm_gitignore_parse(buf);
    free(buf);
    return gi;
}

/* Match a non-rooted pattern against basename and path suffixes. */
static bool match_unrooted(const char *pattern, const char *rel_path, const char *basename) {
    if (glob_match(pattern, basename)) {
        return true;
    }
    if (!strchr(rel_path, '/')) {
        return false;
    }
    /* Try matching at every / boundary */
    const char *s = rel_path;
    while (*s) {
        if (glob_match(pattern, s)) {
            return true;
        }
        const char *next = strchr(s, '/');
        if (!next) {
            break;
        }
        s = next + SKIP_ONE;
    }
    return false;
}

int cbm_gitignore_match_result(const cbm_gitignore_t *gi, const char *rel_path, bool is_dir) {
    if (!gi || !rel_path) {
        return 0;
    }

    /* Extract the basename for non-rooted pattern matching */
    const char *basename = strrchr(rel_path, '/');
    basename = basename ? basename + SKIP_ONE : rel_path;

    int matched = 0;

    for (int i = 0; i < gi->count; i++) {
        const gi_pattern_t *p = &gi->patterns[i];

        if (p->dir_only && !is_dir) {
            continue;
        }

        bool this_match = p->rooted ? glob_match(p->pattern, rel_path)
                                    : match_unrooted(p->pattern, rel_path, basename);

        if (this_match) {
            matched = p->negated ? -1 : 1;
        }
    }

    return matched;
}

bool cbm_gitignore_matches(const cbm_gitignore_t *gi, const char *rel_path, bool is_dir) {
    return cbm_gitignore_match_result(gi, rel_path, is_dir) > 0;
}

void cbm_gitignore_free(cbm_gitignore_t *gi) {
    if (!gi) {
        return;
    }
    for (int i = 0; i < gi->count; i++) {
        free(gi->patterns[i].pattern);
    }
    free(gi->patterns);
    free(gi);
}

/* Test seam: lets a unit test simulate strdup() failure mid-merge so the
 * atomic-rollback path can be exercised without real OOM. NULL = use strdup. */
char *(*cbm_gitignore_merge_dup_hook_for_test)(const char *) = NULL;

bool cbm_gitignore_merge(cbm_gitignore_t *dst, const cbm_gitignore_t *src) {
    if (!dst) {
        return false;
    }
    if (!src || src->count == 0) {
        return true; /* nothing to merge */
    }
    int needed = dst->count + src->count;
    if (needed > dst->capacity) {
        gi_pattern_t *grown =
            (gi_pattern_t *)realloc(dst->patterns, (size_t)needed * sizeof(gi_pattern_t));
        if (!grown) {
            return false; /* dst left unchanged */
        }
        dst->patterns = grown;
        dst->capacity = needed;
    }
    int start_count = dst->count;
    for (int i = 0; i < src->count; i++) {
        char *pat = cbm_gitignore_merge_dup_hook_for_test
                        ? cbm_gitignore_merge_dup_hook_for_test(src->patterns[i].pattern)
                        : strdup(src->patterns[i].pattern);
        if (!pat) {
            /* Roll back partial copies so dst is unchanged on failure (atomic
             * merge). A silent partial merge could drop the very exclude
             * pattern the caller relied on while keeping others. */
            for (int j = start_count; j < dst->count; j++) {
                free(dst->patterns[j].pattern);
            }
            dst->count = start_count;
            return false;
        }
        dst->patterns[dst->count].pattern = pat;
        dst->patterns[dst->count].negated = src->patterns[i].negated;
        dst->patterns[dst->count].dir_only = src->patterns[i].dir_only;
        dst->patterns[dst->count].rooted = src->patterns[i].rooted;
        dst->count++;
    }
    return true;
}
