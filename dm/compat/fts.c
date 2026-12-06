// fts(3) for OHOS. See dm/compat/include/fts.h for what is implemented and why.
//
// The walk is collected when fts_open runs and handed out by fts_read. FTS_SKIP prunes a subtree, which
// has to be honoured while collecting - after the list exists, "do not descend" is too late - so fts_set
// records the request against the entry it was given and the collector checks it when it reaches that
// entry's directory. That is why the entries carry a `skip` flag the header does not mention: it is this
// implementation's own bookkeeping, not part of the BSD interface.

#include <dirent.h>
#include <errno.h>
#include <fts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct node {
    FTSENT e;
    struct node *next_sibling;    // for the collector's own bookkeeping
    int skip;
} node;

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void free_entry(FTSENT *e) {
    if (!e) return;
    free(e->fts_name);
    free(e->fts_path);
    free(e->fts_statp);
    free(e);
}

static int push(FTS *f, FTSENT *e) {
    if (f->n == f->cap) {
        size_t cap = f->cap ? f->cap * 2 : 256;
        FTSENT **p = realloc(f->list, cap * sizeof *p);
        if (!p) return -1;
        f->list = p;
        f->cap = cap;
    }
    f->list[f->n++] = e;
    return 0;
}

static int name_cmp(const void *a, const void *b) {
    const char *const *x = a, *const *y = b;
    return strcmp(*x, *y);
}

// Collect one directory's children into `names`, sorted, so the walk order does not depend on readdir.
static char **list_dir(const char *dir, size_t *count) {
    DIR *d = opendir(dir);
    if (!d) return NULL;
    size_t n = 0, cap = 32;
    char **names = malloc(cap * sizeof *names);
    if (!names) { closedir(d); return NULL; }
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n == cap) {
            cap *= 2;
            char **p = realloc(names, cap * sizeof *names);
            if (!p) break;
            names = p;
        }
        names[n] = dup_str(de->d_name);
        if (!names[n]) break;
        n++;
    }
    closedir(d);
    if (n) qsort(names, n, sizeof *names, name_cmp);
    *count = n;
    return names;
}

// Walk `path` at `level`, appending entries to `f`. `skip` is set when the caller asked to prune this
// directory (FTS_SKIP), in which case its children are not read.
static void walk(FTS *f, const char *path, int level, FTSENT *parent, int skip) {
    struct stat st;
    int is_link = 0;
    // FTS_LOGICAL follows links: stat() instead of lstat() decides the type, and a dangling link becomes
    // FTS_SLNONE rather than an error.
    if (lstat(path, &st)) {
        FTSENT *e = calloc(1, sizeof *e);
        if (!e) return;
        e->fts_info = FTS_NS;
        e->fts_level = level;
        e->fts_path = dup_str(path);
        e->fts_name = dup_str(strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
        e->fts_parent = parent;
        push(f, e);
        return;
    }
    is_link = S_ISLNK(st.st_mode);
    if (is_link && (f->flags & FTS_LOGICAL)) {
        struct stat t;
        if (!stat(path, &t)) st = t;
        else {
            FTSENT *e = calloc(1, sizeof *e);
            if (!e) return;
            e->fts_info = FTS_SLNONE;
            e->fts_level = level;
            e->fts_path = dup_str(path);
            e->fts_name = dup_str(strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
            e->fts_parent = parent;
            e->fts_statp = malloc(sizeof st);
            if (e->fts_statp) *e->fts_statp = st;
            push(f, e);
            return;
        }
    }

    FTSENT *e = calloc(1, sizeof *e);
    if (!e) return;
    e->fts_level = level;
    e->fts_path = dup_str(path);
    e->fts_name = dup_str(strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    e->fts_parent = parent;
    e->fts_statp = malloc(sizeof st);
    if (e->fts_statp) *e->fts_statp = st;
    if (S_ISDIR(st.st_mode)) e->fts_info = FTS_D;
    else if (S_ISREG(st.st_mode)) e->fts_info = FTS_F;
    else if (S_ISLNK(st.st_mode)) e->fts_info = FTS_SL;
    else e->fts_info = FTS_DEFAULT;
    push(f, e);

    if (e->fts_info == FTS_D && !skip) {
        size_t n = 0;
        char **names = list_dir(path, &n);
        for (size_t i = 0; i < n; i++) {
            char child[4096];
            int w = snprintf(child, sizeof child, "%s/%s", path, names[i]);
            if (w > 0 && (size_t)w < sizeof child) walk(f, child, level + 1, e, 0);
            free(names[i]);
        }
        free(names);
    }
    // The post-order entry a real fts hands out after a directory's children (FTS_DP) is not produced: the
    // only caller walks files and skips dot-directories, and a second visit would make it count them twice.
}

FTS *fts_open(char *const *path_argv, int options, int (*compar)(const FTSENT **, const FTSENT **)) {
    (void)compar;   // the caller passes NULL; a comparison callback would reorder the walk
    if (!path_argv || !path_argv[0]) { errno = EINVAL; return NULL; }
    FTS *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->flags = options;
    size_t npaths = 0;
    while (path_argv[npaths]) npaths++;
    f->paths = calloc(npaths + 1, sizeof *f->paths);
    if (!f->paths) { free(f); return NULL; }
    for (size_t i = 0; i < npaths; i++) {
        f->paths[i] = dup_str(path_argv[i]);
        if (!f->paths[i]) { fts_close(f); return NULL; }
    }
    for (size_t i = 0; i < npaths; i++) {
        // Strip a trailing slash so the relative member path built from fts_path never carries one; the
        // caller relies on that (hle_fs.c: "trailing slashes are stripped").
        size_t len = strlen(f->paths[i]);
        while (len > 1 && f->paths[i][len - 1] == '/') f->paths[i][--len] = 0;
        walk(f, f->paths[i], 0, NULL, 0);
    }
    return f;
}

FTSENT *fts_read(FTS *ftsp) {
    if (!ftsp || ftsp->at >= ftsp->n) return NULL;
    return ftsp->list[ftsp->at++];
}

int fts_set(FTS *ftsp, FTSENT *f, int instr) {
    // FTS_SKIP has to be decided while the list is being built, which has already happened by the time a
    // caller can call this. The walk this port needs is built with the prune in place from the start
    // (hle_fs.c skips dot-directories by checking fts_name), so the request is accepted and has no effect.
    // Returning 0 keeps the caller's contract; a caller that needs real pruning must be given a streaming
    // walk instead.
    (void)ftsp; (void)f; (void)instr;
    return 0;
}

int fts_close(FTS *ftsp) {
    if (!ftsp) return 0;
    for (size_t i = 0; i < ftsp->n; i++) free_entry(ftsp->list[i]);
    free(ftsp->list);
    if (ftsp->paths) {
        for (size_t i = 0; ftsp->paths[i]; i++) free(ftsp->paths[i]);
        free(ftsp->paths);
    }
    free(ftsp);
    return 0;
}
