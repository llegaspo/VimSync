#include "merge.h"
#include "wire.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Larger changed regions are compared as one block instead of line by line. */
enum { CELLS = 1 << 21 };

struct line { const char *s; size_t n; }; /* n includes the line's own '\n' */
struct lines { struct line *at; size_t count; };
struct hunk { size_t start, end, from, to; }; /* base[start,end) becomes other[from,to) */
struct hunks { struct hunk *at; size_t count; };

static int split(const char *text, struct lines *out)
{
    size_t count = 0, length = strlen(text);
    for (const char *p = text; *p; ++p) count += *p == '\n';
    if (length && text[length - 1] != '\n') ++count;
    out->count = 0;
    out->at = malloc((count + 1) * sizeof(*out->at));
    if (!out->at) return -1;
    for (const char *p = text; *p;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) + 1 : strlen(p);
        out->at[out->count++] = (struct line){p, n};
        p += n;
    }
    return 0;
}

static int same(struct line a, struct line b) { return a.n == b.n && !memcmp(a.s, b.s, a.n); }

/* The changes that turn base into other, in order, separated by unchanged lines. */
static int diff(const struct lines *base, const struct lines *other, struct hunks *out)
{
    size_t n = base->count, m = other->count, p = 0, s = 0;
    out->count = 0;
    out->at = malloc((n + 1) * sizeof(*out->at));
    if (!out->at) return -1;
    while (p < n && p < m && same(base->at[p], other->at[p])) ++p;
    while (s < n - p && s < m - p && same(base->at[n - 1 - s], other->at[m - 1 - s])) ++s;
    size_t rows = n - p - s, cols = m - p - s;
    if (!rows && !cols) return 0;
    if (!rows || !cols || rows + 1 > CELLS / (cols + 1)) {
        out->at[out->count++] = (struct hunk){p, n - s, p, m - s};
        return 0;
    }
    /* lcs[i][j] is the longest common subsequence of the regions' suffixes from i and j. */
    uint32_t *lcs = calloc((rows + 1) * (cols + 1), sizeof(*lcs));
    if (!lcs) { free(out->at); out->at = NULL; return -1; }
#define LCS(i, j) lcs[(i) * (cols + 1) + (j)]
    for (size_t i = rows; i-- > 0;)
        for (size_t j = cols; j-- > 0;)
            LCS(i, j) = same(base->at[p + i], other->at[p + j]) ? LCS(i + 1, j + 1) + 1
                      : LCS(i + 1, j) > LCS(i, j + 1) ? LCS(i + 1, j) : LCS(i, j + 1);
    size_t i = 0, j = 0, gi = 0, gj = 0;
    while (i < rows || j < cols) {
        if (i < rows && j < cols && same(base->at[p + i], other->at[p + j])) {
            if (i > gi || j > gj) out->at[out->count++] = (struct hunk){p + gi, p + i, p + gj, p + j};
            gi = ++i;
            gj = ++j;
        } else if (j == cols || (i < rows && LCS(i + 1, j) >= LCS(i, j + 1))) ++i;
        else ++j;
    }
#undef LCS
    if (i > gi || j > gj) out->at[out->count++] = (struct hunk){p + gi, p + i, p + gj, p + j};
    free(lcs);
    return 0;
}

/* Changes to neighbouring lines merge; changes to the same lines, or two insertions
 * at one place, have no single right order. */
static int overlap(const struct hunk *a, const struct hunk *b)
{
    int a_insert = a->start == a->end, b_insert = b->start == b->end;
    if (a_insert && b_insert) return a->start == b->start;
    if (a_insert) return b->start < a->start && a->start < b->end;
    if (b_insert) return a->start < b->start && b->start < a->end;
    return a->start < b->end && b->start < a->end;
}

static int same_change(const struct hunk *a, const struct lines *as, const struct hunk *b, const struct lines *bs)
{
    if (a->start != b->start || a->end != b->end || a->to - a->from != b->to - b->from) return 0;
    for (size_t k = 0; k < a->to - a->from; ++k)
        if (!same(as->at[a->from + k], bs->at[b->from + k])) return 0;
    return 1;
}

static int emit(struct bytes *out, const struct lines *l, size_t from, size_t to)
{
    for (size_t k = from; k < to; ++k)
        if (bytes_add(out, l->at[k].s, l->at[k].n) < 0) return -1;
    return 0;
}

int merge3(const char *base, const char *ours, const char *theirs, char **out)
{
    *out = NULL;
    const char *pick = !strcmp(ours, theirs) || !strcmp(base, theirs) ? ours
                     : !strcmp(base, ours) ? theirs : NULL;
    if (pick) { *out = strdup(pick); return *out ? 0 : -1; }
    struct lines b = {0}, o = {0}, t = {0};
    struct hunks ho = {0}, ht = {0};
    struct bytes text = {0};
    int rc = -1;
    if (split(base, &b) || split(ours, &o) || split(theirs, &t) || diff(&b, &o, &ho) || diff(&b, &t, &ht))
        goto done;
    size_t at = 0, i = 0, j = 0;
    while (i < ho.count || j < ht.count) {
        const struct hunk *x = i < ho.count ? &ho.at[i] : NULL, *y = j < ht.count ? &ht.at[j] : NULL, *h;
        const struct lines *source;
        if (x && y && overlap(x, y)) {
            if (!same_change(x, &o, y, &t)) { rc = 1; goto done; }
            h = x; source = &o; ++i; ++j;
        } else if (x && (!y || x->start < y->start || (x->start == y->start && x->start == x->end))) {
            h = x; source = &o; ++i; /* an insertion goes before a block replaced at the same line */
        } else {
            h = y; source = &t; ++j;
        }
        if (emit(&text, &b, at, h->start) < 0 || emit(&text, source, h->from, h->to) < 0) goto done;
        at = h->end;
    }
    if (emit(&text, &b, at, b.count) < 0 || bytes_add(&text, "", 1) < 0) goto done;
    /* Each side keeps one line-ending style; a mix of them, or an oversized result, is a conflict. */
    if (text.end - 1 > VS_TEXT_MAX || !text_valid((const char *)text.data, text.end - 1)) { rc = 1; goto done; }
    *out = (char *)text.data;
    text.data = NULL;
    rc = 0;
done:
    free(text.data);
    free(b.at); free(o.at); free(t.at);
    free(ho.at); free(ht.at);
    return rc;
}
