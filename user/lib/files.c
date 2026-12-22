// files.c - whole files and folders: list, copy, move, delete, the Trash (files.h)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <files.h>

#define MAX_DEPTH 32
#define LIST_MOST 1022                         /* names listdir can give, less "." and ".." */

const char *files_error(int e) { return e == FILES_STOPPED ? "stopped" : os_strerror(e); }

/* ---- Paths ---------------------------------------------------------------- */

const char *path_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

int path_join(char *out, int max, const char *dir, const char *name) {
    size_t n = strlen(dir);
    int need = snprintf(out, (size_t)max, "%s%s%s", dir, n && dir[n - 1] == '/' ? "" : "/", name);
    return need < max ? 0 : SYSERR_BADNAME;
}

int path_parent(char *out, int max, const char *path) {
    if ((int)strlen(path) >= max) return SYSERR_BADNAME;
    strcpy(out, path);
    char *s = strrchr(out, '/');
    if (!s) return SYSERR_BADNAME;
    s[s == out ? 1 : 0] = 0;
    return 0;
}

int path_full(char *out, int max, const char *path) {
    if (path[0] == '/') return snprintf(out, (size_t)max, "%s", path) < max ? 0 : SYSERR_BADNAME;
    char cwd[FILES_PATH];
    getcwd(cwd, sizeof(cwd));
    return path_join(out, max, cwd, path);
}

int path_exists(const char *path) {
    struct os_stat st;
    return stat(path, &st) == 0;
}

static int low(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

int path_ci_same(const char *a, const char *b) {
    while (*a && low((unsigned char)*a) == low((unsigned char)*b)) a++, b++;
    return !*a && !*b;
}

/* Is `path` the folder `dir` or something inside it? */
static int inside(const char *path, const char *dir) {
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') n--;
    for (size_t i = 0; i < n; i++)
        if (low((unsigned char)path[i]) != low((unsigned char)dir[i])) return 0;
    return !path[n] || path[n] == '/' || (n == 1 && dir[0] == '/');
}

/* ---- Folders --------------------------------------------------------------- */

static int by_name(const void *pa, const void *pb) {
    const struct os_dirent *a = pa, *b = pb;
    if (a->is_dir != b->is_dir) return b->is_dir - a->is_dir;
    const char *x = a->name, *y = b->name;
    while (*x && low((unsigned char)*x) == low((unsigned char)*y)) x++, y++;
    return low((unsigned char)*x) - low((unsigned char)*y);
}

int files_list(const char *dir, struct os_dirent **out) {
    *out = 0;
    for (int max = 256;; max *= 4) {
        struct os_dirent *e = malloc((size_t)max * sizeof(*e));
        if (!e) return SYSERR_NOMEM;
        int n = listdir(dir, e, max);
        if (n < 0) {
            free(e);
            return n;
        }
        if (n == max && max < 4096) {                  /* there may be more */
            free(e);
            continue;
        }
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (!strcmp(e[i].name, ".") || !strcmp(e[i].name, "..")) continue;
            if (k != i) e[k] = e[i];
            k++;
        }
        qsort(e, (size_t)k, sizeof(*e), by_name);
        *out = e;
        return k;
    }
}

int files_free_name(char *out, int max, const char *dir, const char *name) {
    int r = path_join(out, max, dir, name);
    if (r < 0 || !path_exists(out)) return r;
    const char *dot = strrchr(name, '.');
    int stem = dot && dot != name ? (int)(dot - name) : (int)strlen(name);
    for (int i = 2; i < 1000; i++) {
        char other[300];
        if (snprintf(other, sizeof(other), "%.*s (%d)%s", stem, name, i, name + stem) >= (int)sizeof(other))
            return SYSERR_BADNAME;
        if ((r = path_join(out, max, dir, other)) < 0) return r;
        if (!path_exists(out)) return 0;
    }
    return SYSERR_EXIST;
}

/* ---- Copy, delete, move ------------------------------------------------------ */

static int copy_file(const char *from, const char *to, files_step step) {
    enum { CHUNK = 65536 };
    char *buf = malloc(CHUNK);
    if (!buf) return SYSERR_NOMEM;
    int in = open(from, OPEN_READ), out = in < 0 ? in : open(to, OPEN_WRITE), r = in < 0 ? in : out < 0 ? out : 0;
    unsigned long done = 0;
    while (r == 0) {
        if (step && step(path_name(from), done)) {
            r = FILES_STOPPED;
            break;
        }
        long n = read(in, buf, CHUNK);
        if (n <= 0) {
            r = (int)n;
            break;
        }
        long w = write(out, buf, (size_t)n);
        if (w != n) r = w < 0 ? (int)w : SYSERR_NOSPC;
        done += (unsigned long)n;
    }
    if (in >= 0) close(in);
    if (out >= 0) {
        int c = close(out);
        if (r == 0 && c < 0) r = c;
        if (r < 0) unlink(to);                         /* no half files */
    }
    free(buf);
    return r;
}

static int copy_tree(const char *from, const char *to, files_step step, int depth) {
    struct os_stat st;
    int r = stat(from, &st);
    if (r < 0) return r;
    if (!st.is_dir) return copy_file(from, to, step);
    if (depth > MAX_DEPTH) return SYSERR_BADNAME;
    if ((r = mkdir(to)) < 0) return r;
    struct os_dirent *e;
    int n = files_list(from, &e);
    if (n < 0) return n;
    if (n >= LIST_MOST) {                              /* (listdir shows no more: half a copy is no copy) */
        free(e);
        return SYSERR_NOTSUP;
    }
    char *a = malloc(2 * FILES_PATH), *b = a + FILES_PATH;
    if (!a) r = SYSERR_NOMEM;
    for (int i = 0; i < n && r == 0; i++) {
        if ((r = path_join(a, FILES_PATH, from, e[i].name)) == 0 && (r = path_join(b, FILES_PATH, to, e[i].name)) == 0)
            r = copy_tree(a, b, step, depth + 1);
    }
    free(a);
    free(e);
    return r;
}

static int delete_tree(const char *path, files_step step, int depth) {
    struct os_stat st;
    int r = stat(path, &st);
    if (r < 0) return r;
    if (step && step(path_name(path), 0)) return FILES_STOPPED;
    if (st.is_dir) {
        if (depth > MAX_DEPTH) return SYSERR_BADNAME;
        struct os_dirent *e;
        int n = files_list(path, &e);
        if (n < 0) return n;
        char *sub = malloc(FILES_PATH);
        if (!sub) r = SYSERR_NOMEM;
        for (int i = 0; i < n && r == 0; i++)
            if ((r = path_join(sub, FILES_PATH, path, e[i].name)) == 0) r = delete_tree(sub, step, depth + 1);
        free(sub);
        free(e);
        if (r < 0) return r;
        if (n >= LIST_MOST) return delete_tree(path, step, depth);   /* a very big folder: the rest of it */
    }
    return unlink(path);
}

int files_copy(const char *from, const char *to, files_step step) {
    if (inside(to, from)) return SYSERR_BADNAME;       /* a folder into itself: it would never end */
    if (path_exists(to)) return SYSERR_EXIST;
    int r = copy_tree(from, to, step, 0);
    if (r < 0 && path_exists(to)) delete_tree(to, 0, 0);   /* (`to` was free: all in it is this copy's) */
    return r;
}

int files_delete(const char *path, files_step step) { return delete_tree(path, step, 0); }

/* Is there one called exactly this (not only but for the case)? */
static int exact_exists(const char *path) {
    char dir[FILES_PATH];
    struct os_dirent *e;
    if (path_parent(dir, sizeof(dir), path) < 0) return 0;
    int n = files_list(dir, &e), found = 0;
    for (int i = 0; i < n; i++) found |= !strcmp(e[i].name, path_name(path));
    free(e);
    return found;
}

int files_move(const char *from, const char *to, files_step step) {
    int only_case = path_ci_same(from, to) && strcmp(from, to) && !exact_exists(to);   /* "a.txt" to "A.TXT" */
    if (!only_case && inside(to, from)) return SYSERR_BADNAME;
    if (!only_case && path_exists(to)) return SYSERR_EXIST;
    int r = rename(from, to);
    if (r != SYSERR_XDEV) return r;
    if ((r = files_copy(from, to, step)) < 0) return r;    /* another volume: the original goes last */
    return files_delete(from, 0);
}

/* ---- The Trash --------------------------------------------------------------- */

int trash_folder(char *out, int max) {
    struct os_user u;
    if (getuser(&u) < 0 || !u.home[0]) return SYSERR_NOUSER;
    int r = path_join(out, max, u.home, "Trash");
    if (r < 0) return r;
    struct os_stat st;
    if (stat(out, &st) == 0) return st.is_dir ? 0 : SYSERR_EXIST;
    return mkdir(out);
}

/* The line of TRASH_LIST for `name` in the text -> its start, *end after it. */
static char *origin_line(char *text, const char *name, char **end) {
    size_t n = strlen(name);
    char *found = 0;
    for (char *line = text; *line;) {                  /* (the last one counts) */
        char *nl = strchr(line, '\n'), *next = nl ? nl + 1 : line + strlen(line);
        if (!strncmp(line, name, n) && line[n] == '\t') {
            found = line;
            *end = next;
        }
        line = next;
    }
    return found;
}

static char *read_origins(const char *trash, char *path) {
    if (path_join(path, FILES_PATH, trash, TRASH_LIST) < 0) return 0;
    struct os_stat st;
    size_t size = stat(path, &st) == 0 ? st.size : 0;
    char *text = malloc(size + 1);
    if (!text) return 0;
    int fd = open(path, OPEN_READ);
    long n = fd < 0 ? 0 : read(fd, text, size);
    if (fd >= 0) close(fd);
    text[n > 0 ? n : 0] = 0;
    return text;
}

int trash_put(const char *path, files_step step) {
    char trash[FILES_PATH], to[FILES_PATH], full[FILES_PATH], list[FILES_PATH];
    int r = path_full(full, sizeof(full), path);
    if (r == 0) r = trash_folder(trash, sizeof(trash));
    if (r < 0) return r;
    if (inside(trash, full)) return SYSERR_PERM;       /* the Trash, or a folder it is in */
    if ((r = files_free_name(to, sizeof(to), trash, path_name(full))) < 0) return r;
    if ((r = path_join(list, sizeof(list), trash, TRASH_LIST)) < 0) return r;
    int fd = open(list, OPEN_APPEND);                  /* first where it was, then the move */
    if (fd < 0) return fd;
    char line[2 * FILES_PATH + 8];
    int n = snprintf(line, sizeof(line), "%s\t%s\n", path_name(to), full);
    long w = write(fd, line, (size_t)n);
    close(fd);
    if (w != n) return w < 0 ? (int)w : SYSERR_NOSPC;
    return files_move(full, to, step);
}

int trash_restore(const char *name, char *to, int max, files_step step) {
    char trash[FILES_PATH], from[FILES_PATH], list[FILES_PATH], parent[FILES_PATH], *end = 0;
    int r = trash_folder(trash, sizeof(trash));
    if (r < 0 || (r = path_join(from, sizeof(from), trash, name)) < 0) return r;
    char *text = read_origins(trash, list);
    if (!text) return SYSERR_NOMEM;
    char *line = origin_line(text, name, &end);
    if (!line) {
        free(text);
        return SYSERR_NOENT;
    }
    char *was = line + strlen(name) + 1;
    int n = (int)(end - was);
    if (n > 0 && was[n - 1] == '\n') n--;
    char full[FILES_PATH];
    snprintf(full, sizeof(full), "%.*s", n, was);
    if ((r = path_parent(parent, sizeof(parent), full)) == 0 && !path_exists(parent)) r = SYSERR_NOENT;
    if (r == 0) r = files_free_name(to, max, parent, path_name(full));
    if (r == 0) r = files_move(from, to, step);
    if (r == 0) {                                      /* out of the list */
        memmove(line, end, strlen(end) + 1);
        int fd = open(list, OPEN_WRITE);
        if (fd >= 0) {
            write(fd, text, strlen(text));
            close(fd);
        }
    }
    free(text);
    return r;
}

int trash_empty(files_step step) {
    char trash[FILES_PATH], path[FILES_PATH];
    int r = trash_folder(trash, sizeof(trash));
    if (r < 0) return r;
    struct os_dirent *e;
    int n = files_list(trash, &e), first = 0;
    if (n < 0) return n;
    for (int i = 0; i < n && first != FILES_STOPPED; i++) {
        if (!strcmp(e[i].name, TRASH_LIST)) continue;
        r = path_join(path, sizeof(path), trash, e[i].name);
        if (r == 0) r = files_delete(path, step);
        if (r < 0 && !first) first = r;                /* the others still go */
        if (r == FILES_STOPPED) first = r;
    }
    free(e);
    if (!first && path_join(path, sizeof(path), trash, TRASH_LIST) == 0 && path_exists(path)) unlink(path);
    return first;
}
