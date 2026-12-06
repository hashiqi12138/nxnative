// fts(3) on OHOS: the BSD directory walk that dm/host/hle_fs.c uses to list a RomFS archive.
//
// Only what that caller reads is here: the depth-first walk, the entry fields it inspects (info, level,
// name, path, statp), and the one control it sends back (FTS_SKIP prunes a subtree). The rest of the BSD
// interface - FTS_NOSTAT, FTS_PHYSICAL, FTS_XDEV, the comparison callback, fts_children/children_number -
// is not implemented; a caller that needs it gets a build error rather than a walk that silently does
// something else.
//
// The walk builds its entry list up front (opendir/readdir over each directory, sorted by name so the
// order matches the console's own archive listing), then hands it out one at a time. That is simpler
// than the streaming design and enough here: a RomFS archive is a few thousand entries at most.
#ifndef DM_COMPAT_FTS_H
#define DM_COMPAT_FTS_H

#include <sys/stat.h>
#include <sys/types.h>

typedef struct _ftsent {
    int fts_info;                 // FTS_D, FTS_DP, FTS_F, FTS_SL, FTS_DNR, FTS_NS ...
    int fts_level;                // depth; the argument itself is 0
    char *fts_name;               // the entry's own name
    char *fts_path;               // the full path as opened
    struct stat *fts_statp;       // lstat/stat of the entry, NULL when it could not be read
    struct _ftsent *fts_parent;   // the containing entry (unused by the caller, kept for shape)
} FTSENT;

typedef struct _fts {
    FTSENT **list;                // the walk, in the order fts_read hands them out
    size_t n, cap, at;
    char **paths;                 // what fts_open was given (owned copy)
    int flags;
} FTS;

#define FTS_LOGICAL   0x0001      // follow symbolic links (stat, not lstat)
#define FTS_NOCHDIR   0x0002      // never chdir; this implementation never does
#define FTS_SKIP      0x0004      // fts_set: do not descend into this directory

#define FTS_D   1                 // a directory being visited
#define FTS_DP  2                 // a directory already visited
#define FTS_F   3                 // a regular file
#define FTS_SL  4                 // a symbolic link (FTS_LOGICAL only reports the target's type)
#define FTS_SLNONE 5              // a symbolic link with no target
#define FTS_DNR 6                 // a directory that could not be read
#define FTS_NS  7                 // an entry whose stat failed
#define FTS_DEFAULT 8             // anything else

FTS *fts_open(char *const *path_argv, int options, int (*compar)(const FTSENT **, const FTSENT **));
FTSENT *fts_read(FTS *ftsp);
int fts_set(FTS *ftsp, FTSENT *f, int instr);
int fts_close(FTS *ftsp);

#endif
