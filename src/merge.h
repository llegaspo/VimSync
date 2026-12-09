#ifndef VIMSYNC_MERGE_H
#define VIMSYNC_MERGE_H

/* Line-based three-way merge of two edits made to the same base text.
 * Returns 0 and a malloc'd *out when the edits change different lines (or make the
 * same change), 1 when they change the same lines differently, -1 when out of memory. */
int merge3(const char *base, const char *ours, const char *theirs, char **out);

#endif
