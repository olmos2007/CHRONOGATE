#include "cg_runio.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (err == NULL || errlen == 0u) return;
    va_start(ap, fmt);
    (void)vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

int cg_run_id_valid(const char *run_id)
{
    size_t n = 0;
    if (run_id == NULL) return 0;
    for (const char *p = run_id; *p != '\0'; ++p, ++n) {
        const char c = *p;
        const int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       c == '.' || c == '_' || c == '-';
        if (!ok) return 0;
    }
    return n > 0u && n < 64u;
}

int cg_path_join(char *out, size_t n, const char *dir, const char *name)
{
    return (size_t)snprintf(out, n, "%s/%s", dir, name) < n ? 0 : -1;
}

/* mkdir -p for the parents of dir */
static void make_parents(const char *dir)
{
    char tmp[512];
    size_t n = strlen(dir);
    if (n == 0u || n >= sizeof(tmp)) return;
    memcpy(tmp, dir, n + 1u);
    for (size_t i = 1; i < n; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            (void)mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
}

int cg_prepare_run_dir(const char *dir, int overwrite, char *err, size_t errlen)
{
    DIR *d;
    struct dirent *e;
    int non_empty = 0;
    make_parents(dir);
    if (mkdir(dir, 0755) == 0) return 0;
    if (errno != EEXIST) {
        set_err(err, errlen, "cannot create %s: %s", dir, strerror(errno));
        return -1;
    }
    d = opendir(dir);
    if (d == NULL) {
        set_err(err, errlen, "%s exists but cannot be opened: %s", dir, strerror(errno));
        return -1;
    }
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) { non_empty = 1; break; }
    }
    (void)closedir(d);
    if (non_empty && !overwrite) {
        set_err(err, errlen, "%s is not empty (results of an earlier run?); use --overwrite or a new directory", dir);
        return -1;
    }
    return 0;
}

int cg_check_new_file(const char *path, int overwrite, char *err, size_t errlen)
{
    struct stat st;
    if (overwrite || stat(path, &st) != 0) return 0;
    set_err(err, errlen, "%s already exists; use --overwrite or another name", path);
    return -1;
}

int cg_copy_file(const char *src, const char *dst)
{
    char buf[4096];
    size_t n;
    int bad = 0;
    FILE *in = fopen(src, "rb");
    FILE *out;
    if (in == NULL) return -1;
    out = fopen(dst, "wb");
    if (out == NULL) { (void)fclose(in); return -1; }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0u) {
        if (fwrite(buf, 1, n, out) != n) { bad = 1; break; }
    }
    if (ferror(in)) bad = 1;
    if (fclose(in) != 0) bad = 1;
    if (fclose(out) != 0) bad = 1;
    return bad ? -1 : 0;
}
