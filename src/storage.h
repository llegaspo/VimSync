#ifndef VIMSYNC_STORAGE_H
#define VIMSYNC_STORAGE_H

#include "wire.h"
#include <limits.h>

struct document {
    int dir;
    char path[VS_PATH_MAX + 1], name[NAME_MAX + 1];
    char *text;
    uint32_t revision;
    unsigned users;
};

int document_open(struct document *doc, int rootfd, const char *root,
                  const char *path, char error[VS_ERROR]);
int document_commit(struct document *doc, char **new_text, uint32_t base, char error[VS_ERROR]);
void document_close(struct document *doc);

#endif
