// Host storage backend: BASIC LOAD/SAVE map to real files in the current
// directory, so the feature can be tested natively. Mirrors the target FAT
// backend's storage.h API.
//
// Like FAT, names are matched case-insensitively: LOAD "PIC.PNG" finds pic.png,
// and SAVE over an existing file of another case replaces it rather than making
// a second one. An exact match always wins, so this costs nothing in the usual
// case. (See host_path.)
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include "storage.h"
#include "console.h"

int stg_init(void) { return 0; }

// Resolve `name` the way FAT would: if it exists as written, use it; otherwise
// walk it one component at a time, replacing each component that does not exist
// exactly by a case-insensitive match from its directory. Components with no
// match are kept as written (so a new file is created under the given name).
// Returns `name` itself or `buf`.
static const char *host_path(const char *name, char *buf, size_t bufsz) {
    struct stat st;
    if (!name || !name[0] || stat(name, &st) == 0) return name;
    size_t o = 0;
    const char *p = name;
    if (*p == '/') { buf[o++] = '/'; while (*p == '/') p++; }
    while (*p) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char comp[256];
        if (n >= sizeof comp || o + n + 2 >= bufsz) return name;   // too long: as is
        memcpy(comp, p, n); comp[n] = 0;
        buf[o] = 0;
        char probe[4096];
        snprintf(probe, sizeof probe, "%s%s", o ? buf : "", comp);
        if (stat(probe, &st) != 0 && strcmp(comp, ".") && strcmp(comp, "..")) {
            DIR *d = opendir(o ? buf : ".");
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)))
                    if (!strcasecmp(de->d_name, comp) && strlen(de->d_name) == n) {
                        memcpy(comp, de->d_name, n);
                        break;
                    }
                closedir(d);
            }
        }
        memcpy(buf + o, comp, n); o += n;
        p += n;
        if (*p == '/') { buf[o++] = '/'; while (*p == '/') p++; }
    }
    buf[o] = 0;
    return buf;
}
#define HOST_PATH(n) char n##_buf[4096]; n = host_path(n, n##_buf, sizeof n##_buf)

int stg_read(const char *name, char *buf, int maxlen) {
    HOST_PATH(name);
    FILE *f = fopen(name, "rb");
    if (!f) return STG_ENOTFOUND;
    int n = (int)fread(buf, 1, maxlen, f);
    fclose(f);
    return n;
}

int stg_write(const char *name, const char *data, int len) {
    HOST_PATH(name);
    FILE *f = fopen(name, "wb");
    if (!f) return STG_EIO;
    int n = (int)fwrite(data, 1, len, f);
    fclose(f);
    return (n == len) ? 0 : STG_EIO;
}

int stg_delete(const char *name) {
    HOST_PATH(name);
    return remove(name) == 0 ? 0 : STG_ENOTFOUND;
}

// --- byte-level channels (stdio) --------------------------------------------
#define STG_MAX_FILES 4
static FILE *chan[STG_MAX_FILES];

int stg_open(const char *name, int mode) {
    int idx = -1;
    for (int i = 0; i < STG_MAX_FILES; i++) if (!chan[i]) { idx = i; break; }
    if (idx < 0) return 0;
    HOST_PATH(name);
    const char *m = (mode == STG_M_READ)  ? "rb"
                  : (mode == STG_M_WRITE)  ? "wb+"
                                           : "r+b";   // STG_M_UPDATE
    FILE *f = fopen(name, m);
    if (!f) return 0;                                 // not found / failed
    chan[idx] = f;
    return idx + 1;
}

static FILE *hnd(int ch) {
    if (ch < 1 || ch > STG_MAX_FILES) return 0;
    return chan[ch - 1];
}

int stg_close(int ch) {
    FILE *f = hnd(ch);
    if (!f) return STG_EBADF;
    fclose(f);
    chan[ch - 1] = 0;
    return 0;
}

void stg_close_all(void) {
    for (int i = 0; i < STG_MAX_FILES; i++)
        if (chan[i]) { fclose(chan[i]); chan[i] = 0; }
}

int stg_getb(int ch) {
    FILE *f = hnd(ch);
    if (!f) return STG_EBADF;
    int c = fgetc(f);
    return (c == EOF) ? -1 : c;
}

int stg_readn(int ch, void *buf, int n) {
    FILE *f = hnd(ch);
    if (!f) return STG_EBADF;
    if (n < 0) return 0;
    return (int)fread(buf, 1, (size_t)n, f);
}

int stg_putb(int ch, int byte) {
    FILE *f = hnd(ch);
    if (!f) return STG_EBADF;
    return (fputc(byte & 0xFF, f) == EOF) ? STG_EIO : 0;
}

long stg_size(int ch) {
    FILE *f = hnd(ch);
    if (!f) return STG_EBADF;
    long cur = ftell(f);
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    fseek(f, cur, SEEK_SET);
    return end;
}

long stg_tell(int ch) {
    FILE *f = hnd(ch);
    if (!f) return STG_EBADF;
    return ftell(f);
}

int stg_seek(int ch, long pos) {
    FILE *f = hnd(ch);
    if (!f) return STG_EBADF;
    return fseek(f, pos, SEEK_SET) == 0 ? 0 : STG_EIO;
}

int stg_eof(int ch) {
    FILE *f = hnd(ch);
    if (!f) return 1;
    return ftell(f) >= stg_size(ch);
}

void stg_dir(void) {
    DIR *d = opendir(".");
    if (!d) { con_puts("No disk\n"); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        con_puts(e->d_name);
        if (e->d_type == DT_DIR) con_puts("  <DIR>");
        con_putc('\n');
    }
    closedir(d);
}

// --- directories (map to the real filesystem) -------------------------------
int stg_mkdir(const char *path) {
    HOST_PATH(path);
    if (mkdir(path, 0777) == 0) return 0;
    return (errno == EEXIST) ? STG_EEXIST : STG_EIO;
}

int stg_rmdir(const char *path) {
    HOST_PATH(path);
    if (rmdir(path) == 0) return 0;
    if (errno == ENOTEMPTY || errno == EEXIST) return STG_ENOTEMPTY;
    if (errno == ENOENT) return STG_ENOTFOUND;
    return STG_EIO;
}

int stg_chdir(const char *path) {
    HOST_PATH(path);
    return chdir(path) == 0 ? 0 : STG_ENOTFOUND;
}

const char *stg_cwd(void) {
    static char cwdbuf[1024];
    return getcwd(cwdbuf, sizeof cwdbuf) ? cwdbuf : "/";
}

// --- directory enumeration --------------------------------------------------
static DIR *enum_d;
static char enum_dir[1024];

int stg_diropen(const char *path) {
    if (enum_d) { closedir(enum_d); enum_d = NULL; }
    const char *p = (path && path[0]) ? path : ".";
    char p_buf[4096]; p = host_path(p, p_buf, sizeof p_buf);
    enum_d = opendir(p);
    if (!enum_d) return STG_ENOTFOUND;
    snprintf(enum_dir, sizeof enum_dir, "%s", p);
    return 0;
}

int stg_dirnext(stg_dirent *out) {
    if (!enum_d) return STG_EBADF;
    struct dirent *e;
    while ((e = readdir(enum_d))) {
        if (e->d_name[0] == '.') continue;                  // skip hidden + "." / ".."
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", enum_dir, e->d_name);
        struct stat st;
        int have = (stat(full, &st) == 0);
        int isdir = (e->d_type == DT_DIR) || (have && S_ISDIR(st.st_mode));
        size_t k = 0;                                       // truncate to the 8.3-sized field
        for (; e->d_name[k] && k < sizeof out->name - 1; k++) out->name[k] = e->d_name[k];
        out->name[k] = 0;
        out->is_dir = isdir ? 1 : 0;
        out->size   = (have && !isdir) ? (long)st.st_size : 0;
        if (have) {
            struct tm tmv;
            localtime_r(&st.st_mtime, &tmv);
            out->year = tmv.tm_year + 1900; out->month = tmv.tm_mon + 1; out->day = tmv.tm_mday;
            out->hour = tmv.tm_hour;        out->minute = tmv.tm_min;
        } else {
            out->year = out->month = out->day = out->hour = out->minute = 0;
        }
        return 1;
    }
    closedir(enum_d); enum_d = NULL;
    return 0;
}
