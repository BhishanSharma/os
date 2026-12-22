// files.h - whole files and folders: list, copy, move, delete, the Trash
//
// What Files, the Open and Save dialogs (view.h) and other programs share.
// Results: 0 (or a count), or a SYSERR_* code (os_strerror says it in words).
#ifndef FILES_H
#define FILES_H

#include <os.h>

#define FILES_PATH 512

/* Called now and then during long work with the name being worked on (and the
 * bytes of it done): return 1 to stop (the result is FILES_STOPPED). */
typedef int (*files_step)(const char *name, unsigned long done);
#define FILES_STOPPED (-1000)
const char *files_error(int e);                 /* os_strerror, and FILES_* codes */

const char *path_name(const char *path);        /* "/A/B.TXT" -> "B.TXT" */
int path_join(char *out, int max, const char *dir, const char *name);   /* -> 0, SYSERR_BADNAME: too long */
int path_parent(char *out, int max, const char *path);                  /* "/A/B" -> "/A", "/A" -> "/" */
int path_full(char *out, int max, const char *path);    /* from "/" on, if it was relative */
int path_exists(const char *path);
int path_ci_same(const char *a, const char *b);         /* the same but for a-z / A-Z (FAT32 does not tell) */

/* What is in a folder, without "." and "..", folders first, then by name.
 * *out is malloc'd (free it) -> count. */
int files_list(const char *dir, struct os_dirent **out);
/* A free name in `dir`: `name`, or "name (2).txt", "name (3).txt"... */
int files_free_name(char *out, int max, const char *dir, const char *name);
int files_copy(const char *from, const char *to, files_step step);      /* a file or a whole folder; `to` must be free */
int files_move(const char *from, const char *to, files_step step);      /* also to another volume; `to` must be free */
int files_delete(const char *path, files_step step);                    /* for good, with what is in it */

/* The Trash: ~/Trash. It remembers where each thing was. */
int trash_folder(char *out, int max);           /* its path (made if needed) */
int trash_put(const char *path, files_step step);
int trash_restore(const char *name, char *to, int max, files_step step);   /* back where it was; `to`: where that is */
int trash_empty(files_step step);
#define TRASH_LIST ".origins"                   /* in the Trash: "name TAB path" lines */

#endif
