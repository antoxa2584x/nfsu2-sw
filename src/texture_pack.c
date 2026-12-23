/*
 * Texture packs: DDS files that replace the title's textures, by name.
 *
 * PC texture packs for NFSU2 (e.g. "Vanilla HD Textures", a folder
 * NFSU2_LiveTextures of <NAME>.dds) name each file after the texture it
 * replaces. The Xbox keeps its textures in TPK packs inside the ZZDATA
 * files: an info chunk (0xB3310000) with one 0x7C-byte TextureInfo per
 * texture (0x33310004: +0x0C debug name, 23 characters at most, +0x24 name
 * hash = bStringHash of the full name, +0x30 offset of its pixels,
 * +0x44/+0x46 width/height) and a data chunk (0xB3320000; the pixels from
 * 0x80 past the 0x33320002 header).
 *
 * The game does not keep those structures around the textures it uses:
 * the world streams in as ranges of pixels read out of the middle of its
 * TPKs into texture memory. But the pixels it samples are the bytes on the
 * disc. So textures are recognised by content: at boot a thread walks the
 * ZZDATA files' TPKs once and, for every texture the pack has (by name
 * hash, or by the debug name for names the pack's file names cut short),
 * notes its size and the first 32 bytes of its pixels. The renderer asks
 * nfsu2_texpack lookup(va, w, h) for every texture it uploads: the same
 * size and bytes -> that pack file. Fingerprints shared by textures with
 * different replacements are dropped. The index is kept in
 * <pack>/nfsu2x_texpack.idx and rebuilt when the pack or the disc changes.
 *
 * Compressed TPKs (0x33310003, JDLZ: the front end, global textures) are
 * not indexed yet.
 *
 * NFSU2_TEXTURE_PACK=<folder> (default "textures" next to the game, the
 * Switch's sdmc:/switch/nfsu2x/textures): every .dds in it and up to two
 * folder levels below; NFSU2_TEXTURE_PACK=0 off. Vulkan builds only.
 * NFSU2_TEXPACK_TRACE=1 logs every texture asked about once.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(NFSU2_VULKAN) || defined(_WIN32)
void nfsu2_texture_pack_init(const char *game_dir)
{
    const char *dir = getenv("NFSU2_TEXTURE_PACK");
    (void)game_dir;
    if (dir && *dir && strcmp(dir, "0"))
        printf("[texpack] %s: texture packs need the Vulkan build\n", dir);
}
#else
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

/* xbox_memory_layout.h */
ptrdiff_t xbox_GetMemoryOffset(void);
/* nv2a_vk.c: asked for every texture it uploads. */
extern int (*nv2a_vk_texpack_lookup)(uint32_t va, uint32_t w, uint32_t h, const char **path);

#define TPK_ID        0xB3300000u
#define TPK_INFO      0xB3310000u
#define TPK_INFOS     0x33310004u
#define TPK_DATA      0xB3320000u
#define TPK_PIXELS    0x33320002u
#define INFO_SIZE     0x7Cu
#define IDX_MAGIC     0x32585054u   /* "TPX2" */
#define FULL_MAX      4096u         /* bytes the second fingerprint covers at most */

typedef struct { uint32_t hash; char *path; } PackFile;
static PackFile *s_files;
static int       s_nfiles, s_capfiles;

/* Size + first 32 bytes (fp), confirmed by the first `full` bytes (fp2:
 * blank or transparent starts are common) -> pack file; -1 = ambiguous. */
typedef struct { uint64_t fp, fp2; uint32_t wh, full; int32_t file, pad; } Entry;
static Entry   *s_idx;              /* open addressing, s_idx_size a power of two */
static uint32_t s_idx_size, s_idx_n;
static volatile int s_ready;        /* the index is built (read-only from then on) */
static int      s_trace;
static uint32_t s_hits;
static char     s_game_dir[512], s_pack_dir[512];

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* EA's bStringHash, on the name in capitals. */
static uint32_t name_hash(const char *s, size_t n)
{
    uint32_t h = 0xFFFFFFFFu;
    size_t i;
    for (i = 0; i < n && s[i]; i++)
        h = h * 33u + (uint8_t)toupper((unsigned char)s[i]);
    return h;
}

static uint64_t fnv(const uint8_t *p, uint32_t n)
{
    uint64_t h = 14695981039346656037ull;
    uint32_t i;
    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ull;
    return h | 1;                   /* 0 marks a free slot */
}

static uint64_t fingerprint(const uint8_t *p) { return fnv(p, 32); }

static int file_cmp(const void *a, const void *b)
{
    uint32_t x = ((const PackFile *)a)->hash, y = ((const PackFile *)b)->hash;
    return x < y ? -1 : x > y;
}

static int file_find(uint32_t hash)
{
    int lo = 0, hi = s_nfiles - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (s_files[m].hash == hash) return m;
        if (s_files[m].hash < hash) lo = m + 1; else hi = m - 1;
    }
    return -1;
}

static void scan_dir(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        char *path;
        struct stat st;
        if (e->d_name[0] == '.')
            continue;
        path = malloc(strlen(dir) + n + 2);
        if (!path)
            break;
        sprintf(path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0) {
            free(path);
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth < 2)
                scan_dir(path, depth + 1);
            free(path);
        } else if (n > 4 && !strcasecmp(e->d_name + n - 4, ".dds")) {
            if (s_nfiles == s_capfiles) {
                PackFile *nf;
                s_capfiles = s_capfiles ? s_capfiles * 2 : 1024;
                nf = realloc(s_files, (size_t)s_capfiles * sizeof *nf);
                if (!nf) { free(path); break; }
                s_files = nf;
            }
            s_files[s_nfiles].hash = name_hash(e->d_name, n - 4);
            s_files[s_nfiles].path = path;
            s_nfiles++;
        } else {
            free(path);
        }
    }
    closedir(d);
}

static void idx_put(const Entry *e)
{
    uint32_t i;
    if (s_idx_n * 2 >= s_idx_size) {    /* grow */
        Entry *old = s_idx;
        uint32_t osz = s_idx_size, k;
        s_idx_size = osz ? osz * 2 : 4096;
        s_idx = calloc(s_idx_size, sizeof *s_idx);
        s_idx_n = 0;
        for (k = 0; k < osz; k++)
            if (old[k].fp)
                idx_put(&old[k]);
        free(old);
    }
    for (i = (uint32_t)(e->fp >> 32) & (s_idx_size - 1); s_idx[i].fp; i = (i + 1) & (s_idx_size - 1))
        if (s_idx[i].fp == e->fp && s_idx[i].wh == e->wh && s_idx[i].fp2 == e->fp2
            && s_idx[i].full == e->full) {
            if (s_idx[i].file >= 0 && s_idx[i].file != e->file
                && s_files[s_idx[i].file].hash != s_files[e->file].hash)
                s_idx[i].file = -1;         /* two replacements share it */
            return;
        }
    s_idx[i] = *e;
    s_idx_n++;
}

/* A TPK at file offset t (size bytes after its header) in f: index the
 * textures the pack has. */
static uint32_t index_tpk(FILE *f, int64_t t, uint32_t size)
{
    uint8_t hd[8];
    uint8_t *info = NULL;
    uint32_t at = 8, info_size = 0, ninfo = 0, i, done = 0;
    int64_t pixels = -1, info_at = 0;

    /* top level: [pad] [info container] [pad] [data container] */
    while (at + 8 <= 8 + size) {
        uint32_t id, cs;
        if (fseeko(f, t + at, SEEK_SET) || fread(hd, 1, 8, f) != 8)
            break;
        id = rd32(hd);
        cs = rd32(hd + 4);
        if (id == TPK_INFO) {
            uint32_t o = at + 8;
            while (o + 8 <= at + 8 + cs) {
                uint8_t h2[8];
                if (fseeko(f, t + o, SEEK_SET) || fread(h2, 1, 8, f) != 8)
                    break;
                if (rd32(h2) == TPK_INFOS && rd32(h2 + 4) < (4u << 20)) {
                    info_at = t + o + 8;
                    info_size = rd32(h2 + 4);
                }
                o += 8 + rd32(h2 + 4);
            }
        } else if (id == TPK_DATA) {
            uint32_t o = at + 8;
            while (o + 8 <= at + 8 + cs && o < at + 0x200) {
                uint8_t h2[8];
                if (fseeko(f, t + o, SEEK_SET) || fread(h2, 1, 8, f) != 8)
                    break;
                if (rd32(h2) == TPK_PIXELS) {
                    pixels = t + o + 0x80;
                    break;
                }
                o += 8 + rd32(h2 + 4);
            }
            break;
        }
        at += 8 + cs;
    }
    if (!info_size || pixels < 0 || !(info = malloc(info_size)))
        return 0;
    if (fseeko(f, info_at, SEEK_SET) == 0 && fread(info, 1, info_size, f) == info_size)
        ninfo = info_size / INFO_SIZE;
    for (i = 0; i < ninfo; i++) {
        const uint8_t *e = info + i * INFO_SIZE;
        uint8_t px[FULL_MAX];
        uint32_t full = rd32(e + 0x38);     /* ImageSize: every level */
        Entry ne;
        int file = file_find(rd32(e + 0x24));
        if (file < 0)
            file = file_find(name_hash((const char *)e + 0x0C, 23));
        if (full > FULL_MAX) full = FULL_MAX;
        if (file < 0 || full < 32 || fseeko(f, pixels + rd32(e + 0x30), SEEK_SET)
            || fread(px, 1, full, f) != full)
            continue;
        memset(&ne, 0, sizeof ne);
        ne.fp = fingerprint(px);
        ne.fp2 = fnv(px, full);
        ne.full = full;
        ne.wh = (uint32_t)rd16(e + 0x44) << 16 | rd16(e + 0x46);
        ne.file = file;
        idx_put(&ne);
        done++;
    }
    free(info);
    return done;
}

/* What the index depends on: the pack's names and the data files' sizes. */
static uint64_t sources_key(void)
{
    uint64_t k = 14695981039346656037ull;
    char path[700];
    struct stat st;
    int i;
    for (i = 0; i < s_nfiles; i++)
        k = (k ^ s_files[i].hash) * 1099511628211ull;
    for (i = 0; i < 10; i++) {
        snprintf(path, sizeof path, "%s/NFSUNDER/ZZDATA%d.BIN", s_game_dir, i);
        if (!stat(path, &st))
            k = (k ^ (uint64_t)st.st_size) * 1099511628211ull;
    }
    return k;
}

static int load_index(uint64_t key)
{
    char path[700];
    FILE *f;
    uint32_t hd[2], n, i;
    uint64_t k;
    snprintf(path, sizeof path, "%s/nfsu2x_texpack.idx", s_pack_dir);
    if (!(f = fopen(path, "rb")))
        return 0;
    if (fread(hd, 4, 2, f) != 2 || hd[0] != IDX_MAGIC || fread(&k, 8, 1, f) != 1 || k != key) {
        fclose(f);
        return 0;
    }
    n = hd[1];
    for (i = 0; i < n; i++) {
        Entry e;
        if (fread(&e, sizeof e, 1, f) != 1 || e.file >= s_nfiles)
            break;
        if (e.file >= 0)
            idx_put(&e);
    }
    fclose(f);
    return i == n;
}

static void save_index(uint64_t key)
{
    char path[700];
    FILE *f;
    uint32_t hd[2] = { IDX_MAGIC, 0 }, i;
    snprintf(path, sizeof path, "%s/nfsu2x_texpack.idx", s_pack_dir);
    if (!(f = fopen(path, "wb")))
        return;
    for (i = 0; i < s_idx_size; i++)
        hd[1] += s_idx[i].fp && s_idx[i].file >= 0;
    fwrite(hd, 4, 2, f);
    fwrite(&key, 8, 1, f);
    for (i = 0; i < s_idx_size; i++)
        if (s_idx[i].fp && s_idx[i].file >= 0)
            fwrite(&s_idx[i], sizeof s_idx[i], 1, f);
    fclose(f);
}

static void *build_index(void *arg)
{
    enum { BUF = 8 << 20 };
    uint64_t key = sources_key();
    struct timespec t0, t1;
    uint8_t *buf;
    uint32_t tpks = 0, texs = 0;
    int z;

    (void)arg;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (load_index(key)) {
        printf("[texpack] index: %u textures (nfsu2x_texpack.idx)\n", s_idx_n);
        s_ready = 1;
        return NULL;
    }
    if (!(buf = malloc(BUF)))
        return NULL;
    for (z = 0; z < 10; z++) {
        char path[700];
        FILE *f, *g;
        int64_t base = 0;
        size_t got;
        snprintf(path, sizeof path, "%s/NFSUNDER/ZZDATA%d.BIN", s_game_dir, z);
        if (!(f = fopen(path, "rb")))
            continue;
        g = fopen(path, "rb");              /* second handle for the TPKs */
        /* TPKs start on 0x80 boundaries */
        while ((got = fread(buf, 1, BUF, f)) >= 8) {
            size_t i;
            for (i = 0; i + 8 <= got; i += 0x80)
                if (rd32(buf + i) == TPK_ID) {
                    uint32_t size = rd32(buf + i + 4);
                    if (size > 0x100 && size < 0x4000000 && g) {
                        texs += index_tpk(g, base + (int64_t)i, size);
                        tpks++;
                    }
                }
            base += (int64_t)got;
        }
        fclose(f);
        if (g) fclose(g);
    }
    free(buf);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("[texpack] index built: %u TPKs, %u pack textures found, %u fingerprints, %.1f s\n",
           tpks, texs, s_idx_n, (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9);
    save_index(key);
    s_ready = 1;
    return NULL;
}

/* Answers by address, size and first 32 bytes, so the longer fingerprint
 * is taken once per texture, not at every draw (the renderer's thread
 * only). */
#define ANSWERS 4096
static struct { uint64_t fp; uint32_t va, wh; int32_t file; } s_answer[ANSWERS];

/* The pack file for the texture at va (w x h), or -1. */
static int lookup(uint32_t va, uint32_t w, uint32_t h, const char **path)
{
    const uint8_t *p = (const uint8_t *)xbox_GetMemoryOffset() + va;   /* as the renderer reads it */
    uint64_t fp;
    uint32_t i, wh = w << 16 | h, a;
    int file = -1;
    if (!s_ready || !s_idx_size)
        return -1;
    fp = fingerprint(p);
    a = ((va >> 4) ^ wh * 2654435761u) & (ANSWERS - 1);
    if (s_answer[a].fp == fp && s_answer[a].va == va && s_answer[a].wh == wh) {
        file = s_answer[a].file;
        if (file >= 0)
            *path = s_files[file].path;
        return file;
    }
    for (i = (uint32_t)(fp >> 32) & (s_idx_size - 1); s_idx[i].fp; i = (i + 1) & (s_idx_size - 1))
        if (s_idx[i].fp == fp && s_idx[i].wh == wh && fnv(p, s_idx[i].full) == s_idx[i].fp2) {
            file = s_idx[i].file;
            break;
        }
    s_answer[a].fp = fp;
    s_answer[a].va = va;
    s_answer[a].wh = wh;
    s_answer[a].file = file;
    if (file >= 0) {
        *path = s_files[file].path;
        if (s_trace || ++s_hits == 1) {
            static uint32_t seen[1024];
            static int nseen;
            int q;
            for (q = 0; q < nseen && seen[q] != (va & 0x0FFFFFFFu); q++) { }
            if (q == nseen && nseen < 1024) {
                seen[nseen++] = va & 0x0FFFFFFFu;
                printf("[texpack] %08X %ux%u -> %s\n", va, w, h, *path);
            }
        }
    }
    return file;
}

void nfsu2_texture_pack_init(const char *game_dir)
{
    const char *dir = getenv("NFSU2_TEXTURE_PACK");
#ifdef __SWITCH__
    const char *def = "sdmc:/switch/nfsu2x/textures";
#else
    const char *def = "textures";
#endif
    pthread_t th;
    if (dir && !strcmp(dir, "0"))
        return;
    if (!dir || !*dir)
        dir = def;
    s_trace = getenv("NFSU2_TEXPACK_TRACE") ? atoi(getenv("NFSU2_TEXPACK_TRACE")) : 0;
    scan_dir(dir, 0);
    if (!s_nfiles) {
        if (dir != def)
            printf("[texpack] no .dds files in %s\n", dir);
        return;
    }
    qsort(s_files, (size_t)s_nfiles, sizeof *s_files, file_cmp);
    snprintf(s_game_dir, sizeof s_game_dir, "%s", game_dir);
    snprintf(s_pack_dir, sizeof s_pack_dir, "%s", dir);
    printf("[texpack] %d textures from %s\n", s_nfiles, dir);
    nv2a_vk_texpack_lookup = lookup;
    if (pthread_create(&th, NULL, build_index, NULL) == 0)
        pthread_detach(th);
}
#endif
