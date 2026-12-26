/*
 * Unit tests for src/blunlock.c. The agent is one file of static functions, so this includes it whole and calls them
 * directly; nothing in the DLL changes for the tests. What needs a JVM (the hooks themselves) is in tests/agent.
 *
 *   test_blunlock.exe <empty work folder> <junit.xml>
 *
 * test.ps1 builds it with AddressSanitizer, so a write past a buffer fails the run even when nothing crashes.
 */
#include "blunlock.c"

/* ---- harness ------------------------------------------------------------------------------------------------- */

static char g_work[MAX_PATH];
static char g_failure[4096];
static int  g_test_no = 0;

#define CHECK(cond) check((cond) ? 1 : 0, #cond, __LINE__)
#define CHECK_STR(actual, expected) check_str((actual), (expected), __LINE__)

static void fail(int line, const char *text)
{
    size_t n = strlen(g_failure);
    snprintf(g_failure + n, sizeof(g_failure) - n, "line %d: %.700s\n", line, text);
}

static void check(int ok, const char *expr, int line)
{
    if (!ok)
        fail(line, expr);
}

static void check_str(const char *actual, const char *expected, int line)
{
    if (actual && !strcmp(actual, expected))
        return;
    char b[700];
    snprintf(b, sizeof(b), "expected <%.300s> but was <%.300s>", expected, actual ? actual : "(null)");
    fail(line, b);
}

/* Every test starts like a fresh launch, in its own empty data folder. */
static void forget(void)
{
    int i;
    free(g_catalog);   g_catalog = NULL;
    free(g_real);      g_real = NULL;
    free(g_full);      g_full = NULL;
    free(g_fullstore); g_fullstore = NULL;
    free(g_equip);     g_equip = NULL;  g_equip_n = g_equip_cap = 0;
    for (i = 0; i < g_set_n; i++)
        free(g_set[i]);
    free(g_set);       g_set = NULL;    g_set_n = g_set_cap = 0;
}

static void fresh(void)
{
    forget();
    memset(g_dir, 0, sizeof(g_dir));
    snprintf(g_dir, sizeof(g_dir), "%s\\%d", g_work, ++g_test_no);
    make_dirs(g_dir);
}

static char *slurp(const char *relative)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s", g_dir, relative);
    return read_file(path, 64 * 1024 * 1024);
}

static int file_exists(const char *relative)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s", g_dir, relative);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static void spit(const char *relative, const char *text)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s", g_dir, relative);
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static void check_file(const char *relative, const char *expected, int line)
{
    char *text = slurp(relative);
    check_str(text, expected, line);
    free(text);
}
#define CHECK_FILE(relative, expected) check_file((relative), (expected), __LINE__)

/* A strict JSON check: what we hand the client has to parse. Returns the position after the value, or NULL. */
static const char *json_value(const char *p);

static const char *json_space(const char *p)
{
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
        p++;
    return p;
}

static const char *json_string(const char *p)
{
    if (*p != '"')
        return NULL;
    for (p++; *p != '"'; p++) {
        if ((unsigned char)*p < 0x20)
            return NULL;
        if (*p == '\\' && !strchr("\"\\/bfnrtu", *++p))
            return NULL;
        if (!*p)
            return NULL;
    }
    return p + 1;
}

static const char *json_value(const char *p)
{
    p = json_space(p);
    if (*p == '"')
        return json_string(p);
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        p = json_space(p + 1);
        if (*p == close)
            return p + 1;
        for (;;) {
            if (close == '}') {
                p = json_string(json_space(p));
                if (!p)
                    return NULL;
                p = json_space(p);
                if (*p++ != ':')
                    return NULL;
            }
            p = json_value(p);
            if (!p)
                return NULL;
            p = json_space(p);
            if (*p == close)
                return p + 1;
            if (*p++ != ',')
                return NULL;
        }
    }
    if (!strncmp(p, "true", 4) || !strncmp(p, "null", 4))
        return p + 4;
    if (!strncmp(p, "false", 5))
        return p + 5;
    char *end;
    strtod(p, &end);
    return end == p ? NULL : end;
}

static int json_ok(const char *s)
{
    const char *end = s ? json_value(s) : NULL;
    return end && !*json_space(end);
}

/* How many items of a response's cosmetics array are (id, type); the last one is copied to out. */
static int items(const char *response, int id, const char *type, char *out, size_t out_sz)
{
    size_t start, end, pos, os, oe;
    int n = 0;
    out[0] = 0;
    if (!response || !find_cosmetics_array(response, &start, &end))
        return 0;
    pos = start;
    while (next_object(response, end, &pos, &os, &oe)) {
        char t[64];
        obj_type(response, os, oe, t, sizeof(t));
        if (obj_id(response, os, oe) == id && !strcmp(t, type)) {
            n++;
            snprintf(out, out_sz, "%.*s", (int)(oe - os), response + os);
        }
    }
    return n;
}

static int count(const char *s, const char *needle)
{
    int n = 0;
    for (; s && (s = strstr(s, needle)); s += strlen(needle))
        n++;
    return n;
}

/* An updateCosmetic argument whose extra_data holds one string of `len` characters. */
static char *big_setting(int id, const char *type, size_t len)
{
    char *arg = malloc(len + 256);
    int n = sprintf(arg, "{\"cosmetic\":%d,\"type\":\"%s\",\"delete\":false,\"extra_data\":{\"note\":\"", id, type);
    memset(arg + n, 'x', len);
    strcpy(arg + n + len, "\"}}");
    return arg;
}

/* ---- folders and files ---------------------------------------------------------------------------------------- */

static void data_folder_prefers_the_option_then_prometheus_folder_then_appdata(void)
{
    char *appdata = _strdup(getenv("APPDATA") ? getenv("APPDATA") : "");

    _putenv("PROMETHEUS_FOLDER=C:\\shared");
    _putenv("APPDATA=C:\\roaming");
    memset(g_dir, 0, sizeof(g_dir));
    resolve_data_dir("C:\\option");
    CHECK_STR(g_dir, "C:\\option");

    resolve_data_dir("");
    CHECK_STR(g_dir, "C:\\shared\\badlion");

    _putenv("PROMETHEUS_FOLDER=");
    resolve_data_dir(NULL);
    CHECK_STR(g_dir, "C:\\roaming\\.minecraft\\prometheus\\badlion");

    _putenv("APPDATA=");
    memset(g_dir, 0, sizeof(g_dir));
    resolve_data_dir(NULL);
    CHECK_STR(g_dir, "prometheus\\badlion");

    char restore[MAX_PATH + 16];
    snprintf(restore, sizeof(restore), "APPDATA=%s", appdata);
    _putenv(restore);
    free(appdata);
}

static void make_dirs_creates_every_missing_parent(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\a/b\\c", g_dir);
    make_dirs(path);
    CHECK(file_exists("a\\b\\c"));
    make_dirs(path);   /* again: nothing to do */
    make_dirs("");
}

static void read_file_refuses_missing_empty_and_oversized_files(void)
{
    spit("empty", "");
    spit("five", "12345");
    char path[MAX_PATH];
    CHECK(slurp("missing") == NULL);
    CHECK(slurp("empty") == NULL);
    snprintf(path, sizeof(path), "%s\\five", g_dir);
    CHECK(read_file(path, 5) == NULL);
    char *text = read_file(path, 6);
    CHECK_STR(text, "12345");
    free(text);
}

/* ---- the equipped set ------------------------------------------------------------------------------------------ */

static void equipping_replaces_the_item_of_the_same_type_only(void)
{
    equip_add(1, "CAPE");
    equip_add(7, "PET");
    equip_add(2, "CAPE");
    CHECK(!equip_has(1, "CAPE"));
    CHECK(equip_has(2, "CAPE"));
    CHECK(equip_has(7, "PET"));
    CHECK(!equip_has(7, "CAPE"));
    CHECK(g_equip_n == 2);
}

static void one_id_can_be_equipped_in_two_types(void)
{
    equip_add(1, "INSIDER_NAMETAG_ICON");
    equip_add(1, "INSIDER_NAMETAG_BORDER");
    CHECK(g_equip_n == 2);
    equip_remove(1, "INSIDER_NAMETAG_ICON");
    CHECK(!equip_has(1, "INSIDER_NAMETAG_ICON"));
    CHECK(equip_has(1, "INSIDER_NAMETAG_BORDER"));
}

static void equipping_twice_keeps_one_entry_and_a_missing_id_is_ignored(void)
{
    equip_add(5, "HAT");
    equip_add(5, "HAT");
    equip_add(-1, "HAT");
    CHECK(g_equip_n == 1);
    equip_add(9, NULL);
    equip_add(9, "");
    CHECK(g_equip_n == 2);
}

static void unequipping_by_type_and_by_id(void)
{
    equip_add(1, "MASK");
    equip_add(2, "HAT");
    equip_add(3, "PET");
    equip_remove_type("MASK");
    equip_remove_type("");
    equip_remove_type(NULL);
    CHECK(!equip_has(1, "MASK"));
    CHECK(g_equip_n == 2);
    equip_remove(2, NULL);
    CHECK(!equip_has(2, "HAT"));
    CHECK(equip_has(3, "PET"));
    CHECK_FILE("equipped.txt", "3 PET\r\n");
}

static void an_entry_without_a_type_matches_every_type(void)
{
    equip_add(4, NULL);
    CHECK(equip_has(4, "WINGS"));
    CHECK(equip_has(4, NULL));
    CHECK(!equip_has(5, "WINGS"));
}

static void equipped_items_survive_a_restart(void)
{
    int i;
    char type[32];
    for (i = 0; i < 40; i++) {   /* past the array's first size */
        sprintf(type, "TYPE_%d", i);
        equip_add(i, type);
    }
    forget();
    equip_load();
    CHECK(g_equip_n == 40);
    CHECK(equip_has(0, "TYPE_0"));
    CHECK(equip_has(39, "TYPE_39"));
}

static void loading_skips_junk_and_keeps_the_last_item_of_a_type(void)
{
    spit("equipped.txt", "1 CAPE\nnot a line\n\n2 CAPE\n3 PET\n");
    equip_load();
    CHECK(g_equip_n == 2);
    CHECK(!equip_has(1, "CAPE"));
    CHECK(equip_has(2, "CAPE"));
    CHECK(equip_has(3, "PET"));
}

static void the_old_id_only_file_gets_its_types_from_the_catalog(void)
{
    g_catalog = _strdup("{\"cosmetics\":[{\"cosmeticId\":12,\"cosmeticType\":\"EARS\"}]}");
    g_real = _strdup("{\"cosmetics\":[{\"cosmeticId\":13,\"cosmeticType\":\"TAIL\"},"
                     "{\"cosmeticId\":15,\"name\":\"no type\"}]}");
    spit("equipped.txt", "12\n13\n14\n15\n");
    equip_load();
    CHECK(g_equip_n == 4);
    CHECK(equip_has(12, "EARS") && !equip_has(12, "TAIL"));
    CHECK(equip_has(13, "TAIL") && !equip_has(13, "EARS"));
    CHECK(equip_has(14, "ANYTHING"));   /* unknown id: no type to restrict it to */
    CHECK(equip_has(15, "ANYTHING"));
}

static void a_change_that_cant_be_saved_lasts_until_the_game_closes(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\equipped.txt", g_dir);
    make_dirs(path);   /* a folder where the file goes */
    equip_add(1, "CAPE");
    CHECK(equip_has(1, "CAPE"));
}

static void nothing_saved_yet_loads_nothing(void)
{
    equip_load();
    settings_load();
    CHECK(g_equip_n == 0);
    CHECK(g_set_n == 0);
}

/* ---- settings --------------------------------------------------------------------------------------------------- */

static void settings_are_keyed_by_id_and_type(void)
{
    char key[96];
    settings_key("{\"cosmetic\":1,\"type\":\"CAPE\"}", key, sizeof(key));
    CHECK_STR(key, "id_1__CAPE");
    settings_key("{\"type\": \"CAPE\", \"cosmetic\": 1}", key, sizeof(key));
    CHECK_STR(key, "id_1__CAPE");
    settings_key("{\"cosmetic\":-1,\"type\":\"CAPE\"}", key, sizeof(key));
    CHECK_STR(key, "type_CAPE");
    settings_key("{\"cosmetic\":3}", key, sizeof(key));
    CHECK_STR(key, "id_3__X");
    settings_key("{}", key, sizeof(key));
    CHECK_STR(key, "unknown");
}

static void settings_of_one_type_never_overwrite_anothers(void)
{
    settings_save("{\"cosmetic\":1,\"type\":\"INSIDER_NAMETAG_ICON\",\"extra_data\":{\"a\":1}}");
    settings_save("{\"cosmetic\":1,\"type\":\"INSIDER_NAMETAG_BORDER\",\"extra_data\":{\"b\":2}}");
    CHECK(g_set_n == 2);
    CHECK_FILE("settings\\id_1__INSIDER_NAMETAG_ICON.json",
               "{\"cosmetic\":1,\"type\":\"INSIDER_NAMETAG_ICON\",\"extra_data\":{\"a\":1}}");
    CHECK_FILE("settings\\id_1__INSIDER_NAMETAG_BORDER.json",
               "{\"cosmetic\":1,\"type\":\"INSIDER_NAMETAG_BORDER\",\"extra_data\":{\"b\":2}}");
}

static void saving_again_replaces_the_setting_and_a_restart_restores_it(void)
{
    int i;
    char arg[128];
    settings_save("{\"cosmetic\":1,\"type\":\"PET\",\"extra_data\":{\"v\":\"old\"}}");
    settings_save("{\"cosmetic\":1,\"type\":\"PET\",\"extra_data\":{\"v\":\"new\"}}");
    CHECK(g_set_n == 1);
    for (i = 2; i < 40; i++) {   /* past the table's first size */
        sprintf(arg, "{\"cosmetic\":%d,\"type\":\"PET\",\"extra_data\":{}}", i);
        settings_save(arg);
    }
    forget();
    settings_load();
    CHECK(g_set_n == 39);
    char *extra = setting_extra_for(1, "PET");
    CHECK_STR(extra, "{\"v\":\"new\"}");
    free(extra);
}

static void saving_removes_the_old_id_only_file(void)
{
    make_dirs(g_dir);
    settings_save("{\"cosmetic\":-1,\"type\":\"CAPE\"}");   /* makes the folder */
    spit("settings\\id_8.json", "{}");
    settings_save("{\"cosmetic\":8,\"type\":\"CAPE\"}");
    CHECK(!file_exists("settings\\id_8.json"));
    CHECK(file_exists("settings\\id_8__CAPE.json"));
}

static void extra_data_is_cut_out_whole(void)
{
    char *extra = extract_extra("{\"extra_data\": {\"pet\":\"{\\\"name\\\":\\\"}\\\"}\",\"n\":{\"m\":1}},\"delete\":false}");
    CHECK_STR(extra, "{\"pet\":\"{\\\"name\\\":\\\"}\\\"}\",\"n\":{\"m\":1}}");
    free(extra);
    CHECK(extract_extra("{\"cosmetic\":1}") == NULL);
    CHECK(extract_extra("{\"extra_data\":null}") == NULL);
}

static void settings_of_the_id_win_over_settings_of_the_type(void)
{
    set_mem_put("{\"cosmetic\":-1,\"type\":\"CAPE\",\"extra_data\":{\"color\":1,\"glint\":true}}");
    char *extra = setting_extra_for(5, "CAPE");
    CHECK_STR(extra, "{\"color\":1,\"glint\":true}");
    free(extra);
    set_mem_put("{\"cosmetic\":5,\"type\":\"CAPE\",\"extra_data\":{\"color\":2}}");
    extra = setting_extra_for(5, "CAPE");
    CHECK_STR(extra, "{\"color\":1,\"glint\":true,\"color\":2}");   /* the client's parser keeps the last one */
    free(extra);
    CHECK(setting_extra_for(5, "PET") == NULL);
    set_mem_put("{\"cosmetic\":6,\"type\":\"HAT\",\"extra_data\":{}}");
    extra = setting_extra_for(6, "HAT");
    CHECK_STR(extra, "{}");
    free(extra);
}

static void a_setting_that_cant_be_read_is_skipped(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\settings\\folder.json", g_dir);
    make_dirs(path);
    spit("settings\\id_6__HAT.json", "{\"cosmetic\":6,\"type\":\"HAT\",\"extra_data\":{\"color\":3}}");
    settings_load();
    CHECK(g_set_n == 1);
    char *extra = setting_extra_for(6, "HAT");
    CHECK_STR(extra, "{\"color\":3}");
    free(extra);
}

/* ---- JSON scanning ---------------------------------------------------------------------------------------------- */

static void the_cosmetics_array_is_found_past_brackets_in_strings(void)
{
    const char *s = "{\"x\":1,\"cosmetics\": [{\"n\":\"]\\\"]\"},[1]],\"y\":[]}";
    size_t start, end;
    CHECK(find_cosmetics_array(s, &start, &end));
    char inner[64];
    snprintf(inner, sizeof(inner), "%.*s", (int)(end - start), s + start);
    CHECK_STR(inner, "{\"n\":\"]\\\"]\"},[1]");
    CHECK(!find_cosmetics_array("{}", &start, &end));
    CHECK(!find_cosmetics_array("{\"cosmetics\":null}", &start, &end));
    CHECK(!find_cosmetics_array("{\"cosmetics\":[{", &start, &end));
}

static void objects_are_walked_past_braces_in_strings(void)
{
    const char *s = " {\"cosmeticId\":1,\"n\":\"}{\\\"\"} , {\"cosmeticId\": \"22\",\"d\":{\"e\":{}}}";
    size_t pos = 0, os, oe, len = strlen(s);
    char type[8];
    CHECK(next_object(s, len, &pos, &os, &oe) && obj_id(s, os, oe) == 1);
    CHECK(next_object(s, len, &pos, &os, &oe) && obj_id(s, os, oe) == 22);
    CHECK(oe == len);
    obj_type(s, os, oe, type, sizeof(type));
    CHECK_STR(type, "");
    CHECK(!next_object(s, len, &pos, &os, &oe));
    CHECK(obj_id("{\"a\":1}", 0, 7) == -1);
}

static void a_type_longer_than_its_buffer_is_cut(void)
{
    const char *s = "{\"cosmeticType\":\"ABCDEFGHIJ\"}";
    char type[5];
    obj_type(s, 0, strlen(s), type, sizeof(type));
    CHECK_STR(type, "ABCD");
}

static void arguments_give_their_id_and_type(void)
{
    char type[64];
    CHECK(parse_first_id("{\"cosmeticId\":29,\"type\":\"BANDANA\"}") == 29);
    CHECK(parse_first_id("{\"cosmeticId\": \"30\"}") == 30);
    CHECK(parse_first_id("{\"cosmeticType\":\"MASK\"}") == -1);
    CHECK(parse_first_id(NULL) == -1);
    parse_any_type("{\"cosmeticId\":29,\"type\":\"BANDANA\"}", type, sizeof(type));
    CHECK_STR(type, "BANDANA");
    parse_any_type("{\"cosmeticType\":\"MASK\"}", type, sizeof(type));
    CHECK_STR(type, "MASK");
    parse_any_type("{}", type, sizeof(type));
    CHECK_STR(type, "");
}

static void only_real_answers_are_cached(void)
{
    cache_catalog("{\"error\":\"rate_limited\",\"cosmetics\":[]}");
    cache_real("{\"error\":\"rate_limited\"}");
    cache_catalog(NULL);
    CHECK(g_catalog == NULL && g_real == NULL);
    CHECK(!file_exists("real_latest.json"));
    cache_catalog("{\"cosmetics\":[1]}");
    cache_catalog("{\"cosmetics\":[2]}");
    cache_real("{\"cosmetics\":[3]}");
    CHECK_STR(g_catalog, "{\"cosmetics\":[2]}");
    CHECK_STR(g_real, "{\"cosmetics\":[3]}");
    CHECK_FILE("real_latest.json", "{\"cosmetics\":[3]}");
}

/* ---- the catalog from cosmetics.json ------------------------------------------------------------------------------ */

static const char *GAME_JSON =
    "{\"version\":1,\"registeredCosmetics\":{\n"
    "  \"CAPE\": [{\"cosmeticId\":1,\"name\":\"Say \\\"hi\\\"\",\"d\":{\"x\":[\"]\"]}}, {\"cosmeticId\":2}],\n"
    "  \"BOOTS\":[{\"cosmeticId\":3,\"name\":\"Boots\"}],\n"
    "  \"EMPTY\":[],\n"
    "  \"PET\":[{\"name\":\"no id\"},{\"cosmeticId\":1,\"name\":\"Dog\"}]\n"
    "},\"other\":{\"HAT\":[{\"cosmeticId\":99}]}}";

static void both_catalogs_hold_every_safe_cosmetic(void)
{
    char *full, *store, item[1024];
    build_catalogs_from_json(GAME_JSON, &full, &store);
    CHECK(json_ok(full));
    CHECK(json_ok(store));
    CHECK(count(full, "\"cosmeticId\"") == 3);
    CHECK(count(store, "\"cosmeticId\"") == 3);
    CHECK(items(full, 1, "CAPE", item, sizeof(item)) == 1);
    CHECK_STR(item, "{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\",\"cosmeticData\":{},\"active\":false,"
                    "\"globalData\":{},\"sourceData\":{\"source\":\"BLD3\"}}");
    CHECK(items(store, 1, "CAPE", item, sizeof(item)) == 1);
    CHECK(strstr(item, "\"name\":\"Say \\\"hi\\\"\"") && strstr(item, "\"category\":\"cape\""));
    CHECK(items(store, 2, "CAPE", item, sizeof(item)) == 1 && strstr(item, "\"name\":\"item\""));
    CHECK(items(full, 1, "PET", item, sizeof(item)) == 1);
    CHECK(items(full, 3, "BOOTS", item, sizeof(item)) == 0);   /* a type the client's parser may reject */
    CHECK(items(full, 99, "HAT", item, sizeof(item)) == 0);    /* outside registeredCosmetics */
    CHECK(strstr(store, "\"latestProductIds\":[]") != NULL);
    free(full);
    free(store);
}

static void every_cosmetic_is_dumped_even_unsafe_ones(void)
{
    char *full, *store;
    build_catalogs_from_json(GAME_JSON, &full, &store);
    free(full);
    free(store);
    CHECK_FILE("dumps\\BOOTS\\3.json", "{\"cosmeticId\":3,\"name\":\"Boots\"}");
    CHECK_FILE("dumps\\CAPE\\2.json", "{\"cosmeticId\":2}");
    CHECK_FILE("dumps\\PET\\1.json", "{\"cosmeticId\":1,\"name\":\"Dog\"}");
}

static void a_dump_is_only_written_when_it_changed(void)
{
    CHECK(dump_cosmetic("CAPE", 1, "{\"a\":1}", 7) == 1);
    CHECK(dump_cosmetic("CAPE", 1, "{\"a\":1}", 7) == 0);
    CHECK(dump_cosmetic("CAPE", 1, "{\"a\":2}", 7) == 1);
    CHECK(dump_cosmetic("CAPE", 1, "{\"a\":22}", 8) == 1);
    CHECK_FILE("dumps\\CAPE\\1.json", "{\"a\":22}");
}

static void a_dump_never_leaves_its_folder(void)
{
    CHECK(dump_cosmetic("..\\..\\EVIL", 1, "{}", 2) == 0);
    CHECK(dump_cosmetic("C:", 1, "{}", 2) == 0);
    CHECK(dump_cosmetic("", 1, "{}", 2) == 0);
    CHECK(dump_cosmetic(NULL, 1, "{}", 2) == 0);
    CHECK(dump_cosmetic("CAPE", -1, "{}", 2) == 0);
    CHECK(!file_exists("dumps"));
}

static void an_unknown_cosmetics_json_gives_no_catalog(void)
{
    char *full, *store;
    build_catalogs_from_json("{\"cosmetics\":{}}", &full, &store);
    CHECK(full == NULL && store == NULL);
    build_catalogs_from_json("{\"registeredCosmetics\":[]", &full, &store);
    CHECK(full == NULL && store == NULL);
}

static void a_cut_off_cosmetics_json_never_crashes(void)
{
    size_t n, len = strlen(GAME_JSON);
    char *copy = malloc(len + 1);
    for (n = 0; n < len; n++) {
        char *full, *store;
        memcpy(copy, GAME_JSON, n);
        copy[n] = 0;
        build_catalogs_from_json(copy, &full, &store);
        if (full && (!json_ok(full) || !json_ok(store))) {
            char b[64];
            sprintf(b, "invalid catalog when cut at %d", (int)n);
            fail(__LINE__, b);
        }
        free(full);
        free(store);
    }
    free(copy);
}

/* Our items are longer than the smallest source items, so many of those outgrow the source's own size. */
static void a_catalog_of_many_small_items_fits(void)
{
    enum { N = 5000 };
    char *js = malloc(N * 32 + 128), *full, *store;
    size_t n = sprintf(js, "{\"registeredCosmetics\":{\"CAPE\":[");
    int i;
    for (i = 0; i < N; i++)
        n += sprintf(js + n, "%s{\"cosmeticId\":%d}", i ? "," : "", i);
    strcpy(js + n, "]}}");
    /* only the catalog matters here, not 5000 files */
    snprintf(g_dir, sizeof(g_dir), "%s\\missing\\<", g_work);
    build_catalogs_from_json(js, &full, &store);
    CHECK(json_ok(full) && json_ok(store));
    CHECK(count(full, "\"cosmeticId\"") == N);
    CHECK(count(store, "\"cosmeticId\"") == N);
    free(js);
    free(full);
    free(store);
}

static void names_are_copied_with_their_escapes(void)
{
    char name[8];
    const char *s = "{\"name\":\"a\\\\\"}";
    extract_name(s, 0, strlen(s), name, sizeof(name));
    CHECK_STR(name, "a\\\\");
    CHECK(type_is_safe("CAPE") && type_is_safe("BLC_NAMETAG_ICON"));
    CHECK(!type_is_safe("BOOTS") && !type_is_safe("cape") && !type_is_safe(""));
}

/* ---- the getAvailableCosmetics answer --------------------------------------------------------------------------- */

static void without_any_catalog_there_is_no_answer(void)
{
    CHECK(build_merged_locked() == NULL);
}

static void the_answer_has_store_owned_and_full_catalog_items_once(void)
{
    char item[512];
    g_catalog = _strdup("{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\",\"name\":\"store\"}]}");
    g_real = _strdup("{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\",\"name\":\"owned\"},"
                     "{\"cosmeticId\":2,\"cosmeticType\":\"PET\",\"name\":\"owned\"}]}");
    g_full = _strdup("{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\",\"name\":\"full\"},"
                     "{\"cosmeticId\":2,\"cosmeticType\":\"PET\",\"name\":\"full\"},"
                     "{\"cosmeticId\":1,\"cosmeticType\":\"PET\",\"name\":\"full\"}]}");
    char *r = build_merged_locked();
    CHECK(json_ok(r));
    CHECK(count(r, "\"cosmeticId\"") == 3);
    CHECK(items(r, 1, "CAPE", item, sizeof(item)) == 1 && strstr(item, "store"));
    CHECK(items(r, 2, "PET", item, sizeof(item)) == 1 && strstr(item, "owned"));
    CHECK(items(r, 1, "PET", item, sizeof(item)) == 1 && strstr(item, "full"));
    CHECK(!strstr(r, "\"active\":true"));
    free(r);
}

static void only_the_equipped_item_of_a_type_is_active(void)
{
    char item[512];
    /* the server still says cape 1 is worn */
    g_catalog = _strdup("{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\",\"active\":true},"
                        "{\"cosmeticId\":2,\"active\":false,\"cosmeticType\":\"CAPE\"},"
                        "{\"active\":true,\"cosmeticId\":2,\"cosmeticType\":\"PET\"}]}");
    equip_add(2, "CAPE");
    char *r = build_merged_locked();
    CHECK(json_ok(r));
    CHECK(count(r, "\"active\"") == 1);
    CHECK(items(r, 2, "CAPE", item, sizeof(item)) == 1);
    CHECK_STR(item, "{\"active\":true,\"cosmeticId\":2,\"cosmeticType\":\"CAPE\"}");
    CHECK(items(r, 1, "CAPE", item, sizeof(item)) == 1);
    CHECK_STR(item, "{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\"}");
    free(r);
}

static void an_active_flag_of_another_shape_is_left_alone(void)
{
    g_catalog = _strdup("{\"cosmetics\":[{\"cosmeticId\":1,\"active\":null,\"cosmeticType\":\"CAPE\"}]}");
    char *r = build_merged_locked();
    CHECK_STR(r, "{\"cosmetics\":[{\"cosmeticId\":1,\"active\":null,\"cosmeticType\":\"CAPE\"}]}");
    free(r);
}

static void saved_settings_go_into_global_and_cosmetic_data(void)
{
    char item[1024];
    g_full = _strdup("{\"cosmetics\":[{\"cosmeticId\":53,\"cosmeticType\":\"PET\",\"cosmeticData\":{\"k\":1},"
                     "\"active\":false,\"globalData\":{\"old\":{\"x\":\"}\"}},\"sourceData\":{}},"
                     "{\"cosmeticId\":54,\"cosmeticType\":\"PET\",\"cosmeticData\":{ },\"globalData\":null}]}");
    set_mem_put("{\"cosmetic\":53,\"type\":\"PET\",\"extra_data\":{\"petData\":\"{\\\"side\\\":\\\"RIGHT\\\"}\"}}");
    set_mem_put("{\"cosmetic\":54,\"type\":\"PET\",\"extra_data\":{\"color\":-1}}");
    equip_add(53, "PET");
    char *r = build_merged_locked();
    CHECK(json_ok(r));
    CHECK(items(r, 53, "PET", item, sizeof(item)) == 1);
    CHECK_STR(item, "{\"active\":true,\"globalData\":{\"petData\":\"{\\\"side\\\":\\\"RIGHT\\\"}\"},"
                    "\"cosmeticId\":53,\"cosmeticType\":\"PET\","
                    "\"cosmeticData\":{\"petData\":\"{\\\"side\\\":\\\"RIGHT\\\"}\",\"k\":1},\"sourceData\":{}}");
    CHECK(items(r, 54, "PET", item, sizeof(item)) == 1 && !strstr(item, "color"));   /* saved, but not worn */
    free(r);

    equip_add(54, "PET");
    r = build_merged_locked();
    CHECK(json_ok(r));
    CHECK(items(r, 54, "PET", item, sizeof(item)) == 1);
    CHECK_STR(item, "{\"active\":true,\"globalData\":{\"color\":-1},\"cosmeticId\":54,\"cosmeticType\":\"PET\","
                    "\"cosmeticData\":{\"color\":-1 }}");
    free(r);
}

static void saved_nametags_become_items_of_their_own(void)
{
    char item[512];
    g_full = _strdup("{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"INSIDER_NAMETAG_ICON\",\"active\":false}]}");
    set_mem_put("{\"cosmetic\":1,\"type\":\"INSIDER_NAMETAG_ICON\",\"extra_data\":{\"icon\":4}}");
    set_mem_put("{\"cosmetic\":-1,\"type\":\"INSIDER_NAMETAG_BORDER\",\"extra_data\":{\"b\":1}}");
    set_mem_put("{\"cosmetic\":2,\"type\":\"INSIDER_NAMETAG_BORDER\"}");   /* nothing to apply */
    char *r = build_merged_locked();
    CHECK(json_ok(r));
    CHECK(count(r, "\"cosmeticId\"") == 2);
    CHECK(items(r, 1, "INSIDER_NAMETAG_ICON", item, sizeof(item)) == 1);
    CHECK(strstr(item, "\"active\":true") && strstr(item, "\"globalData\":{\"icon\":4}"));
    CHECK(items(r, -1, "INSIDER_NAMETAG_BORDER", item, sizeof(item)) == 1);
    free(r);
}

/* Settings go into the answer twice, and nothing limits their size. */
static void large_settings_fit_the_answer(void)
{
    size_t sizes[] = { 100, 3000, 5000, 60000 };
    int i;
    for (i = 0; i < 4; i++) {
        forget();
        g_full = _strdup("{\"cosmetics\":[{\"cosmeticId\":53,\"cosmeticType\":\"PET\",\"cosmeticData\":{}}]}");
        char *pet = big_setting(53, "PET", sizes[i]), *icon = big_setting(1, "INSIDER_NAMETAG_ICON", sizes[i]);
        set_mem_put(pet);
        set_mem_put(icon);
        equip_add(53, "PET");
        char *r = build_merged_locked();
        CHECK(json_ok(r));
        CHECK(r && strlen(r) > 3 * sizes[i]);
        free(r);
        free(pet);
        free(icon);
    }
}

static void a_large_catalog_is_merged_whole(void)
{
    enum { N = 3000 };
    char *full = malloc(N * 64 + 64);
    size_t n = sprintf(full, "{\"cosmetics\":[");
    int i;
    for (i = 0; i < N; i++)
        n += sprintf(full + n, "%s{\"cosmeticId\":%d,\"cosmeticType\":\"HAT\"}", i ? "," : "", i);
    strcpy(full + n, "]}");
    g_full = full;
    g_catalog = _strdup(full);
    char *r = build_merged_locked();
    CHECK(json_ok(r));
    CHECK(count(r, "\"cosmeticId\"") == N);
    free(r);
}

/* ---- the getStoreItems answer ------------------------------------------------------------------------------------ */

static void the_store_gains_what_it_lacks_and_keeps_its_tail(void)
{
    g_fullstore = _strdup("{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\"},"
                          "{\"cosmeticId\":1,\"cosmeticType\":\"PET\"}],\"latestProductIds\":[]}");
    char *r = build_store_merged("{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\",\"price\":5}],"
                                 "\"latestProductIds\":[7]}");
    CHECK_STR(r, "{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\",\"price\":5},"
                 "{\"cosmeticId\":1,\"cosmeticType\":\"PET\"}],\"latestProductIds\":[7]}");
    free(r);
    r = build_store_merged("{\"cosmetics\":[]}");
    CHECK(json_ok(r));
    CHECK(count(r, "\"cosmeticId\"") == 2);
    free(r);
}

static void a_store_answer_of_another_shape_is_left_alone(void)
{
    CHECK(build_store_merged("{\"cosmetics\":[]}") == NULL);   /* no catalog to add */
    g_fullstore = _strdup("{\"cosmetics\":[]}");
    CHECK(build_store_merged(NULL) == NULL);
    CHECK(build_store_merged("{\"error\":\"rate_limited\"}") == NULL);
}

static void prebuilt_catalogs_are_read_from_the_folder(void)
{
    spit("catalog.json", "{\"cosmetics\":[1]}");
    spit("fullcatalog.json", "{\"cosmetics\":[2]}");
    spit("fullstore.json", "{\"cosmetics\":[3]}");
    load_catalog_file();
    load_full_file();
    load_fullstore_file();
    CHECK_STR(g_catalog, "{\"cosmetics\":[1]}");
    CHECK_STR(g_full, "{\"cosmetics\":[2]}");
    CHECK_STR(g_fullstore, "{\"cosmetics\":[3]}");
}

/* ---- main --------------------------------------------------------------------------------------------------------- */

typedef struct { const char *name; void (*run)(void); } test_t;
#define T(name) { #name, name }
static const test_t TESTS[] = {
    T(data_folder_prefers_the_option_then_prometheus_folder_then_appdata),
    T(make_dirs_creates_every_missing_parent),
    T(read_file_refuses_missing_empty_and_oversized_files),
    T(equipping_replaces_the_item_of_the_same_type_only),
    T(one_id_can_be_equipped_in_two_types),
    T(equipping_twice_keeps_one_entry_and_a_missing_id_is_ignored),
    T(unequipping_by_type_and_by_id),
    T(an_entry_without_a_type_matches_every_type),
    T(equipped_items_survive_a_restart),
    T(loading_skips_junk_and_keeps_the_last_item_of_a_type),
    T(the_old_id_only_file_gets_its_types_from_the_catalog),
    T(a_change_that_cant_be_saved_lasts_until_the_game_closes),
    T(nothing_saved_yet_loads_nothing),
    T(settings_are_keyed_by_id_and_type),
    T(settings_of_one_type_never_overwrite_anothers),
    T(saving_again_replaces_the_setting_and_a_restart_restores_it),
    T(saving_removes_the_old_id_only_file),
    T(extra_data_is_cut_out_whole),
    T(settings_of_the_id_win_over_settings_of_the_type),
    T(a_setting_that_cant_be_read_is_skipped),
    T(the_cosmetics_array_is_found_past_brackets_in_strings),
    T(objects_are_walked_past_braces_in_strings),
    T(a_type_longer_than_its_buffer_is_cut),
    T(arguments_give_their_id_and_type),
    T(only_real_answers_are_cached),
    T(both_catalogs_hold_every_safe_cosmetic),
    T(every_cosmetic_is_dumped_even_unsafe_ones),
    T(a_dump_is_only_written_when_it_changed),
    T(a_dump_never_leaves_its_folder),
    T(an_unknown_cosmetics_json_gives_no_catalog),
    T(a_cut_off_cosmetics_json_never_crashes),
    T(a_catalog_of_many_small_items_fits),
    T(names_are_copied_with_their_escapes),
    T(without_any_catalog_there_is_no_answer),
    T(the_answer_has_store_owned_and_full_catalog_items_once),
    T(only_the_equipped_item_of_a_type_is_active),
    T(an_active_flag_of_another_shape_is_left_alone),
    T(saved_settings_go_into_global_and_cosmetic_data),
    T(saved_nametags_become_items_of_their_own),
    T(large_settings_fit_the_answer),
    T(a_large_catalog_is_merged_whole),
    T(the_store_gains_what_it_lacks_and_keeps_its_tail),
    T(a_store_answer_of_another_shape_is_left_alone),
    T(prebuilt_catalogs_are_read_from_the_folder),
};

static void xml_text(FILE *f, const char *s)
{
    for (; *s; s++) {
        if (*s == '<')      fputs("&lt;", f);
        else if (*s == '&') fputs("&amp;", f);
        else if (*s == '"') fputs("&quot;", f);
        else                fputc(*s, f);
    }
}

int main(int argc, char **argv)
{
    enum { N = sizeof(TESTS) / sizeof(TESTS[0]) };
    static char failures[N][sizeof(g_failure)];
    int i, failed = 0;

    if (argc != 3) {
        fprintf(stderr, "usage: test_blunlock <empty work folder> <junit.xml>\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);   /* the last line names the test when one crashes */
    snprintf(g_work, sizeof(g_work), "%s", argv[1]);
    InitializeCriticalSection(&g_lock);

    for (i = 0; i < N; i++) {
        printf("%s ... ", TESTS[i].name);
        g_failure[0] = 0;
        fresh();
        TESTS[i].run();
        strcpy(failures[i], g_failure);
        printf(g_failure[0] ? "FAILED\n%s" : "ok\n", g_failure);
        failed += g_failure[0] != 0;
    }
    forget();

    FILE *f = fopen(argv[2], "w");
    if (!f) {
        fprintf(stderr, "can't write %s\n", argv[2]);
        return 2;
    }
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuite name=\"unit\" tests=\"%d\" failures=\"%d\">\n",
            (int)N, failed);
    for (i = 0; i < N; i++) {
        fprintf(f, "  <testcase classname=\"unit.blunlock\" name=\"%s\">", TESTS[i].name);
        if (failures[i][0]) {
            fputs("<failure message=\"", f);
            xml_text(f, failures[i]);
            fputs("\"/>", f);
        }
        fputs("</testcase>\n", f);
    }
    fputs("</testsuite>\n", f);
    fclose(f);
    printf("%d tests, %d failed\n", (int)N, failed);
    return failed ? 1 : 0;
}
