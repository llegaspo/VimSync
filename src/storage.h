#ifndef VIMSYNC_STORAGE_H
#define VIMSYNC_STORAGE_H

#include "wire.h"
#include <limits.h>

/* Recent revisions kept so that an edit based on one of them can still be merged. */
#define VS_KEEP 16

struct document {
    int dir;
    char path[VS_PATH_MAX + 1], name[NAME_MAX + 1];
    char *text;
    uint32_t revision;
    unsigned users;
    char *recent[VS_KEEP]; /* text of revision r at recent[r % VS_KEEP] */
    uint32_t recent_revision[VS_KEEP];
};

int document_open(struct document *doc, int rootfd, const char *root,
                  const char *path, char error[VS_ERROR]);
/* Commits *new_text, written against revision base, merging it with later revisions when
 * possible. Returns 1 if the document changed, 0 if not, -1 with a message on failure. */
int document_commit(struct document *doc, char **new_text, uint32_t base, char error[VS_ERROR]);
void document_close(struct document *doc);

#endif
