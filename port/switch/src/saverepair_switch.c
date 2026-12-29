/* reWW: profiles that version 2.1 and earlier left "damaged" after the ending film.
 *
 * Every file of a profile (options.cfg, keep_space.ksf, *.sav) is: its length (4 bytes), a signature (20 bytes, HMAC-SHA1 over the
 * rest), the content. The signature key is XboxSignatureKey, sixteen zeros in this port. Up to version 2.1 that key lay in memory the
 * ending films load their file into (xbox_memory_layout.h, XBOX_KERNEL_DATA_BASE), so whatever the game wrote after an ending was
 * signed with sixteen bytes of the film instead, and the game refused it at the next start: "The Profile ... is damaged"; recovering
 * it cost the unlocked extras. The content is intact, and the signature proves it: a file whose signature is right for the film's
 * bytes (read from the player's own film files, nothing of the game is in here) gets the signature with the proper key. Files that
 * fit neither key are left alone. Costs one read of 44 bytes per profile at a start; every file is looked at once per card (marker
 * file) and whenever a profile's options.cfg does not fit. RESOT_SAVE_REPAIR=0 = off, 2 = look at every file now. */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "host_files.h"
#ifdef RESOT_REPAIR_TEST            /* on the computer: devdata/tools/ww_ending/repairtest.sh */
#include <CommonCrypto/CommonHMAC.h>
static void sign(const unsigned char *key, const unsigned char *d, size_t n, unsigned char *out) { CCHmac(kCCHmacAlgSHA1, key, 16, d, n, out); }
#else
#include "platform/win32_compat.h"
#include "kernel.h"
static void sign(const unsigned char *key, const unsigned char *d, size_t n, unsigned char *out) { xbox_XcHMAC(key, 16, d, (ULONG)n, NULL, 0, out); }
#endif

/* what lay at 0x00740110 after the ending film: these sixteen bytes of its file (measured 2026-12-29). Should another film or another
 * place in it have ended up there, search() finds it: options.cfg is so small that every place in a film's beginning can be tried. */
static const struct { const char *film; long at; } s_wrong[] = {
    { "CINE0005.bik", 0x37A98 },
    { "CINE0004.bik", -1 },
};
#define FILMS ((int)(sizeof s_wrong / sizeof s_wrong[0]))
#define SEARCH_BYTES 0x80000
static unsigned char s_key[FILMS + 1][16];
static int s_keys = -1;      /* -1 not read yet; how many are known */
static int s_searched;

static int open_film(const char *game_dir, int i)
{
    static const char *const way[] = { "video", "30fps", "cine" };
    char dir[1024], next[1024];
    snprintf(dir, sizeof dir, "%s", game_dir);
    for (int k = 0; k < 3; k++) {
        if (resot_path_kind(dir, way[k], next, sizeof next) != 2) return -1;
        memcpy(dir, next, sizeof dir);
    }
    return resot_path_kind(dir, s_wrong[i].film, next, sizeof next) == 1 ? open(next, O_RDONLY) : -1;
}

static void read_keys(const char *game_dir)
{
    s_keys = 0;
    for (int i = 0; i < FILMS; i++) {
        int fd;
        if (s_wrong[i].at < 0 || (fd = open_film(game_dir, i)) < 0) continue;
        if (lseek(fd, s_wrong[i].at, SEEK_SET) == s_wrong[i].at && read(fd, s_key[s_keys], 16) == 16) s_keys++;
        close(fd);
    }
}

/* the content d (n bytes) has the signature want: is its key somewhere in the beginning of a film? Then it joins the known ones */
static int search(const char *game_dir, const unsigned char *d, size_t n, const unsigned char *want)
{
    unsigned char *b, sum[20];
    int found = 0;
    if (s_searched || !(b = malloc(SEARCH_BYTES))) return 0;
    s_searched = 1;
    for (int i = 0; i < FILMS && !found; i++) {
        int fd = open_film(game_dir, i);
        ssize_t got = fd < 0 ? 0 : read(fd, b, SEARCH_BYTES);
        if (fd >= 0) close(fd);
        for (long at = 0; at + 16 <= got; at += 4) {
            sign(b + at, d, n, sum);
            if (memcmp(sum, want, 20)) continue;
            memcpy(s_key[s_keys++], b + at, 16);
            fprintf(stderr, "[SAVE] key found in %s at 0x%lX\n", s_wrong[i].film, at);
            found = 1;
            break;
        }
    }
    free(b);
    return found;
}

/* 1 = right, 2 = was signed with a film's bytes and is right now, 0 = neither, or not such a file */
static int look_at(const char *path, const char *game_dir)
{
    static const unsigned char zero[16];
    unsigned char *d = NULL, sum[20];
    struct stat st;
    int fd = open(path, O_RDONLY), r = 0;
    unsigned len;
    if (fd < 0) return 0;
    if (fstat(fd, &st) == 0 && st.st_size > 24 && st.st_size < (32 << 20) && (d = malloc((size_t)st.st_size))) {
        size_t got = 0; ssize_t n;
        while (got < (size_t)st.st_size && (n = read(fd, d + got, (size_t)st.st_size - got)) > 0) got += (size_t)n;
        memcpy(&len, d, 4);
        if (got == (size_t)st.st_size && len == (unsigned)st.st_size) {
            sign(zero, d + 24, got - 24, sum);
            if (!memcmp(sum, d + 4, 20)) r = 1;
            else {
                int k;
                if (s_keys < 0) read_keys(game_dir);
                for (k = 0; k < s_keys; k++) {
                    sign(s_key[k], d + 24, got - 24, sum);
                    if (!memcmp(sum, d + 4, 20)) break;
                }
                if (k < s_keys || (got <= 64 && search(game_dir, d + 24, got - 24, d + 4))) {
                    sign(zero, d + 24, got - 24, sum);
                    int out = open(path, O_WRONLY);
                    if (out >= 0) {
                        if (lseek(out, 4, SEEK_SET) == 4 && write(out, sum, 20) == 20) r = 2;
                        if (close(out) != 0) r = 0;
                    }
                    fprintf(stderr, "[SAVE] %s was signed during an ending film: %s\n", path, r == 2 ? "repaired" : "could NOT be repaired");
                }
            }
        }
    }
    free(d);
    close(fd);
    return r;
}

void resot_nx_repair_profiles(const char *game_dir, const char *save_dir)
{
    char title[1024], mark[1024], path[2048];
    const char *e = getenv("RESOT_SAVE_REPAIR");
    struct stat st;
    struct dirent *p, *f;
    DIR *all, *one;
    int every, profiles = 0, files = 0, repaired = 0, bad = 0;
    if (e && *e == '0') return;
    snprintf(title, sizeof title, "%s/UDATA/5553003b", save_dir);
    snprintf(mark, sizeof mark, "%s/signatures-checked.txt", save_dir);
    every = (e && *e == '2') || stat(mark, &st) != 0;
    if (!(all = opendir(title))) return;
    while ((p = readdir(all))) {
        int whole = every, r;
        if (p->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s/options.cfg", title, p->d_name);
        if (stat(path, &st) != 0) continue;
        profiles++; files++;
        r = look_at(path, game_dir);
        if (r != 1) { whole = 1; if (r == 2) repaired++; else bad++; }
        if (!whole) continue;
        snprintf(path, sizeof path, "%s/%s", title, p->d_name);
        if (!(one = opendir(path))) continue;
        while ((f = readdir(one))) {
            const size_t n = strlen(f->d_name);
            if (n < 5 || (strcasecmp(f->d_name + n - 4, ".sav") && strcasecmp(f->d_name + n - 4, ".ksf"))) continue;
            snprintf(path, sizeof path, "%s/%s/%s", title, p->d_name, f->d_name);
            files++;
            r = look_at(path, game_dir);
            if (r == 2) repaired++; else if (!r) bad++;
        }
        closedir(one);
    }
    closedir(all);
    if (every) { FILE *m = fopen(mark, "w"); if (m) { fprintf(m, "%d files, %d repaired\n", files, repaired); fclose(m); } }
    fprintf(stderr, "[SAVE] signatures: %d profiles, %d files looked at, %d repaired, %d wrong\n", profiles, files, repaired, bad);
}
