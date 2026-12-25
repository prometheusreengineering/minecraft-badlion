/*
 * blunlock.c  --  Badlion cosmetic unlock + persistence (JVMTI native agent)
 * ===========================================================================
 *
 * Loaded into Badlion's JVM via `-agentpath` (through JAVA_TOOL_OPTIONS). It
 * does not touch the game's bytecode; instead it intercepts the handful of
 * *native* methods on `net.badlion.client.Wrapper` that decide cosmetic
 * ownership and equip state, using the JVMTI NativeMethodBind event to point
 * each one at a replacement C function here.
 *
 * What it does, in one sentence per hook:
 *   - getStoreItems        : append our full local catalog, so the client
 *                            *registers* every cosmetic (needed for settings).
 *   - getAvailableCosmetics: return a merged "you own everything" list, with
 *                            the player's equipped items marked active and
 *                            their saved settings injected.
 *   - enable/disableCosmetic (+Bulk): record the equip change locally and
 *                            answer success (never reaches the server).
 *   - updateCosmetic       : save the per-cosmetic setting locally and answer
 *                            success (passing it through makes the server
 *                            reject it and the client revert the change).
 *   - getWebPermissions    : add the Premium+ permission strings.
 *
 * The full catalog (every cosmetic the client can render) is built in-process
 * from the game's own blc/cosmetics/cosmetics.json on the first hook, so there
 * is no offline prep step; pre-built fullcatalog.json / fullstore.json in the
 * data dir are only a fallback.
 *
 * All state is local to this machine, in the shared Prometheus folder's badlion
 * subfolder -- %APPDATA%\.minecraft\prometheus\badlion by default, or
 * <PROMETHEUS_FOLDER>\badlion, the same convention the other Prometheus patches
 * use; an explicit -agentpath option overrides it (for development). It holds
 * equipped.txt, settings\*.json, dumps\<TYPE>\<ID>.json (one file per cosmetic,
 * like the Essential patch), and the optional catalog.json baseline and the
 * fallback catalogs above.
 *
 * A note on names: the client is ProGuard-obfuscated, so where a comment names
 * a game class it uses the obfuscated name (e.g. `aBQ` = a Cosmetic object,
 * `aMD` = the cosmetic-type enum). Those are just labels from the dumps.
 */

#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <process.h>

/* ========================================================================== */
/*  Globals                                                                   */
/* ========================================================================== */

static char      g_dir[MAX_PATH] = {0};   /* agent data dir (the -agentpath option) */
static jvmtiEnv *g_jvmti         = NULL;

/* The original native methods, saved so we can call through where we need the
 * real result (o_ = "original"). Two JNI signatures appear:
 *   (String) -> String   and   () -> String                                  */
typedef jstring (JNICALL *fn_string_to_string)(JNIEnv*, jobject, jstring);
typedef jstring (JNICALL *fn_void_to_string)  (JNIEnv*, jobject);
static fn_string_to_string o_getAvail = NULL, o_enable = NULL, o_disable = NULL,
                           o_enableBulk = NULL, o_disableBulk = NULL, o_update = NULL;
static fn_void_to_string   o_getStore = NULL, o_webperm = NULL;

/* Guards every access to the catalog strings and the equipped/settings tables.
 * Hooks can run on more than one game thread. */
static CRITICAL_SECTION g_lock;

/* Cached catalog JSON. g_catalog/g_real come from the game at runtime; g_full
 * and g_fullstore are loaded once from disk at startup. */
static char *g_catalog   = NULL;   /* live store catalog (getStoreItems result) */
static char *g_real      = NULL;   /* the player's genuinely-owned list (getAvailableCosmetics) */
static char *g_full      = NULL;   /* full local render catalog, getAvailableCosmetics-shaped */
static char *g_fullstore = NULL;   /* full local render catalog, getStoreItems-shaped */

/* The player's equipped cosmetics, keyed by (id, type). An empty type matches
 * any type (used by the bulk path, which carries only ids). Persisted to
 * equipped.txt. */
typedef struct { int id; char type[32]; } equip_t;
static equip_t *g_equip = NULL;
static int      g_equip_n = 0, g_equip_cap = 0;

/* (id, type) pairs already written into the response, so the full-catalog pass
 * can skip duplicates. */
typedef struct { int id; char type[40]; } emit_t;

/* The player's saved per-cosmetic settings: the raw updateCosmetic argument
 * strings. Persisted one file per key under settings\. */
static char **g_set = NULL;
static int    g_set_n = 0, g_set_cap = 0;

/* ========================================================================== */
/*  Logging                                                                   */
/* ========================================================================== */

/* Create dir and every missing parent, like `mkdir -p`. */
static void make_dirs(const char *dir)
{
    char tmp[MAX_PATH];
    size_t len = strlen(dir);
    if (len == 0 || len >= sizeof(tmp))
        return;
    memcpy(tmp, dir, len + 1);
    size_t i;
    for (i = 1; i < len; i++) {
        if (tmp[i] == '\\' || tmp[i] == '/') {
            char sep = tmp[i];
            tmp[i] = 0;
            CreateDirectoryA(tmp, NULL);
            tmp[i] = sep;
        }
    }
    CreateDirectoryA(tmp, NULL);
}

static void logmsg(const char *msg)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\_unlock.log", g_dir);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

/* Logs a hook's raw argument (the args are small JSON blobs). Handy for seeing
 * unexpected payload shapes, e.g. a disable with no cosmeticId. */
static void logarg(const char *tag, const char *arg)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\_unlock.log", g_dir);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s ARG: %.900s\n", tag, arg ? arg : "(null)");
        fclose(f);
    }
}

static int catalog_type_of(int id, char *out, size_t out_sz);   /* forward decl */

/* ========================================================================== */
/*  Equipped set  (keyed by (id, type), one active cosmetic per type)         */
/* ========================================================================== */

/* Is (id, type) equipped? A stored entry with an empty type matches any type,
 * and a NULL/empty query type matches any stored type (both from the bulk path). */
static int equip_has(int id, const char *type)
{
    int i;
    for (i = 0; i < g_equip_n; i++) {
        if (g_equip[i].id != id)
            continue;
        if (!type || !type[0] || !g_equip[i].type[0] || !strcmp(g_equip[i].type, type))
            return 1;
    }
    return 0;
}

/* Write the equipped set to equipped.txt. Caller holds g_lock. */
static void equip_save_locked(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\equipped.txt", g_dir);
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    int i;
    for (i = 0; i < g_equip_n; i++)
        fprintf(f, "%d %s\n", g_equip[i].id, g_equip[i].type);
    fclose(f);
}

/* Append (id, type) to the equipped array, growing it as needed. Caller holds g_lock. */
static void equip_push_locked(int id, const char *type)
{
    if (g_equip_n == g_equip_cap) {
        g_equip_cap = g_equip_cap ? g_equip_cap * 2 : 16;
        g_equip = (equip_t *)realloc(g_equip, sizeof(equip_t) * g_equip_cap);
    }
    g_equip[g_equip_n].id = id;
    strncpy(g_equip[g_equip_n].type, type ? type : "", 31);
    g_equip[g_equip_n].type[31] = 0;
    g_equip_n++;
}

/* Equip (id, type): one cosmetic per type, so first drop any other item of this
 * type, then add this one if it isn't already present, then save. */
static void equip_add(int id, const char *type)
{
    EnterCriticalSection(&g_lock);
    if (id >= 0) {
        if (type && type[0]) {
            int i;
            for (i = 0; i < g_equip_n; ) {
                if (!strcmp(g_equip[i].type, type))
                    g_equip[i] = g_equip[--g_equip_n];   /* swap-remove */
                else
                    i++;
            }
        }
        int already = 0, i;
        for (i = 0; i < g_equip_n; i++) {
            if (g_equip[i].id == id && !strcmp(g_equip[i].type, type ? type : "")) {
                already = 1;
                break;
            }
        }
        if (!already)
            equip_push_locked(id, type);
        equip_save_locked();
    }
    LeaveCriticalSection(&g_lock);
}

/* Unequip a specific (id, type). A NULL/empty type removes every entry with that id. */
static void equip_remove(int id, const char *type)
{
    EnterCriticalSection(&g_lock);
    int i;
    for (i = 0; i < g_equip_n; ) {
        if (g_equip[i].id == id && (!type || !type[0] || !strcmp(g_equip[i].type, type)))
            g_equip[i] = g_equip[--g_equip_n];
        else
            i++;
    }
    equip_save_locked();
    LeaveCriticalSection(&g_lock);
}

/* Unequip a whole slot by type. The client disables a slot type-level:
 * disableCosmetic sends {"cosmeticType":"MASK"} with no id. */
static void equip_remove_type(const char *type)
{
    if (!type || !type[0])
        return;
    EnterCriticalSection(&g_lock);
    int i;
    for (i = 0; i < g_equip_n; ) {
        if (!strcmp(g_equip[i].type, type))
            g_equip[i] = g_equip[--g_equip_n];
        else
            i++;
    }
    equip_save_locked();
    LeaveCriticalSection(&g_lock);
}

/* Load equipped.txt into the equipped set at startup. */
static void equip_load(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\equipped.txt", g_dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return;

    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int  id;
        char type[32] = {0};
        int  fields = sscanf(line, "%d %31s", &id, type);
        if (fields < 1)
            continue;

        /* Migrate the old id-only file format by looking the type up. */
        if (fields < 2)
            catalog_type_of(id, type, sizeof(type));

        /* Keep one entry per type on load. */
        if (type[0]) {
            int i;
            for (i = 0; i < g_equip_n; ) {
                if (!strcmp(g_equip[i].type, type))
                    g_equip[i] = g_equip[--g_equip_n];
                else
                    i++;
            }
        }
        equip_push_locked(id, type);
    }
    fclose(f);
}

/* ========================================================================== */
/*  Per-cosmetic settings  (saved updateCosmetic arguments)                   */
/* ========================================================================== */

/*
 * A setting's storage key:
 *   - "id_<N>__<TYPE>"  when the arg names a concrete cosmetic (cosmetic >= 0)
 *   - "type_<TYPE>"     when it names cosmetic -1 ("the cosmetic open in the
 *                       settings editor")
 *
 * The type must be part of the id key because cosmeticIds repeat across types
 * (id 1 is both INSIDER_NAMETAG_ICON and INSIDER_NAMETAG_BORDER); an id-only key
 * let one type's settings overwrite another's.
 */
static void settings_key(const char *arg, char *out, size_t out_sz)
{
    out[0] = 0;

    /* cosmetic id */
    int id = -99;
    const char *c = strstr(arg, "\"cosmetic\"");
    if (c) {
        c += 10;
        while (*c && (*c == ':' || *c == ' '))
            c++;
        id = atoi(c);
    }

    /* type string */
    char type[64] = {0};
    const char *t = strstr(arg, "\"type\"");
    if (t) {
        t = strchr(t, ':');
        if (t) {
            t++;
            while (*t && (*t == ' ' || *t == '"'))
                t++;
            size_t i = 0;
            while (*t && *t != '"' && i < sizeof(type) - 1)
                type[i++] = *t++;
            type[i] = 0;
        }
    }

    if (id >= 0) {
        snprintf(out, out_sz, "id_%d__%s", id, type[0] ? type : "X");
        return;
    }
    if (type[0]) {
        snprintf(out, out_sz, "type_%s", type);
        return;
    }
    snprintf(out, out_sz, "unknown");
}

/* Store a setting in the in-memory table: replace the entry with the same key,
 * else append. Caller holds g_lock. */
static void set_mem_put(const char *arg)
{
    char key[96];
    settings_key(arg, key, sizeof(key));

    int i;
    for (i = 0; i < g_set_n; i++) {
        char existing_key[96];
        settings_key(g_set[i], existing_key, sizeof(existing_key));
        if (!strcmp(existing_key, key)) {
            free(g_set[i]);
            g_set[i] = _strdup(arg);
            return;
        }
    }

    if (g_set_n == g_set_cap) {
        g_set_cap = g_set_cap ? g_set_cap * 2 : 16;
        g_set = (char **)realloc(g_set, sizeof(char *) * g_set_cap);
    }
    g_set[g_set_n++] = _strdup(arg);
}

/* Persist a setting to disk (settings\<key>.json) and the in-memory table. */
static void settings_save(const char *arg)
{
    char key[96];
    settings_key(arg, key, sizeof(key));

    char dir[MAX_PATH];
    snprintf(dir, sizeof(dir), "%s\\settings", g_dir);
    CreateDirectoryA(dir, NULL);

    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s.json", dir, key);
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(arg, f);
        fclose(f);
    }

    /* Delete any legacy id-only file (from before keys included the type), so an
     * old cross-type collision clears itself. */
    const char *c = strstr(arg, "\"cosmetic\"");
    if (c) {
        c += 10;
        while (*c == ':' || *c == ' ')
            c++;
        int id = atoi(c);
        if (id >= 0) {
            char legacy[MAX_PATH];
            snprintf(legacy, sizeof(legacy), "%s\\id_%d.json", dir, id);
            remove(legacy);
        }
    }

    EnterCriticalSection(&g_lock);
    set_mem_put(arg);
    LeaveCriticalSection(&g_lock);
}

/* Load every settings\*.json into the in-memory table at startup. */
static void settings_load(void)
{
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\settings\\*.json", g_dir);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;

    do {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\settings\\%s", g_dir, fd.cFileName);
        FILE *f = fopen(path, "rb");
        if (!f)
            continue;

        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && n < 1024 * 1024) {
            char *buf = malloc((size_t)n + 1);
            if (buf) {
                size_t got = fread(buf, 1, (size_t)n, f);
                buf[got] = 0;
                EnterCriticalSection(&g_lock);
                set_mem_put(buf);
                LeaveCriticalSection(&g_lock);
                free(buf);
            }
        }
        fclose(f);
    } while (FindNextFileA(h, &fd));

    FindClose(h);
}

/* ========================================================================== */
/*  Catalog loading / caching                                                 */
/* ========================================================================== */

/* A response is usable if it has a cosmetics array and isn't an error (e.g. the
 * server's "rate_limited"). */
static int looks_ok(const char *s)
{
    return s && strstr(s, "\"cosmetics\"") && !strstr(s, "\"error\"");
}

/* Read a whole file into a freshly malloc'd buffer (NUL-terminated), or NULL. */
static char *read_file(const char *path, long max_size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = NULL;
    if (n > 0 && n < max_size) {
        buf = malloc((size_t)n + 1);
        if (buf) {
            size_t got = fread(buf, 1, (size_t)n, f);
            buf[got] = 0;
        }
    }
    fclose(f);
    return buf;
}

/* catalog.json is an optional baseline so the unlock works even before the game
 * calls getStoreItems once. */
static void load_catalog_file(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\catalog.json", g_dir);
    char *buf = read_file(path, 16 * 1024 * 1024);
    if (buf) {
        EnterCriticalSection(&g_lock);
        free(g_catalog);
        g_catalog = buf;
        LeaveCriticalSection(&g_lock);
    }
}

/* fullcatalog.json / fullstore.json are built offline (tools/build_fullcatalog.py)
 * from the game's own blc/cosmetics/cosmetics.json, so they list every cosmetic
 * the client has models/textures for, not just the purchasable store subset. */
static void load_full_file(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\fullcatalog.json", g_dir);
    char *buf = read_file(path, 32 * 1024 * 1024);
    if (buf) {
        EnterCriticalSection(&g_lock);
        free(g_full);
        g_full = buf;
        LeaveCriticalSection(&g_lock);
    }
}

static void load_fullstore_file(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\fullstore.json", g_dir);
    char *buf = read_file(path, 32 * 1024 * 1024);
    if (buf) {
        EnterCriticalSection(&g_lock);
        free(g_fullstore);
        g_fullstore = buf;
        LeaveCriticalSection(&g_lock);
    }
}

/* Cache a fresh getStoreItems result as the live catalog. */
static void cache_catalog(const char *s)
{
    if (!looks_ok(s))
        return;
    EnterCriticalSection(&g_lock);
    char *c = _strdup(s);
    if (c) {
        free(g_catalog);
        g_catalog = c;
    }
    LeaveCriticalSection(&g_lock);
}

/* Cache the player's genuinely-owned list, and also dump it to real_latest.json
 * (useful for seeing how configured items come back from the server). */
static void cache_real(const char *s)
{
    if (!looks_ok(s))
        return;
    EnterCriticalSection(&g_lock);
    char *c = _strdup(s);
    if (c) {
        free(g_real);
        g_real = c;
    }
    LeaveCriticalSection(&g_lock);

    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\real_latest.json", g_dir);
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(s, f);
        fclose(f);
    }
}

/* ========================================================================== */
/*  Minimal JSON scanning  (string- and nesting-aware, no JSON library)       */
/* ========================================================================== */

/* Find the content bounds of the "cosmetics":[ ... ] array in s.
 * On success *arr_start = index just after '[', *arr_end = index of ']'. */
static int find_cosmetics_array(const char *s, size_t *arr_start, size_t *arr_end)
{
    const char *key = strstr(s, "\"cosmetics\"");
    if (!key)
        return 0;
    const char *open = strchr(key, '[');
    if (!open)
        return 0;

    size_t i = (size_t)(open - s);
    int depth = 0, in_str = 0, esc = 0;
    for (; s[i]; i++) {
        char c = s[i];
        if (in_str) {
            if (esc)            esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"')  in_str = 0;
        } else {
            if (c == '"')       in_str = 1;
            else if (c == '[')  depth++;
            else if (c == ']') {
                depth--;
                if (depth == 0) {
                    *arr_start = (size_t)(open - s) + 1;
                    *arr_end   = i;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Find the next top-level {object} in arr[*pos .. len). On success sets
 * *obj_start and *obj_end to its brace bounds and advances *pos past it. */
static int next_object(const char *arr, size_t len, size_t *pos,
                       size_t *obj_start, size_t *obj_end)
{
    size_t i = *pos;
    while (i < len && arr[i] != '{')
        i++;
    if (i >= len)
        return 0;

    size_t start = i;
    int depth = 0, in_str = 0, esc = 0;
    for (; i < len; i++) {
        char c = arr[i];
        if (in_str) {
            if (esc)            esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"')  in_str = 0;
        } else {
            if (c == '"')       in_str = 1;
            else if (c == '{')  depth++;
            else if (c == '}') {
                depth--;
                if (depth == 0) { i++; break; }
            }
        }
    }
    *obj_start = start;
    *obj_end   = i;
    *pos       = i;
    return 1;
}

/* Read "cosmeticId":N from the object arr[obj_start .. obj_end), or -1. */
static int obj_id(const char *arr, size_t obj_start, size_t obj_end)
{
    const char *key = "\"cosmeticId\"";
    size_t kl = strlen(key);
    size_t i;
    for (i = obj_start; i + kl <= obj_end; i++) {
        if (memcmp(arr + i, key, kl) == 0) {
            i += kl;
            while (i < obj_end && (arr[i] == ':' || arr[i] == ' ' || arr[i] == '"'))
                i++;
            return atoi(arr + i);
        }
    }
    return -1;
}

/* Read "cosmeticType":"X" from the object into out. */
static void obj_type(const char *arr, size_t obj_start, size_t obj_end,
                     char *out, size_t out_sz)
{
    out[0] = 0;
    const char *key = "\"cosmeticType\":\"";
    size_t kl = strlen(key);
    size_t i;
    for (i = obj_start; i + kl <= obj_end; i++) {
        if (memcmp(arr + i, key, kl) == 0) {
            i += kl;
            size_t j = 0;
            while (i < obj_end && arr[i] != '"' && j < out_sz - 1)
                out[j++] = arr[i++];
            out[j] = 0;
            return;
        }
    }
}

/* Extract the "{...}" value of "extra_data" from a saved updateCosmetic arg,
 * as a freshly malloc'd string (braces included), or NULL. */
static char *extract_extra(const char *arg)
{
    const char *key = strstr(arg, "\"extra_data\":");
    if (!key)
        return NULL;
    const char *v = key + 13;
    while (*v == ' ')
        v++;
    if (*v != '{')
        return NULL;

    int depth = 0, in_str = 0, esc = 0;
    const char *p = v;
    for (; *p; p++) {
        char c = *p;
        if (in_str) {
            if (esc)            esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"')  in_str = 0;
        } else {
            if (c == '"')       in_str = 1;
            else if (c == '{')  depth++;
            else if (c == '}') {
                depth--;
                if (depth == 0) { p++; break; }
            }
        }
    }
    size_t len = (size_t)(p - v);
    char *out = malloc(len + 1);
    memcpy(out, v, len);
    out[len] = 0;
    return out;
}

/*
 * Find the saved settings for an equipped cosmetic and return them as one
 * extra_data object. Caller holds g_lock.
 *
 * The same cosmetic can be saved under two keys: "id_<N>__<TYPE>" (the colour
 * picker sends a concrete id) and "type_<TYPE>" (the settings dialog sends
 * cosmetic -1). Merge both so every field (colour, location, ...) survives,
 * with the id-keyed values winning on a conflict.
 */
static char *setting_extra_for(int id, const char *type)
{
    char id_key[96], type_key[96];
    snprintf(id_key,   sizeof(id_key),   "id_%d__%s", id, type ? type : "");
    snprintf(type_key, sizeof(type_key), "type_%s",   type ? type : "");

    char *id_arg = NULL, *type_arg = NULL;
    int i;
    for (i = 0; i < g_set_n; i++) {
        char k[96];
        settings_key(g_set[i], k, sizeof(k));
        if (!strcmp(k, id_key))        id_arg = g_set[i];
        else if (!strcmp(k, type_key)) type_arg = g_set[i];
    }

    char *id_extra   = id_arg   ? extract_extra(id_arg)   : NULL;   /* high precedence */
    char *type_extra = type_arg ? extract_extra(type_arg) : NULL;   /* low precedence  */
    if (!id_extra && !type_extra)
        return NULL;

    /* Concatenate the inner fields: {<type fields>, <id fields>}. Duplicate keys
     * resolve last-wins in the game's Gson parser, so id values win. */
    const char *low  = type_extra ? type_extra : "";
    const char *high = id_extra   ? id_extra   : "";
    size_t low_len  = strlen(low),  high_len  = strlen(high);
    const char *low_inner  = (low_len  >= 2) ? low  + 1 : "";   /* strip braces */
    size_t      low_inner_len  = (low_len  >= 2) ? low_len  - 2 : 0;
    const char *high_inner = (high_len >= 2) ? high + 1 : "";
    size_t      high_inner_len = (high_len >= 2) ? high_len - 2 : 0;

    char *merged = (char *)malloc(low_inner_len + high_inner_len + 8);
    size_t out = 0;
    merged[out++] = '{';
    if (low_inner_len)                    { memcpy(merged + out, low_inner,  low_inner_len);  out += low_inner_len; }
    if (low_inner_len && high_inner_len)  { merged[out++] = ','; }
    if (high_inner_len)                   { memcpy(merged + out, high_inner, high_inner_len); out += high_inner_len; }
    merged[out++] = '}';
    merged[out] = 0;

    free(id_extra);
    free(type_extra);
    return merged;
}

/* ========================================================================== */
/*  Building the full catalog from the game's own cosmetics.json              */
/* ========================================================================== */

/* The cosmetic types that are safe to inject: every one the live store API
 * returns, plus the nametag types seen as aMD enum constants. A type outside
 * this set could be an enum value the client's deserializer rejects, which
 * would break the whole getAvailableCosmetics parse, so we leave those out. */
static int type_is_safe(const char *type)
{
    static const char *SAFE[] = {
        "WINGS", "BANDANA", "SHIELD", "CAPE", "PET", "SWORD", "HAT", "SPRAY", "BOW",
        "EYES", "MOUTH", "TAIL", "MASK", "EARS", "NECK", "BACK", "AURA",
        "INSIDER_NAMETAG_ICON", "INSIDER_NAMETAG_BORDER", "BLC_NAMETAG_ICON", NULL
    };
    int i;
    for (i = 0; SAFE[i]; i++)
        if (!strcmp(SAFE[i], type))
            return 1;
    return 0;
}

/* Make room for `extra` more bytes after the first `used` ones, moving *buf if it
 * has to grow. Returns 0, leaving the buffer as it was, when memory runs out. */
static int reserve(char **buf, size_t *cap, size_t used, size_t extra)
{
    if (used + extra <= *cap)
        return 1;
    size_t want = (used + extra) * 2;
    char *grown = (char *)realloc(*buf, want);
    if (!grown)
        return 0;
    *buf = grown;
    *cap = want;
    return 1;
}

/* Bytes a catalog item needs at most: its fixed text, a type (63, three times)
 * and a name (255), with room left for the closing of the whole answer. */
#define CATALOG_ITEM_MAX 1024

/* Copy "name":"<value>" from the object arr[os..oe) verbatim (keeping the
 * source's own escaping, so the result stays valid JSON). Falls back to "item". */
static void extract_name(const char *arr, size_t os, size_t oe, char *out, size_t out_sz)
{
    const char *key = "\"name\":\"";
    size_t kl = strlen(key);
    size_t i;
    for (i = os; i + kl <= oe; i++) {
        if (memcmp(arr + i, key, kl) == 0) {
            i += kl;
            size_t j = 0;
            int esc = 0;
            while (i < oe && j < out_sz - 1) {
                char c = arr[i];
                if (esc)       { out[j++] = c; esc = 0; i++; continue; }
                if (c == '\\') { out[j++] = c; esc = 1; i++; continue; }
                if (c == '"')  break;
                out[j++] = c;
                i++;
            }
            if (esc)
                j--;   /* cut inside an escape: a lone backslash would eat our closing quote */
            out[j] = 0;
            return;
        }
    }
    snprintf(out, out_sz, "item");
}

/* ========================================================================== */
/*  Cosmetic dumps  (one file per cosmetic, like the Essential patch)         */
/* ========================================================================== */

/* Write one cosmetic's own JSON object verbatim to dumps\<TYPE>\<ID>.json.
 * The catalog is rebuilt every launch, so this skips the write when the file
 * already holds exactly that content. Returns 1 if it wrote, 0 otherwise.
 * Mirrors minecraft-essential's dumps\<TYPE>\<ID>.json. */
static int dump_cosmetic(const char *type, int id, const char *obj, size_t obj_len)
{
    if (!type || !type[0] || id < 0)
        return 0;
    /* type is a path component; accept only the characters Badlion's types use */
    size_t i;
    for (i = 0; type[i]; i++) {
        char c = type[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }

    char dir[MAX_PATH], path[MAX_PATH];
    snprintf(dir, sizeof(dir), "%s\\dumps\\%s", g_dir, type);
    snprintf(path, sizeof(path), "%s\\%d.json", dir, id);

    /* skip the write if the file is already identical */
    FILE *r = fopen(path, "rb");
    if (r) {
        fseek(r, 0, SEEK_END);
        long n = ftell(r);
        if (n == (long)obj_len) {
            fseek(r, 0, SEEK_SET);
            char *old = malloc(obj_len ? obj_len : 1);
            int same = old && fread(old, 1, obj_len, r) == obj_len &&
                       memcmp(old, obj, obj_len) == 0;
            free(old);
            fclose(r);
            if (same)
                return 0;
        } else {
            fclose(r);
        }
    }

    make_dirs(dir);
    FILE *f = fopen(path, "wb");
    if (!f)
        return 0;
    fwrite(obj, 1, obj_len, f);
    fclose(f);
    return 1;
}

/*
 * Parse the game's own blc/cosmetics/cosmetics.json -- shape
 *   {"registeredCosmetics":{"CAPE":[{cosmeticId,name,...},...],"EYES":[...],...}}
 * -- and build the two catalogs the agent needs as fresh malloc'd strings:
 *   *out_full  : getAvailableCosmetics-shaped ("own everything")
 *   *out_store : getStoreItems-shaped (so the client registers every item)
 * keeping only the safe types. Every cosmetic (safe or not) is also dumped to
 * dumps\ as a side effect. This is the in-process equivalent of
 * tools/build_fullcatalog.py, so the player needs no offline prep.
 */
static void build_catalogs_from_json(const char *js, char **out_full, char **out_store)
{
    *out_full = NULL;
    *out_store = NULL;

    const char *rc = strstr(js, "\"registeredCosmetics\"");
    if (!rc)
        return;
    const char *open = strchr(rc, '{');
    if (!open)
        return;

    size_t jl = strlen(js);
    size_t end = jl;   /* the member loop stops at the registeredCosmetics '}' */
    /* Our items are usually smaller than the source's, so this rarely grows. */
    size_t full_cap = jl + 65536, store_cap = jl + 65536;
    char *full  = malloc(full_cap);
    char *store = malloc(store_cap);
    if (!full || !store) {
        free(full);
        free(store);
        return;
    }

    size_t fo = (size_t)sprintf(full,  "{\"cosmetics\":[");
    size_t so = (size_t)sprintf(store, "{\"cosmetics\":[");
    int first = 1;
    int dumped = 0;
    int product_id = 900000;   /* synthetic, above Badlion's real product-id range */

    /* Walk the "TYPE":[ ... ] members of the registeredCosmetics object. */
    size_t p = (size_t)(open - js) + 1;
    while (p < end) {
        while (p < end && (js[p] == ' ' || js[p] == ',' ||
                           js[p] == '\n' || js[p] == '\r' || js[p] == '\t'))
            p++;
        if (p >= end || js[p] == '}' || js[p] != '"')
            break;

        /* member key = cosmetic type */
        p++;
        char type[64];
        size_t ti = 0;
        while (p < end && js[p] != '"' && ti < sizeof(type) - 1)
            type[ti++] = js[p++];
        type[ti] = 0;
        if (p < end) p++;                           /* closing '"' */
        while (p < end && (js[p] == ' ' || js[p] == ':'))
            p++;
        if (p >= end || js[p] != '[')               /* value should be an array */
            break;

        /* find the array bounds, [p .. q] */
        size_t astart = p;
        int depth = 0, in_str = 0, esc = 0;
        size_t q = p;
        for (; q < end; q++) {
            char c = js[q];
            if (in_str) {
                if (esc)            esc = 0;
                else if (c == '\\') esc = 1;
                else if (c == '"')  in_str = 0;
            } else {
                if (c == '"')       in_str = 1;
                else if (c == '[')  depth++;
                else if (c == ']') { depth--; if (depth == 0) break; }
            }
        }
        size_t aend = q;                            /* index of ']' */

        int safe = type_is_safe(type);

        /* category = type lowercased (store items only) */
        char cat[64];
        size_t k;
        for (k = 0; type[k] && k < sizeof(cat) - 1; k++)
            cat[k] = (type[k] >= 'A' && type[k] <= 'Z') ? (char)(type[k] + 32) : type[k];
        cat[k] = 0;

        size_t ipos = astart + 1, ios, ioe;
        while (next_object(js, aend, &ipos, &ios, &ioe)) {
            int id = obj_id(js, ios, ioe);
            if (id < 0)
                continue;

            /* dump this cosmetic's own JSON, every type, like the Essential
             * patch -- informational, separate from what we unlock */
            if (dump_cosmetic(type, id, js + ios, ioe - ios))
                dumped++;

            if (!safe)
                continue;   /* only safe types go into the injected catalogs */

            char name[256];
            extract_name(js, ios, ioe, name, sizeof(name));

            if (!reserve(&full, &full_cap, fo, CATALOG_ITEM_MAX) ||
                !reserve(&store, &store_cap, so, CATALOG_ITEM_MAX))
                continue;

            if (!first) { full[fo++] = ','; store[so++] = ','; }
            first = 0;

            fo += (size_t)sprintf(full + fo,
                "{\"cosmeticId\":%d,\"cosmeticType\":\"%s\",\"cosmeticData\":{},"
                "\"active\":false,\"globalData\":{},\"sourceData\":{\"source\":\"BLD3\"}}",
                id, type);
            so += (size_t)sprintf(store + so,
                "{\"cosmeticId\":%d,\"cosmeticType\":\"%s\",\"cosmeticData\":{\"hot_cosmetic\":false},"
                "\"product_id\":%d,\"name\":\"%s\",\"price\":0,\"category\":\"%s\"}",
                id, type, product_id++, name, cat);
        }

        p = aend + 1;   /* past ']' */
    }

    if (dumped > 0) {
        char b[96];
        snprintf(b, sizeof(b), "dumps: wrote %d new or changed cosmetic(s)", dumped);
        logmsg(b);
    }

    fo += (size_t)sprintf(full + fo,  "]}");
    so += (size_t)sprintf(store + so, "],\"latestProductIds\":[]}");
    *out_full = full;
    *out_store = store;
}

/* ========================================================================== */
/*  Building the merged getAvailableCosmetics response                        */
/* ========================================================================== */

/*
 * Copy the object arr[obj_start .. obj_end) into out at position oi, with two
 * rewrites, and return the new oi:
 *   - active:   strip any existing "active":bool and prepend "active":true when
 *               `equip` is set (so this cosmetic shows as equipped).
 *   - globalData: when `gdata` != NULL, strip any existing "globalData":{..} and
 *               prepend "globalData":<gdata>, AND merge the same fields into
 *               "cosmeticData" (some settings, e.g. a pet's petData, are read
 *               from cosmeticData rather than globalData).
 */
static size_t put_object(char *out, size_t oi, const char *arr,
                         size_t obj_start, size_t obj_end, int equip, const char *gdata)
{
    const char *g_inner = NULL;
    size_t g_inner_len = 0;
    if (gdata) {
        size_t gl = strlen(gdata);
        if (gl >= 2) { g_inner = gdata + 1; g_inner_len = gl - 2; }   /* without braces */
    }

    out[oi++] = '{';
    if (equip) {
        const char *a = "\"active\":true,";
        size_t al = strlen(a);
        memcpy(out + oi, a, al);
        oi += al;
    }
    if (gdata)
        oi += (size_t)sprintf(out + oi, "\"globalData\":%s,", gdata);

    size_t i = obj_start + 1;   /* skip the opening '{' */
    while (i < obj_end) {
        /* "cosmeticData":{...} -> merge our settings fields into it */
        if (gdata && i + 15 <= obj_end && memcmp(arr + i, "\"cosmeticData\":", 15) == 0) {
            memcpy(out + oi, "\"cosmeticData\":", 15);
            oi += 15; i += 15;
            if (i < obj_end && arr[i] == '{') {
                out[oi++] = '{'; i++;
                if (g_inner_len) {
                    memcpy(out + oi, g_inner, g_inner_len);
                    oi += g_inner_len;
                    size_t k = i;
                    while (k < obj_end && arr[k] == ' ')
                        k++;
                    if (k < obj_end && arr[k] != '}')   /* original had fields -> separator */
                        out[oi++] = ',';
                }
            }
            continue;
        }

        /* drop any existing "active":true|false (we set it ourselves above) */
        if (arr[i] == '"' && i + 9 <= obj_end && memcmp(arr + i, "\"active\":", 9) == 0) {
            size_t j = i + 9;
            if (j + 4 <= obj_end && memcmp(arr + j, "true", 4) == 0)       j += 4;
            else if (j + 5 <= obj_end && memcmp(arr + j, "false", 5) == 0) j += 5;
            else { out[oi++] = arr[i++]; continue; }   /* not a bool; leave it */
            if (j < obj_end && arr[j] == ',')       j++;
            else if (oi > 0 && out[oi - 1] == ',')  oi--;   /* was last field */
            i = j;
            continue;
        }

        /* drop any existing "globalData":{...} (we set it ourselves above) */
        if (gdata && arr[i] == '"' && i + 13 <= obj_end && memcmp(arr + i, "\"globalData\":", 13) == 0) {
            size_t j = i + 13;
            if (j < obj_end && arr[j] == '{') {
                int depth = 0, in_str = 0, esc = 0;
                for (; j < obj_end; j++) {
                    char c = arr[j];
                    if (in_str) {
                        if (esc)            esc = 0;
                        else if (c == '\\') esc = 1;
                        else if (c == '"')  in_str = 0;
                    } else {
                        if (c == '"')       in_str = 1;
                        else if (c == '{')  depth++;
                        else if (c == '}') { depth--; if (depth == 0) { j++; break; } }
                    }
                }
            } else {
                while (j < obj_end && arr[j] != ',' && arr[j] != '}')
                    j++;
            }
            if (j < obj_end && arr[j] == ',')      j++;
            else if (oi > 0 && out[oi - 1] == ',') oi--;
            i = j;
            continue;
        }

        out[oi++] = arr[i++];
    }
    return oi;
}

/* Record an emitted (id, type) for later dedup. */
static void emit_record(emit_t **emit, int *emit_n, int *emit_cap, int id, const char *type)
{
    if (*emit_n == *emit_cap) {
        *emit_cap = *emit_cap ? *emit_cap * 2 : 1024;
        *emit = (emit_t *)realloc(*emit, sizeof(emit_t) * (size_t)*emit_cap);
    }
    (*emit)[*emit_n].id = id;
    strncpy((*emit)[*emit_n].type, type, 39);
    (*emit)[*emit_n].type[39] = 0;
    (*emit_n)++;
}

static int emit_has(emit_t *emit, int emit_n, int id, const char *type)
{
    int i;
    for (i = 0; i < emit_n; i++)
        if (emit[i].id == id && !strcmp(emit[i].type, type))
            return 1;
    return 0;
}

/* Bytes an emitted item needs besides its source and settings: the keys we add,
 * the separators, and the closing of the whole response. */
#define EMIT_SLACK 256

/*
 * Emit one source object into the response, applying the shared logic: mark it
 * active (and inject its saved settings) if it is the equipped item of its type,
 * honouring one-active-per-type, and record its (id, type). Grows *out to fit
 * the item, and skips it if memory runs out. Returns the new oi.
 *
 * `activated` holds the types that already have an active item this build.
 */
static size_t emit_from(char **out, size_t *cap, size_t oi, const char *src, size_t obj_start, size_t obj_end,
                        int *first, char activated[][32], int *n_activated,
                        emit_t **emit, int *emit_n, int *emit_cap)
{
    int  id = obj_id(src, obj_start, obj_end);
    char type[64];
    obj_type(src, obj_start, obj_end, type, sizeof(type));

    int active = 0;
    char *gdata = NULL;
    if (equip_has(id, type)) {
        gdata = setting_extra_for(id, type);
        int seen = 0, t;
        for (t = 0; t < *n_activated; t++)
            if (!strcmp(activated[t], type)) { seen = 1; break; }
        if (!seen) {
            active = 1;
            if (type[0] && *n_activated < 128) {
                strncpy(activated[*n_activated], type, 31);
                activated[*n_activated][31] = 0;
                (*n_activated)++;
            }
        }
    }

    /* the settings go in twice (globalData and cosmeticData) */
    if (!reserve(out, cap, oi, (obj_end - obj_start) + 2 * (gdata ? strlen(gdata) : 0) + EMIT_SLACK)) {
        free(gdata);
        return oi;
    }

    if (!*first)
        (*out)[oi++] = ',';
    *first = 0;

    oi = put_object(*out, oi, src, obj_start, obj_end, active, gdata);
    free(gdata);

    emit_record(emit, emit_n, emit_cap, id, type);
    return oi;
}

/*
 * Build the response we return from getAvailableCosmetics: a single cosmetics
 * array merged from, in order,
 *   1. the live store catalog        (everything becomes "owned"),
 *   2. the player's real owned items not already in the store,
 *   3. synthetic INSIDER_* nametag items from saved settings,
 *   4. the full local render catalog (premium cloaks, glowing eyes, every
 *      nametag icon, ...) for anything the server never lists.
 * Caller holds g_lock.
 */
static char *build_merged_locked(void)
{
    if (!g_catalog && !g_full)
        return NULL;

    size_t cat_len   = g_catalog ? strlen(g_catalog) : 0;
    size_t real_len  = g_real    ? strlen(g_real)    : 0;
    size_t full_len  = g_full    ? strlen(g_full)    : 0;
    /* A first guess: settings can be any size, so every item reserves its own room. */
    size_t cap = cat_len + real_len + full_len + 4096;
    char *out = (char *)malloc(cap);
    if (!out)
        return NULL;

    const char *HDR = "{\"cosmetics\":[";
    memcpy(out, HDR, strlen(HDR));
    size_t oi = strlen(HDR);
    int first = 1;

    char activated[128][32];   /* types already given an active item */
    int  n_activated = 0;
    emit_t *emit = NULL;        /* (id,type) emitted so far, for full-catalog dedup */
    int  emit_n = 0, emit_cap = 0;
    size_t arr_start, arr_end;

    /* 1. live store catalog -- also collect its ids for the real-list dedup */
    int *cat_ids = NULL, cat_n = 0, cat_cap = 0;
    if (g_catalog && find_cosmetics_array(g_catalog, &arr_start, &arr_end)) {
        size_t pos = arr_start, os, oe;
        while (next_object(g_catalog, arr_end, &pos, &os, &oe)) {
            int id = obj_id(g_catalog, os, oe);
            if (cat_n == cat_cap) {
                cat_cap = cat_cap ? cat_cap * 2 : 512;
                cat_ids = (int *)realloc(cat_ids, sizeof(int) * cat_cap);
            }
            cat_ids[cat_n++] = id;
            oi = emit_from(&out, &cap, oi, g_catalog, os, oe, &first,
                           activated, &n_activated, &emit, &emit_n, &emit_cap);
        }
    }

    /* 2. genuinely-owned items the store didn't list (dedup by id) */
    if (g_real && find_cosmetics_array(g_real, &arr_start, &arr_end)) {
        size_t pos = arr_start, os, oe;
        while (next_object(g_real, arr_end, &pos, &os, &oe)) {
            int id = obj_id(g_real, os, oe);
            int dup = 0, i;
            for (i = 0; i < cat_n; i++)
                if (cat_ids[i] == id) { dup = 1; break; }
            if (dup)
                continue;
            oi = emit_from(&out, &cap, oi, g_real, os, oe, &first,
                           activated, &n_activated, &emit, &emit_n, &emit_cap);
        }
    }
    free(cat_ids);

    /* 3. synthetic INSIDER_* nametag items (border/icon/message). These Premium+
     *    features never appear in the catalog or owned list, so we synthesise
     *    them from the saved updateCosmetic settings: type + extra_data ->
     *    globalData, active:true. Emitted before the full-catalog pass so the
     *    full catalog's non-active placeholder for the same (id,type) is skipped. */
    {
        int si;
        for (si = 0; si < g_set_n; si++) {
            const char *arg = g_set[si];
            if (!arg)
                continue;

            char type[64] = {0};
            const char *t = strstr(arg, "\"type\"");
            if (t) {
                t = strchr(t, ':');
                if (t) {
                    t++;
                    while (*t == ' ' || *t == '"')
                        t++;
                    size_t j = 0;
                    while (*t && *t != '"' && j < sizeof(type) - 1)
                        type[j++] = *t++;
                    type[j] = 0;
                }
            }
            if (strncmp(type, "INSIDER_", 8) != 0)
                continue;

            int id = -1;
            const char *c = strstr(arg, "\"cosmetic\"");
            if (c) {
                c += 10;
                while (*c == ':' || *c == ' ')
                    c++;
                id = atoi(c);
            }

            char *extra = extract_extra(arg);
            if (!extra)
                continue;
            if (!reserve(&out, &cap, oi, strlen(extra) + sizeof(type) + EMIT_SLACK)) {
                free(extra);
                continue;
            }

            if (!first)
                out[oi++] = ',';
            first = 0;
            oi += (size_t)sprintf(out + oi,
                "{\"cosmeticId\":%d,\"cosmeticType\":\"%s\",\"cosmeticData\":{},"
                "\"active\":true,\"globalData\":%s,\"sourceData\":{\"source\":\"BLD3\"}}",
                id, type, extra);
            free(extra);

            emit_record(&emit, &emit_n, &emit_cap, id, type);
        }
    }

    /* 4. full local render catalog: anything the client can draw but the server
     *    never sent, deduped by (id,type) against everything above. Equip and
     *    settings apply as usual, so these become equippable and persist. Local
     *    only; visible to this player. */
    if (g_full && find_cosmetics_array(g_full, &arr_start, &arr_end)) {
        size_t pos = arr_start, os, oe;
        while (next_object(g_full, arr_end, &pos, &os, &oe)) {
            int id = obj_id(g_full, os, oe);
            char type[64];
            obj_type(g_full, os, oe, type, sizeof(type));
            if (emit_has(emit, emit_n, id, type))
                continue;
            oi = emit_from(&out, &cap, oi, g_full, os, oe, &first,
                           activated, &n_activated, &emit, &emit_n, &emit_cap);
        }
    }

    free(emit);
    out[oi++] = ']';
    out[oi++] = '}';
    out[oi] = 0;
    return out;
}

/* ========================================================================== */
/*  Argument parsing helpers                                                  */
/* ========================================================================== */

/* Read the first "cosmeticId":N from an enable/disable/bulk arg, or -1. */
static int parse_first_id(const char *s)
{
    if (!s)
        return -1;
    const char *p = strstr(s, "\"cosmeticId\"");
    if (!p)
        return -1;
    p += 12;
    while (*p && (*p == ':' || *p == ' ' || *p == '"'))
        p++;
    return atoi(p);
}

/* Read the type from either "cosmeticType":"X" (disable) or "type":"X" (enable). */
static void parse_any_type(const char *s, char *out, size_t out_sz)
{
    out[0] = 0;
    size_t skip = 16;
    const char *t = strstr(s, "\"cosmeticType\":\"");
    if (!t) { t = strstr(s, "\"type\":\""); skip = 8; }
    if (!t)
        return;
    t += skip;
    size_t i = 0;
    while (*t && *t != '"' && i < out_sz - 1)
        out[i++] = *t++;
    out[i] = 0;
}

/* Look up a cosmeticId's type from the cached catalog / real list (used to
 * migrate the old id-only equipped.txt format). */
static int catalog_type_of(int id, char *out, size_t out_sz)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"cosmeticId\":%d,", id);
    const char *p = g_catalog ? strstr(g_catalog, needle) : NULL;
    if (!p && g_real)
        p = strstr(g_real, needle);
    if (!p)
        return 0;
    const char *t = strstr(p, "\"cosmeticType\":\"");
    if (!t)
        return 0;
    t += 16;
    size_t i = 0;
    while (*t && *t != '"' && i < out_sz - 1)
        out[i++] = *t++;
    out[i] = 0;
    return 1;
}

/* ========================================================================== */
/*  Native-method hooks                                                       */
/* ========================================================================== */

/* Did the call before this throw? Clears the exception and logs it, so we can go
 * on: almost no JNI call may be made while one is pending. */
static int threw(JNIEnv *env, const char *what)
{
    if (!(*env)->ExceptionCheck(env))
        return 0;
    (*env)->ExceptionClear(env);
    char b[96];
    snprintf(b, sizeof(b), "%s threw, ignored", what);
    logmsg(b);
    return 1;
}

/*
 * Read a resource (e.g. "blc/cosmetics/cosmetics.json") from the game's OWN
 * class loader -- the one that can see the data jars -- into a fresh C string.
 * `self` is any object loaded by that loader (the Wrapper instance). Uses only
 * standard Java APIs (Class.getClassLoader, ClassLoader.getResourceAsStream,
 * InputStream.readAllBytes), so no obfuscated names are involved.
 */
static char *read_game_resource(JNIEnv *env, jobject self, const char *res_name)
{
    char *result = NULL;
    if ((*env)->PushLocalFrame(env, 16) != 0)
        return NULL;
    do {
        jclass self_cls  = (*env)->GetObjectClass(env, self);
        jclass class_cls = (*env)->FindClass(env, "java/lang/Class");
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); break; }

        jmethodID m_get_loader = (*env)->GetMethodID(env, class_cls, "getClassLoader",
                                                     "()Ljava/lang/ClassLoader;");
        if (!m_get_loader) break;
        jobject loader = (*env)->CallObjectMethod(env, self_cls, m_get_loader);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); break; }
        if (!loader) break;

        jclass loader_cls = (*env)->GetObjectClass(env, loader);
        jmethodID m_get_res = (*env)->GetMethodID(env, loader_cls, "getResourceAsStream",
                                                  "(Ljava/lang/String;)Ljava/io/InputStream;");
        if (!m_get_res) break;
        jstring jname = (*env)->NewStringUTF(env, res_name);
        jobject stream = (*env)->CallObjectMethod(env, loader, m_get_res, jname);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); break; }
        if (!stream) break;

        jclass is_cls = (*env)->GetObjectClass(env, stream);
        jmethodID m_read = (*env)->GetMethodID(env, is_cls, "readAllBytes", "()[B");
        if (!m_read) { (*env)->ExceptionClear(env); break; }
        jbyteArray bytes = (jbyteArray)(*env)->CallObjectMethod(env, stream, m_read);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); bytes = NULL; }

        jmethodID m_close = (*env)->GetMethodID(env, is_cls, "close", "()V");
        if (m_close) {
            (*env)->CallVoidMethod(env, stream, m_close);
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        }

        if (bytes) {
            jsize n = (*env)->GetArrayLength(env, bytes);
            result = malloc((size_t)n + 1);
            if (result) {
                (*env)->GetByteArrayRegion(env, bytes, 0, n, (jbyte *)result);
                result[n] = 0;
            }
        }
    } while (0);
    (*env)->PopLocalFrame(env, NULL);
    return result;
}

/*
 * Build g_full / g_fullstore from the game's own cosmetics.json once, replacing
 * anything loaded from disk, so the player never has to pre-build those files.
 * Runs on the first getStoreItems / getAvailableCosmetics call (a game thread
 * whose class loader can see the data jars).
 */
static volatile LONG g_catalogs_built = 0;
static void ensure_catalogs(JNIEnv *env, jobject self)
{
    if (g_catalogs_built)
        return;
    if (InterlockedExchange(&g_catalogs_built, 1) != 0)
        return;   /* another thread got here first */

    char *js = read_game_resource(env, self, "blc/cosmetics/cosmetics.json");
    if (!js)
        js = read_game_resource(env, self, "assets/minecraft/blc/cosmetics/cosmetics.json");
    if (!js) {
        logmsg("catalog: could not read cosmetics.json (using pre-built files if present)");
        return;
    }

    char *full = NULL, *store = NULL;
    build_catalogs_from_json(js, &full, &store);
    free(js);

    if (full && store) {
        EnterCriticalSection(&g_lock);
        free(g_full);      g_full = full;
        free(g_fullstore); g_fullstore = store;
        LeaveCriticalSection(&g_lock);
        char b[128];
        snprintf(b, sizeof(b), "catalog: built from cosmetics.json (full %zuB, store %zuB)",
                 strlen(full), strlen(store));
        logmsg(b);
    } else {
        free(full);
        free(store);
        logmsg("catalog: build from cosmetics.json failed");
    }
}

/*
 * getStoreItems: append our full local catalog to the real result, deduped by
 * (id,type), preserving latestProductIds. The client only applies a cosmetic's
 * saved settings for items it *registered* from getStoreItems, so registering
 * all of them is what makes colour / nametag / eyes settings persist for the
 * injected catalog -- the same way they already do for real store items.
 */
static char *build_store_merged(const char *orig)
{
    if (!orig || !g_fullstore)
        return NULL;

    size_t arr_start, arr_end;
    if (!find_cosmetics_array(orig, &arr_start, &arr_end))
        return NULL;

    size_t orig_len = strlen(orig), fullstore_len = strlen(g_fullstore);
    char *out = (char *)malloc(orig_len + fullstore_len + 4096);
    if (!out)
        return NULL;

    /* collect the ids already in the store, so we don't add duplicates */
    emit_t *have = NULL;
    int have_n = 0, have_cap = 0;
    {
        size_t pos = arr_start, os, oe;
        while (next_object(orig, arr_end, &pos, &os, &oe)) {
            int id = obj_id(orig, os, oe);
            char type[64];
            obj_type(orig, os, oe, type, sizeof(type));
            emit_record(&have, &have_n, &have_cap, id, type);
        }
    }

    /* copy the original up to the array's closing ']' */
    size_t oi = arr_end;
    memcpy(out, orig, arr_end);

    /* append the full-store items not already present */
    int wrote = (have_n > 0);
    size_t fs_start, fs_end;
    if (find_cosmetics_array(g_fullstore, &fs_start, &fs_end)) {
        size_t pos = fs_start, os, oe;
        while (next_object(g_fullstore, fs_end, &pos, &os, &oe)) {
            int id = obj_id(g_fullstore, os, oe);
            char type[64];
            obj_type(g_fullstore, os, oe, type, sizeof(type));
            if (emit_has(have, have_n, id, type))
                continue;
            if (wrote)
                out[oi++] = ',';
            wrote = 1;
            size_t len = oe - os;
            memcpy(out + oi, g_fullstore + os, len);
            oi += len;
        }
    }

    /* append the original's tail: "], ...latestProductIds...}" */
    memcpy(out + oi, orig + arr_end, orig_len - arr_end);
    oi += orig_len - arr_end;
    out[oi] = 0;

    free(have);
    return out;
}

static jstring JNICALL h_getStore(JNIEnv *env, jobject self)
{
    ensure_catalogs(env, self);
    jstring r = o_getStore ? o_getStore(env, self) : NULL;
    if ((*env)->ExceptionCheck(env))
        return NULL;   /* the client's to handle, as without us */
    if (r) {
        const char *c = (*env)->GetStringUTFChars(env, r, NULL);
        if (c) {
            cache_catalog(c);

            EnterCriticalSection(&g_lock);
            char *merged = build_store_merged(c);
            LeaveCriticalSection(&g_lock);

            if (merged) {
                jstring out = (*env)->NewStringUTF(env, merged);
                free(merged);
                (*env)->ReleaseStringUTFChars(env, r, c);
                logmsg("getStoreItems -> merged full store");
                return out;
            }
            (*env)->ReleaseStringUTFChars(env, r, c);
        }
    }
    return r;
}

/*
 * Flip Premium+ on directly, on the live Wrapper object: set its `premium`
 * field and add the "insider"/"premiumplus" strings to its permissions list
 * (what the premium menu and other gates read via
 * getPermissions().contains(...)). Robust to the client's async permission
 * worker, which rebuilds the list. `w` is the Wrapper instance.
 */
static void grant_premium(JNIEnv *env, jobject w)
{
    if (!w)
        return;
    jclass cls = (*env)->GetObjectClass(env, w);
    if (!cls)
        return;

    jfieldID premium_field = (*env)->GetFieldID(env, cls, "premium", "Z");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (premium_field)
        (*env)->SetBooleanField(env, w, premium_field, JNI_TRUE);

    jfieldID perms_field = (*env)->GetFieldID(env, cls, "permissions", "Ljava/util/List;");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (!perms_field) {
        (*env)->DeleteLocalRef(env, cls);
        return;
    }

    jobject list = (*env)->GetObjectField(env, w, perms_field);
    if (list) {
        jclass    list_cls = (*env)->FindClass(env, "java/util/List");
        jmethodID m_has  = (*env)->GetMethodID(env, list_cls, "contains", "(Ljava/lang/Object;)Z");
        jmethodID m_add  = (*env)->GetMethodID(env, list_cls, "add",      "(Ljava/lang/Object;)Z");
        jmethodID m_size = (*env)->GetMethodID(env, list_cls, "size",     "()I");

        const char *perms[2] = { "insider", "premiumplus" };
        int i;
        for (i = 0; i < 2; i++) {
            jstring js = (*env)->NewStringUTF(env, perms[i]);
            if (js) {
                jboolean has = (*env)->CallBooleanMethod(env, list, m_has, js);
                if (!threw(env, "permissions.contains") && !has) {
                    (*env)->CallBooleanMethod(env, list, m_add, js);
                    threw(env, "permissions.add");
                }
                (*env)->DeleteLocalRef(env, js);
            }
        }
        jint sz = (*env)->CallIntMethod(env, list, m_size);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

        char b[64];
        snprintf(b, sizeof(b), "premium: granted (permissions size=%d)", (int)sz);
        logmsg(b);

        (*env)->DeleteLocalRef(env, list);
        (*env)->DeleteLocalRef(env, list_cls);
    } else {
        logmsg("premium: permissions list is null");
    }
    (*env)->DeleteLocalRef(env, cls);
}

/*
 * getWebPermissions: grant Premium+ by adding the "insider" and "premiumplus"
 * strings to whatever permissions the server returned, and also set the Wrapper
 * `premium` field so isPremium() is true.
 */
static jstring JNICALL h_webperm(JNIEnv *env, jobject self)
{
    /* best-effort: flip Wrapper.premium */
    jclass cls = (*env)->GetObjectClass(env, self);
    if (cls) {
        jfieldID fid = (*env)->GetFieldID(env, cls, "premium", "Z");
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (fid)
            (*env)->SetBooleanField(env, self, fid, JNI_TRUE);
    }

    jstring r = o_webperm ? o_webperm(env, self) : NULL;
    if (threw(env, "getWebPermissions"))
        r = NULL;
    char *out = NULL;
    const char *ADD = "\"insider\",\"premiumplus\"";

    if (r) {
        const char *c = (*env)->GetStringUTFChars(env, r, NULL);
        if (c) {
            if (strstr(c, "\"insider\"")) {
                out = _strdup(c);                       /* already premium */
            } else {
                const char *key = "\"permissions\":[";
                const char *p = strstr(c, key);
                if (p) {
                    size_t pre = (size_t)(p - c) + strlen(key);
                    int empty = (c[pre] == ']');
                    out = (char *)malloc(strlen(c) + 48);
                    memcpy(out, c, pre);
                    size_t oi = pre;
                    memcpy(out + oi, ADD, strlen(ADD));
                    oi += strlen(ADD);
                    if (!empty)
                        out[oi++] = ',';
                    strcpy(out + oi, c + pre);
                }
            }
            (*env)->ReleaseStringUTFChars(env, r, c);
        }
    }
    if (!out)
        out = _strdup("{\"permissions\":[\"insider\",\"premiumplus\",\"view\",\"blc4\",\"user\"]}");

    jstring js = (*env)->NewStringUTF(env, out);
    free(out);
    logmsg("getWebPermissions -> premium+");
    return js;
}

/*
 * getAvailableCosmetics: the heart of the unlock. Keep Premium+ flipped, refresh
 * the cache of genuinely-owned items, make sure we have a catalog, then return
 * the merged "you own everything" list.
 */
static jstring JNICALL h_getAvail(JNIEnv *env, jobject self, jstring arg)
{
    grant_premium(env, self);
    ensure_catalogs(env, self);   /* backstop if getStoreItems hasn't run yet */

    /* refresh the real owned list, so genuinely-owned items keep their data */
    if (o_getAvail) {
        jstring rv = o_getAvail(env, self, arg);
        if (!threw(env, "getAvailableCosmetics") && rv) {
            const char *c = (*env)->GetStringUTFChars(env, rv, NULL);
            if (c) {
                cache_real(c);
                (*env)->ReleaseStringUTFChars(env, rv, c);
            }
        }
    }

    /* ensure a catalog is present, fetching the store once if needed */
    EnterCriticalSection(&g_lock);
    int have_catalog = (g_catalog != NULL);
    LeaveCriticalSection(&g_lock);
    if (!have_catalog && o_getStore) {
        jstring st = o_getStore(env, self);
        if (!threw(env, "getStoreItems") && st) {
            const char *c = (*env)->GetStringUTFChars(env, st, NULL);
            if (c) {
                cache_catalog(c);
                (*env)->ReleaseStringUTFChars(env, st, c);
            }
        }
    }

    EnterCriticalSection(&g_lock);
    char *resp = build_merged_locked();
    LeaveCriticalSection(&g_lock);

    if (resp) {
        jstring out = (*env)->NewStringUTF(env, resp);
        free(resp);
        logmsg("getAvailableCosmetics -> merged catalog (+active)");
        return out;
    }
    return o_getAvail ? o_getAvail(env, self, arg) : NULL;
}

/* A canned success reply for the equip/update hooks (they never reach the server). */
#define SUCCESS_JSON "{\"success\":true,\"error\":\"\"}"

/* enableCosmetic: record the equip and answer success. Arg: {"cosmeticId":N,"type":"T"}. */
static jstring JNICALL h_enable(JNIEnv *env, jobject self, jstring arg)
{
    (void)self;
    if (arg) {
        const char *c = (*env)->GetStringUTFChars(env, arg, NULL);
        if (c) {
            logarg("enableCosmetic", c);
            char type[64];
            parse_any_type(c, type, sizeof(type));
            equip_add(parse_first_id(c), type);
            (*env)->ReleaseStringUTFChars(env, arg, c);
        }
    }
    logmsg("enableCosmetic -> saved");
    return (*env)->NewStringUTF(env, SUCCESS_JSON);
}

/*
 * disableCosmetic: unequip and answer success. The client sends this type-level,
 * {"cosmeticType":"MASK"} with no id, so remove every equipped item of that type
 * (one per type, so that's the active one). If a concrete id is ever present,
 * remove just that (id, type).
 */
static jstring JNICALL h_disable(JNIEnv *env, jobject self, jstring arg)
{
    (void)self;
    if (arg) {
        const char *c = (*env)->GetStringUTFChars(env, arg, NULL);
        if (c) {
            logarg("disableCosmetic", c);
            char type[64];
            parse_any_type(c, type, sizeof(type));
            int id = parse_first_id(c);
            if (id >= 0)
                equip_remove(id, type[0] ? type : NULL);
            else if (type[0])
                equip_remove_type(type);
            (*env)->ReleaseStringUTFChars(env, arg, c);
        }
    }
    logmsg("disableCosmetic -> saved");
    return (*env)->NewStringUTF(env, SUCCESS_JSON);
}

/* enable/disable a batch: the bulk args carry ids but no types. */
static void bulk_apply(JNIEnv *env, jstring arg, int add)
{
    if (!arg)
        return;
    const char *c = (*env)->GetStringUTFChars(env, arg, NULL);
    if (!c)
        return;
    logarg(add ? "enableBulk" : "disableBulk", c);

    const char *p = c;
    while ((p = strstr(p, "\"cosmeticId\""))) {
        p += 12;
        while (*p && (*p == ':' || *p == ' ' || *p == '"'))
            p++;
        int id = atoi(p);
        if (add)
            equip_add(id, NULL);
        else
            equip_remove(id, NULL);
    }
    (*env)->ReleaseStringUTFChars(env, arg, c);
}

static jstring JNICALL h_enableBulk(JNIEnv *env, jobject self, jstring arg)
{
    (void)self;
    bulk_apply(env, arg, 1);
    logmsg("enableCosmeticsBulk -> saved");
    return (*env)->NewStringUTF(env, SUCCESS_JSON);
}

static jstring JNICALL h_disableBulk(JNIEnv *env, jobject self, jstring arg)
{
    (void)self;
    bulk_apply(env, arg, 0);
    logmsg("disableCosmeticBulk -> saved");
    return (*env)->NewStringUTF(env, SUCCESS_JSON);
}

/*
 * updateCosmetic: save the per-cosmetic setting locally and answer success. We
 * must NOT pass it through: the server rejects premium cosmetic updates we
 * aren't entitled to, which pops a "Failed to update..." / rate-limit warning
 * and makes the client revert the change. Returning success (like the equip
 * hooks) lets the client apply it live; our injection into getAvailableCosmetics
 * restores it on the next launch.
 */
static jstring JNICALL h_update(JNIEnv *env, jobject self, jstring arg)
{
    (void)self;
    if (arg) {
        const char *c = (*env)->GetStringUTFChars(env, arg, NULL);
        if (c) {
            logarg("updateCosmetic", c);
            settings_save(c);
            logmsg("updateCosmetic -> settings saved (local)");
            (*env)->ReleaseStringUTFChars(env, arg, c);
        }
    }
    return (*env)->NewStringUTF(env, SUCCESS_JSON);
}

/* ========================================================================== */
/*  Agent setup                                                               */
/* ========================================================================== */

/*
 * NativeMethodBind fires when a native method is about to be bound to its C
 * implementation. For each cosmetic method we care about, save the original
 * (*addr) and redirect the binding (*new_addr) to our hook.
 */
static void JNICALL OnBind(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread,
                           jmethodID method, void *addr, void **new_addr)
{
    (void)jni; (void)thread;
    char *name = NULL, *sig = NULL;

    if ((*jvmti)->GetMethodName(jvmti, method, &name, &sig, NULL) == JVMTI_ERROR_NONE && name) {
        int hit = 1;
        if      (!strcmp(name, "getAvailableCosmetics")) { o_getAvail    = (fn_string_to_string)addr; *new_addr = (void *)&h_getAvail;    }
        else if (!strcmp(name, "getStoreItems"))         { o_getStore    = (fn_void_to_string)addr;    *new_addr = (void *)&h_getStore;    }
        else if (!strcmp(name, "getWebPermissions"))     { o_webperm     = (fn_void_to_string)addr;    *new_addr = (void *)&h_webperm;     }
        else if (!strcmp(name, "enableCosmetic"))        { o_enable      = (fn_string_to_string)addr; *new_addr = (void *)&h_enable;      }
        else if (!strcmp(name, "disableCosmetic"))       { o_disable     = (fn_string_to_string)addr; *new_addr = (void *)&h_disable;     }
        else if (!strcmp(name, "updateCosmetic"))        { o_update      = (fn_string_to_string)addr; *new_addr = (void *)&h_update;      }
        else if (!strcmp(name, "enableCosmeticsBulk"))   { o_enableBulk  = (fn_string_to_string)addr; *new_addr = (void *)&h_enableBulk;  }
        else if (!strcmp(name, "disableCosmeticBulk"))   { o_disableBulk = (fn_string_to_string)addr; *new_addr = (void *)&h_disableBulk; }
        else                                               hit = 0;

        if (hit) {
            char b[160];
            snprintf(b, sizeof(b), "hooked %s", name);
            logmsg(b);
        }
    }

    if (name) (*jvmti)->Deallocate(jvmti, (unsigned char *)name);
    if (sig)  (*jvmti)->Deallocate(jvmti, (unsigned char *)sig);
}

/* Resolve the agent's data dir. An explicit -agentpath option wins (development
 * override); otherwise it is the shared Prometheus folder's badlion subfolder,
 * the same convention the other Prometheus patches use:
 *   <PROMETHEUS_FOLDER>\badlion   if PROMETHEUS_FOLDER is set, else
 *   %APPDATA%\.minecraft\prometheus\badlion. */
static void resolve_data_dir(const char *options)
{
    if (options && options[0]) {
        strncpy(g_dir, options, sizeof(g_dir) - 1);
        return;
    }
    const char *folder = getenv("PROMETHEUS_FOLDER");
    if (folder && folder[0]) {
        snprintf(g_dir, sizeof(g_dir), "%s\\badlion", folder);
        return;
    }
    const char *appdata = getenv("APPDATA");
    if (appdata && appdata[0]) {
        snprintf(g_dir, sizeof(g_dir), "%s\\.minecraft\\prometheus\\badlion", appdata);
        return;
    }
    strncpy(g_dir, "prometheus\\badlion", sizeof(g_dir) - 1);
}

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM *vm, char *options, void *reserved)
{
    (void)reserved;

    resolve_data_dir(options);
    make_dirs(g_dir);
    InitializeCriticalSection(&g_lock);

    /* restore saved state */
    load_catalog_file();
    load_full_file();
    load_fullstore_file();
    equip_load();
    settings_load();
    {
        char b[224];
        snprintf(b, sizeof(b),
                 "unlock agent loaded (catalog %s, full-catalog %s, full-store %s, "
                 "%d equipped, %d settings restored)",
                 g_catalog ? "preloaded" : "none",
                 g_full    ? "loaded"    : "none",
                 g_fullstore ? "loaded"  : "none",
                 g_equip_n, g_set_n);
        logmsg(b);
    }

    /* arm the NativeMethodBind hook */
    if ((*vm)->GetEnv(vm, (void **)&g_jvmti, JVMTI_VERSION_1_2) != JNI_OK || !g_jvmti) {
        logmsg("GetEnv failed");
        return JNI_OK;
    }
    jvmtiCapabilities caps;
    memset(&caps, 0, sizeof(caps));
    caps.can_generate_native_method_bind_events = 1;
    if ((*g_jvmti)->AddCapabilities(g_jvmti, &caps) != JVMTI_ERROR_NONE) {
        logmsg("AddCaps failed");
        return JNI_OK;
    }
    jvmtiEventCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.NativeMethodBind = &OnBind;
    (*g_jvmti)->SetEventCallbacks(g_jvmti, &cb, sizeof(cb));
    (*g_jvmti)->SetEventNotificationMode(g_jvmti, JVMTI_ENABLE,
                                         JVMTI_EVENT_NATIVE_METHOD_BIND, NULL);
    logmsg("armed");
    return JNI_OK;
}

JNIEXPORT void JNICALL Agent_OnUnload(JavaVM *vm)
{
    (void)vm;
}
