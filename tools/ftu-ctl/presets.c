#include "presets.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define SEP '\\'
#else
#include <dirent.h>
#include <sys/stat.h>
#define SEP '/'
#endif

int ftu_preset_dir(char *buf, size_t n) {
    const char *o = getenv("FTU_PRESET_DIR");
    int r;
    if (o && *o) r = snprintf(buf, n, "%s", o);
    else {
#if defined(_WIN32)
        const char *a = getenv("APPDATA");
        if (!a || !*a) return -1;
        r = snprintf(buf, n, "%s\\open-ftu\\Presets", a);
#elif defined(__APPLE__)
        const char *h = getenv("HOME");
        if (!h || !*h) return -1;
        r = snprintf(buf, n, "%s/Library/Application Support/open-ftu/Presets", h);
#else
        const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
        if (x && *x) r = snprintf(buf, n, "%s/open-ftu/presets", x);
        else if (h && *h) r = snprintf(buf, n, "%s/.config/open-ftu/presets", h);
        else return -1;
#endif
    }
    return (r < 0 || (size_t)r >= n) ? -1 : 0;
}

static int mkdir1(const char *p) {
#ifdef _WIN32
    return (_mkdir(p) == 0 || errno == EEXIST) ? 0 : -1;
#else
    return (mkdir(p, 0755) == 0 || errno == EEXIST) ? 0 : -1;
#endif
}

int ftu_preset_dir_create(void) {
    char p[1024];
    if (ftu_preset_dir(p, sizeof p)) return -1;
    for (char *s = p + 1; *s; s++) {
        if (*s == '/' || *s == '\\') {
            char c = *s;
            *s = 0;
            if (s[-1] != ':' && mkdir1(p)) { *s = c; return -1; }
            *s = c;
        }
    }
    return mkdir1(p);
}

int ftu_preset_is_name(const char *a) {
    if (!a || !*a || !strcmp(a, "-") || a[0] == '.') return 0;
    return !strpbrk(a, "/\\:") && !strchr(a, '.');
}

int ftu_preset_path(const char *name, char *buf, size_t n) {
    char d[1024];
    if (ftu_preset_dir(d, sizeof d)) return -1;
    int r = snprintf(buf, n, "%s%c%s%s", d, SEP, name, FTU_PRESET_EXT);
    return (r < 0 || (size_t)r >= n) ? -1 : 0;
}

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int ftu_preset_list(FILE *out) {
    char d[1024];
    if (ftu_preset_dir(d, sizeof d)) return -1;
    char *names[512];
    int n = 0;
    size_t el = strlen(FTU_PRESET_EXT);
#ifdef _WIN32
    char pat[1100];
    snprintf(pat, sizeof pat, "%s\\*%s", d, FTU_PRESET_EXT);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        size_t l = strlen(fd.cFileName);
        if (n < 512 && l > el) { names[n] = _strdup(fd.cFileName); if (names[n]) names[n++][l - el] = 0; }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *dir = opendir(d);
    if (!dir) return errno == ENOENT ? 0 : -1;
    struct dirent *e;
    while ((e = readdir(dir)) && n < 512) {
        size_t l = strlen(e->d_name);
        if (l > el && e->d_name[0] != '.' && !strcmp(e->d_name + l - el, FTU_PRESET_EXT)) {
            names[n] = strdup(e->d_name);
            if (names[n]) names[n++][l - el] = 0;
        }
    }
    closedir(dir);
#endif
    qsort(names, (size_t)n, sizeof *names, cmp);
    for (int i = 0; i < n; i++) { fprintf(out, "%s\n", names[i]); free(names[i]); }
    return n;
}
