/* Run-directory helpers shared by cg_monitor, cg_replay and cg_host_sim (POSIX). */
#ifndef CG_RUNIO_H
#define CG_RUNIO_H

#include <stddef.h>

/* Creates dir if it does not exist. An existing non-empty directory is refused unless overwrite
 * (audit P1-06: results of a previous run are never replaced silently). Returns 0 or -1 + err. */
int cg_prepare_run_dir(const char *dir, int overwrite, char *err, size_t errlen);
/* Refuses to replace an existing file unless overwrite. Returns 0 if path may be written. */
int cg_check_new_file(const char *path, int overwrite, char *err, size_t errlen);
/* Copies a file; returns 0 only if every read, write and close succeeded. */
int cg_copy_file(const char *src, const char *dst);
/* run_id is written into every CSV row: 1..63 chars of [A-Za-z0-9._-] (no separators). */
int cg_run_id_valid(const char *run_id);
/* dir + "/" + name; returns 0, or -1 if it does not fit. */
int cg_path_join(char *out, size_t n, const char *dir, const char *name);

#endif /* CG_RUNIO_H */
