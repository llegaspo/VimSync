/*
 * document.c - opening shared files and saving edits to them.
 *
 * The rules we follow so nobody loses work:
 *
 *  1. Clients can only open files inside the shared folder. No "..",
 *     no symlinks, no hard links, and none of our own ".vimsync-*" files.
 *  2. Before saving, we check that nobody changed the file on disk
 *     behind our back.
 *  3. Before overwriting, we keep the old text in
 *     .vimsync-history/<file name>/previous. If the edit was based on an
 *     old revision (someone else saved in between), we also keep the text
 *     it replaces as a separate conflict-* file.
 *  4. We never write over the real file directly. We write a temporary
 *     file, fsync() it, and rename() it over the real one. rename() is
 *     atomic, so after a crash you get either the old file or the new
 *     one, never half of each.
 */
#include "document.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "network.h" /* write_all() */

#define HISTORY_FOLDER ".vimsync-history"
#define RESERVED_PREFIX ".vimsync-"

/* Fill `error` with "<what we tried>: <reason>" and return -1. */
static int system_error(char *error, const char *what)
{
    snprintf(error, ERROR_SIZE, "%s: %s", what, strerror(errno));
    return -1;
}

/* ------------------------------------------------------------------------
 * Reading
 * ------------------------------------------------------------------------ */

/*
 * Read a whole text file into a malloc'd, '\0'-terminated string.
 * `info` receives the file's stat() data (we need its permissions later).
 * Returns NULL and fills `error` if the file can't be used.
 */
static char *read_whole_file(int dir_fd, const char *name, struct stat *info, char *error)
{
    /* O_NOFOLLOW refuses symlinks. O_NONBLOCK keeps us from hanging if
     * someone puts a FIFO (named pipe) in the folder. */
    int fd = openat(dir_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        system_error(error, "Open file");
        return NULL;
    }

    if (fstat(fd, info) < 0) {
        system_error(error, "Inspect file");
        close(fd);
        return NULL;
    }

    /* A hard link (st_nlink > 1) could be the same file as one outside
     * the shared folder, so we only accept files with exactly one name. */
    if (!S_ISREG(info->st_mode) || info->st_nlink != 1 || info->st_size > MAX_TEXT_SIZE) {
        snprintf(error, ERROR_SIZE, "Choose a regular, singly linked file of at most %d KiB",
                 MAX_TEXT_SIZE / 1024);
        close(fd);
        return NULL;
    }

    size_t file_size = (size_t)info->st_size;
    /* One spare byte: room for the '\0', and a way to notice if the
     * file grew while we were reading it. */
    size_t buffer_size = file_size + 1;
    char *text = malloc(buffer_size);
    if (text == NULL) {
        system_error(error, "Read file");
        close(fd);
        return NULL;
    }

    size_t used = 0;
    while (used < buffer_size) {
        ssize_t count = read(fd, text + used, buffer_size - used);
        if (count == 0) {
            break; /* end of file */
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            system_error(error, "Read file");
            free(text);
            close(fd);
            return NULL;
        }
        used += (size_t)count;
    }
    close(fd);

    if (used != file_size || !is_valid_text(text, used)) {
        snprintf(error, ERROR_SIZE,
                 "File changed during read or contains unsupported text (use UTF-8 with LF or CRLF)");
        free(text);
        return NULL;
    }
    text[used] = '\0';
    return text;
}

/* Can `name` be one piece of a path ("folder" or "file.txt")? */
static bool is_allowed_name(const char *name)
{
    if (name[0] == '\0') {
        return false; /* "a//b" */
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false; /* could climb out of the shared folder */
    }
    if (strncmp(name, RESERVED_PREFIX, strlen(RESERVED_PREFIX)) == 0) {
        return false; /* our own history and temp files */
    }
    if (strlen(name) > NAME_MAX) {
        return false;
    }
    if (strpbrk(name, "\r\n\t") != NULL) {
        return false;
    }
    return true;
}

/*
 * Open the file at `path` (an absolute path inside root_path) and load it.
 * Returns 0 on success, or -1 with a message in `error`.
 */
int document_open(struct document *doc, int root_fd, const char *root_path,
                  const char *path, char *error)
{
    /* The path must be "<shared folder>/something". If the shared folder
     * is "/" itself, any absolute path counts. */
    size_t root_length = strlen(root_path);
    if (strcmp(root_path, "/") == 0) {
        root_length = 0;
    }
    if (strlen(path) > MAX_PATH_LENGTH ||
        strncmp(path, root_path, root_length) != 0 ||
        path[root_length] != '/') {
        snprintf(error, ERROR_SIZE, "Use an absolute server file path inside the shared directory");
        return -1;
    }

    /* Walk the rest of the path one folder at a time, e.g. "sub/notes.txt".
     * Opening every folder with O_NOFOLLOW means a symlinked folder can't
     * take us outside the shared folder. */
    char relative[MAX_PATH_LENGTH + 1];
    strcpy(relative, path + root_length + 1);

    int dir_fd = dup(root_fd);
    if (dir_fd < 0) {
        return system_error(error, "Open shared directory");
    }

    char *part = relative;
    while (true) {
        char *slash = strchr(part, '/');
        if (slash != NULL) {
            *slash = '\0'; /* cut the string so `part` is just this one name */
        }

        if (!is_allowed_name(part)) {
            snprintf(error, ERROR_SIZE, "Invalid or reserved path component");
            close(dir_fd);
            return -1;
        }

        if (slash == NULL) {
            break; /* this was the last piece: the file name */
        }

        int next_dir = openat(dir_fd, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        close(dir_fd);
        if (next_dir < 0) {
            return system_error(error, "Open directory");
        }
        dir_fd = next_dir;
        part = slash + 1;
    }

    struct stat info;
    char *text = read_whole_file(dir_fd, part, &info, error);
    if (text == NULL) {
        close(dir_fd);
        return -1;
    }

    doc->dir_fd = dir_fd;
    strcpy(doc->name, part);
    strcpy(doc->path, path);
    doc->text = text;
    doc->revision = 1;
    return 0;
}

/* ------------------------------------------------------------------------
 * Writing
 * ------------------------------------------------------------------------ */

/* Open a private folder inside dir_fd, creating it first if needed.
 * Returns its file descriptor, or -1. */
static int open_private_folder(int dir_fd, const char *name)
{
    if (mkdirat(dir_fd, name, 0700) == 0) {
        /* We made a new folder: fsync the parent so the new entry
         * survives a crash. */
        if (fsync(dir_fd) < 0) {
            return -1;
        }
    } else if (errno != EEXIST) {
        return -1;
    }
    return openat(dir_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

/*
 * Create a brand new file named "<prefix><time>-<pid>-<counter>" in
 * dir_fd, write `text` into it, set its permissions to `mode`, and fsync
 * it. The name we picked goes into name_out.
 * Returns 0 on success, or -1 (and the file is removed again).
 */
static int write_new_file(int dir_fd, const char *prefix, const char *text, mode_t mode,
                          char *name_out, size_t name_size)
{
    static unsigned counter = 0; /* keeps names unique inside this process */

    int fd;
    do {
        counter++;
        snprintf(name_out, name_size, "%s%lld-%ld-%u",
                 prefix, (long long)time(NULL), (long)getpid(), counter);
        /* O_EXCL: fail instead of opening a file that already exists. */
        fd = openat(dir_fd, name_out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    } while (fd < 0 && errno == EEXIST); /* name taken? try the next number */

    if (fd < 0) {
        return -1;
    }

    int saved_errno = 0;
    if (write_all(fd, text, strlen(text)) < 0 || fchmod(fd, mode) < 0 || fsync(fd) < 0) {
        saved_errno = errno;
    }
    if (close(fd) < 0 && saved_errno == 0) {
        saved_errno = errno;
    }
    if (saved_errno != 0) {
        unlinkat(dir_fd, name_out, 0);
        errno = saved_errno;
        return -1;
    }
    return 0;
}

/* Safely replace dir_fd/name with `text`: write a temporary file, then
 * rename() it over the old one. Returns 0 or -1. */
static int replace_file(int dir_fd, const char *name, const char *text, mode_t mode)
{
    char temp_name[96];
    if (write_new_file(dir_fd, ".vimsync-tmp-", text, mode, temp_name, sizeof(temp_name)) < 0) {
        return -1;
    }
    if (renameat(dir_fd, temp_name, dir_fd, name) < 0) {
        int saved_errno = errno;
        unlinkat(dir_fd, temp_name, 0);
        errno = saved_errno;
        return -1;
    }
    /* fsync the folder too, so the rename itself is on disk. */
    return fsync(dir_fd);
}

/* Keep a copy of `text` as "conflict-<time>-<pid>-<counter>". */
static int save_conflict_copy(int dir_fd, const char *text)
{
    char name[96];
    if (write_new_file(dir_fd, "conflict-", text, 0600, name, sizeof(name)) < 0) {
        return -1;
    }
    return fsync(dir_fd);
}

/*
 * Save an edit from a client.
 *   new_text      - the client's whole new text
 *   base_revision - the revision the client was looking at when it typed
 *
 * Returns  1 if the file changed (doc->revision went up by one),
 *          0 if new_text is what we already had (nothing to do),
 *         -1 on error (message in `error`; nothing was changed).
 */
int document_apply_edit(struct document *doc, const char *new_text,
                        uint32_t base_revision, char *error)
{
    /* Step 1: make sure nobody changed the file on disk behind our back. */
    struct stat info;
    char *on_disk = read_whole_file(doc->dir_fd, doc->name, &info, error);
    if (on_disk == NULL) {
        return -1;
    }
    bool disk_matches = strcmp(on_disk, doc->text) == 0;
    free(on_disk);
    if (!disk_matches) {
        snprintf(error, ERROR_SIZE, "File changed outside VimSync; rejoin to load the disk version");
        return -1;
    }

    /* Step 2: same text as before? Then there is nothing to save. */
    if (strcmp(new_text, doc->text) == 0) {
        return 0;
    }

    /* Step 3: are we allowed to write at all? */
    if ((info.st_mode & 0222) == 0 || faccessat(doc->dir_fd, doc->name, W_OK, 0) < 0) {
        snprintf(error, ERROR_SIZE, "Server file is read-only");
        return -1;
    }
    if (doc->revision == UINT32_MAX) {
        snprintf(error, ERROR_SIZE, "Revision limit reached; rejoin the document");
        return -1;
    }

    /* Step 4: back up the text we are about to replace, in
     * .vimsync-history/<file name>/ next to the file. */
    int history_fd = open_private_folder(doc->dir_fd, HISTORY_FOLDER);
    if (history_fd < 0) {
        return system_error(error, "Open history");
    }
    int backup_fd = open_private_folder(history_fd, doc->name);
    close(history_fd);
    if (backup_fd < 0) {
        return system_error(error, "Open document history");
    }

    int result = replace_file(backup_fd, "previous", doc->text, 0600);
    if (result == 0 && base_revision != doc->revision) {
        /* The client edited an older revision, so its edit is about to
         * wipe out someone else's newer text. Keep that text safe. */
        result = save_conflict_copy(backup_fd, doc->text);
    }
    int saved_errno = errno;
    close(backup_fd);
    if (result < 0) {
        errno = saved_errno;
        return system_error(error, "Save recovery copy");
    }

    /* Step 5: write the new text, keeping the file's permission bits.
     * We copy the text first so running out of memory can't leave the
     * disk and our copy out of step. */
    char *copy = strdup(new_text);
    if (copy == NULL) {
        return system_error(error, "Commit file");
    }
    if (replace_file(doc->dir_fd, doc->name, new_text, info.st_mode & 0777) < 0) {
        saved_errno = errno;
        free(copy);
        errno = saved_errno;
        return system_error(error, "Commit file");
    }

    free(doc->text);
    doc->text = copy;
    doc->revision++;
    return 1;
}

void document_close(struct document *doc)
{
    close(doc->dir_fd);
    free(doc->text);
    memset(doc, 0, sizeof(*doc));
}
