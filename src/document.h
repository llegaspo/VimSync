/*
 * document.h - one shared file on the server: its text, its revision
 * number, and how we save edits to disk without losing anything.
 */
#ifndef VIMSYNC_DOCUMENT_H
#define VIMSYNC_DOCUMENT_H

#include <limits.h> /* NAME_MAX */
#include <stdint.h>

#include "protocol.h"

struct document {
    int dir_fd;                     /* the folder the file is in */
    char name[NAME_MAX + 1];        /* the file's name inside that folder */
    char path[MAX_PATH_LENGTH + 1]; /* the full path clients asked for */
    char *text;                     /* current contents (malloc'd) */
    uint32_t revision;              /* goes up by one on every saved change */
    unsigned users;                 /* clients that have it open; 0 = slot is free */
};

int document_open(struct document *doc, int root_fd, const char *root_path,
                  const char *path, char *error);
int document_apply_edit(struct document *doc, const char *new_text,
                        uint32_t base_revision, char *error);
void document_close(struct document *doc);

#endif
