/* browse.c: 资源查找 + 下载 整合模块
 *
 * 输入名称或 ID，选中目标后直接下载其全部关联资源。
 *
 * 取代原来分开的"查找"和"下载"两个菜单:
 *  - 通用/BGM/谱面/舞台/动作/模型/Spine/贴纸: 直接搜 manifest 资源名
 *  - 歌曲: 歌名模糊 或 歌曲id
 *  - 卡片: 卡名/角色名模糊 或 卡id/角色id
 *  - 语音: 卡名模糊 或 卡id
 *
 * 卡片选择调用链:
 *   browse_main -> pager_picks(一级菜单) -> browse_card
 *       -> choose_cards(SQL 搜索) -> pick_rows(生成候选项并显示)
 *       -> 返回 card_id -> 查询卡片/角色/服装信息
 *       -> add_res(资源名查 manifest hash) -> download_resources
 *       -> net.c:dl_many -> net.c:dl_one
 *
 * 3D 模型选择链:
 *   browse_main -> pager_picks(一级菜单) -> browse_model
 *       -> choose_model_cards(SQL 搜索) -> pick_model_rows(显示 card/chara/dress)
 *       -> 返回 card_id -> 查询 open_dress_id 并拼装 3D 包名
 *       -> add_res -> download_resources
 *       -> net.c:dl_many -> net.c:dl_one
 * pager_picks 在 paper.c 中负责绘制列表与维护 dbdef.state；下载层最终拿到的是资源 name/hash/save_dir。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <windows.h>
#include <conio.h>
#include "../hand/sqlite3.h"
#include "../hand/browse.h"
#include "../hand/paper.h"
#include "../hand/net.h"
#include "../hand/util.h"
#include "../hand/cg.h"
#include "../hand/sticker.h"
#include "../hand/stage_map.h"
#include "../hand/unpack.h"

#define DB_PATH "master.mdb"          /* 卡片、角色、歌曲等主数据所在的数据库文件 */
#define MAX_ITEMS 1024                 /* 单次查询最多保留的待选资源数 */
#define MAX_SEARCH_ROWS 512            /* 对象搜索显示和接收的候选上限 */
#define DOWNLOAD_BATCH_SIZE 64         /* 每批交给下载器的最大任务数，避免栈上数组过大 */

/* 一条可下载资源 */
typedef struct {
    char disp[128];      /* 选择菜单显示文本；通常与资源名相同 */
    char name[256];      /* manifest 中的资源文件名，也是下载/CDN 路径分类依据 */
    char hash[64];       /* manifest 中该资源对应的 CDN 内容哈希 */
    wchar_t sub[64];     /* 保存目录名；最终落在 CGSS_DOWN\\<对象目录>\\<sub> */
} BItem;

/* 查资源名对应的 manifest hash；找到返回 0，SQL 失败或资源不存在返回 -1。 */
static int get_hash(sqlite3 *rdb, const char *name, char *hash_out, int n){
    sqlite3_stmt *stmt = NULL; /* SQLite 查询对象，查询完成后必须 finalize */
    if (sqlite3_prepare_v2(rdb, "SELECT hash FROM manifests WHERE name=?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
    int rc = -1; /* 默认表示未找到；查到资源行后改为 0 */
    if (sqlite3_step(stmt) == SQLITE_ROW){
        snprintf(hash_out, n, "%s", (const char*)sqlite3_column_text(stmt, 0));
        rc = 0;
    }
    sqlite3_finalize(stmt);
    return rc;
}

/* 已知资源名 -> 加入待选资源列表；manifest 中没有的资源提示后跳过。 */
static int add_res(sqlite3 *rdb, BItem *items, int *n,
                   const char *name, const wchar_t *sub){
    if (*n >= MAX_ITEMS) return 0;
    /* 同一资源名与保存子目录组合只保留一项，避免菜单和下载重复。 */
    for (int i = 0; i < *n; i++)
        if (strcmp(items[i].name, name) == 0 && wcscmp(items[i].sub, sub) == 0)
            return 0;
    if (get_hash(rdb, name, items[*n].hash, 64) != 0){
        printf("清单中无 %s\n", name);
        return 0;
    }
    snprintf(items[*n].name, sizeof items[*n].name, "%s", name);
    snprintf(items[*n].disp, sizeof items[*n].disp, "%s", name);
    wcscpy(items[*n].sub, sub);
    (*n)++;
    return 1;
}

/* 把 BItem 映射成 pager_picks 使用的 dbdef；tmp 必须预留 n+1 格放 END 哨兵。 */
static void make_menu(dbdef *tmp, BItem *items, int n){
    if (n < 0) n = 0;
    if (n > MAX_ITEMS) n = MAX_ITEMS;
    for (int i = 0; i < n; i++){
        snprintf(tmp[i].name, sizeof tmp[i].name, "%s", items[i].disp);
        tmp[i].func = NULL;
        tmp[i].state = 0;
    }
    snprintf(tmp[n].name, sizeof tmp[n].name, "END");
    tmp[n].func = NULL;
    tmp[n].state = 0;
}

/* 从 dbdef.state 收集用户勾选的资源下标；返回下标个数而不是成功下载数。 */
static int collect(const dbdef *tmp, int n, int *picked){
    int c = 0;
    for (int i = 0; i < n; i++)
        if (tmp[i].state) picked[c++] = i;
    return c;
}

static int is_sticker_resource(const char *name)
{
    static const char prefix[] = "spine_motion_sticker_";
    return name && strncmp(name, prefix, sizeof(prefix) - 1) == 0;
}

/* 下载一条资源到 wroot\sub；贴纸走专用目录并在下载后立即解包/转换。 */
static int download_item(const BItem *it, const wchar_t *wroot){
    wchar_t wsub[1300];

    if (is_sticker_resource(it->name)) {
        wchar_t sticker_root[1300], raw_dir[1300];
        wchar_t spine_dir[1300], png_dir[1300];

        swprintf(sticker_root, 1300, L"%ls\\贴纸", wroot);
        swprintf(raw_dir, 1300, L"%ls\\原文件unity3d", sticker_root);
        swprintf(spine_dir, 1300, L"%ls\\spine文件", sticker_root);
        swprintf(png_dir, 1300, L"%ls\\贴纸PNG", sticker_root);
        mkdirs(raw_dir);
        mkdirs(spine_dir);
        mkdirs(png_dir);

        if (dl_one(it->name, it->hash, raw_dir) == 0) {
            sticker_unpack_file(it->name, raw_dir, spine_dir, png_dir, 0);
            return 0;
        }
        return -1;
    }

    swprintf(wsub, 1300, L"%ls\\%ls", wroot, it->sub);
    mkdirs(wsub);
    return dl_one(it->name, it->hash, wsub);
}

static int download_resources(const BItem *items, int count, const wchar_t *wroot){
    if (count <= 0) return 0;
    int succeeded = 0; /* dl_many 返回的成功数；贴纸单项成功也计入此数 */
    for (int base = 0; base < count; base += DOWNLOAD_BATCH_SIZE){
        int batch_count = count - base; /* 当前批还剩多少个用户选择项 */
        if (batch_count > DOWNLOAD_BATCH_SIZE) batch_count = DOWNLOAD_BATCH_SIZE;
        DlTask tasks[DOWNLOAD_BATCH_SIZE]; /* 发给通用并发下载器的非贴纸任务 */
        wchar_t dirs[DOWNLOAD_BATCH_SIZE][1300]; /* 与 tasks 一一对应，目录需活到 dl_many 返回 */
        int stickers[DOWNLOAD_BATCH_SIZE]; /* 本批中需专用后处理的贴纸 items 下标 */
        int ntasks = 0, nsticker = 0; /* 两种任务分别计数 */

        for (int i = 0; i < batch_count; i++){
            int index = base + i;
            const BItem *item = &items[index];
            if (is_sticker_resource(item->name)){
                stickers[nsticker++] = index;
                continue;
            }
            swprintf(dirs[ntasks], 1300, L"%ls\\%ls", wroot, item->sub);
            mkdirs(dirs[ntasks]);
            tasks[ntasks].name = item->name;
            tasks[ntasks].hash = item->hash;
            tasks[ntasks].save_dir = dirs[ntasks];
            ntasks++;
        }

        if (ntasks){
            int rc = dl_many(tasks, (size_t)ntasks);
            if (rc > 0) succeeded += rc;
        }
        for (int i = 0; i < nsticker; i++)
            if (download_item(&items[stickers[i]], wroot) == 0) succeeded++;
    }
    return succeeded;
}

/* 下面几个类别要复用"选歌曲/选卡片", 先声明(定义在后面) */
static int choose_songs(sqlite3 *db, int *ids, int max);
static int choose_cards(sqlite3 *db, int *ids, int max);
static int choose_model_cards(sqlite3 *db, int *ids, int max);

static int is_decimal_id(const char *value){
    if (!value || !value[0]) return 0;
    for (const unsigned char *p = (const unsigned char*)value; *p; p++)
        if (!isdigit(*p)) return 0;
    return 1;
}

static int parse_decimal_id(const char *value, int *out){
    if (!is_decimal_id(value)) return 0;
    int parsed = 0;
    for (const unsigned char *p = (const unsigned char*)value; *p; p++){
        int digit = *p - '0';
        if (parsed > (INT_MAX - digit) / 10) return -1;
        parsed = parsed * 10 + digit;
    }
    *out = parsed;
    return 1;
}

/* 查歌名 */
static void get_song_name(sqlite3 *db, int id, char *out, int n){
    out[0] = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT name FROM music_data WHERE id=?",
                           -1, &stmt, NULL) == SQLITE_OK){
        sqlite3_bind_int(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            snprintf(out, n, "%s", (const char*)sqlite3_column_text(stmt, 0));
        sqlite3_finalize(stmt);
    }
}

static void download_named_resources(const BItem *items, int n, int id, const char *name){
    if (n == 0){ printf("没有可下载的资源\n"); return; }
    wchar_t folder[1024];
    if (make_named_download_dir(id, name, folder, _countof(folder)) != 0) return;
    int downloaded = download_resources(items, n, folder);
    printf("共下载 %d/%d 个 -> %ls\n", downloaded, n, folder);
}

static SRWLOCK default_spine_lock = SRWLOCK_INIT;
static volatile LONG default_spine_running;

int default_spine_downloads_running(void){
    return InterlockedCompareExchange(&default_spine_running, 0, 0) != 0;
}

static int load_default_spine_items(sqlite3 *rdb, BItem *items){
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(rdb,
            "SELECT name,hash FROM manifests WHERE "
            "name GLOB 'sweets_spine_common_cookidol_restaurant_[0-9]*.unity3d' OR "
            "name IN ('spine_carnival_commu_anime.unity3d','spine_carnival_commu_100213.unity3d',"
            "'sweets_spine_common_chara.unity3d') ORDER BY name",
            -1, &stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "读取常用 Spine 资源失败：%s\n", sqlite3_errmsg(rdb));
        return 0;
    }

    int count = 0;
    while (count < MAX_ITEMS && sqlite3_step(stmt) == SQLITE_ROW){
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *hash = (const char *)sqlite3_column_text(stmt, 1);
        if (!name || !hash || strlen(name) >= sizeof items[count].name ||
            strlen(hash) != 32 || strspn(hash, "0123456789abcdefABCDEF") != 32 ||
            name[strspn(name, "abcdefghijklmnopqrstuvwxyz_0123456789.")] != '\0') continue;
        snprintf(items[count].name, sizeof items[count].name, "%s", name);
        snprintf(items[count].disp, sizeof items[count].disp, "%s", name);
        snprintf(items[count].hash, sizeof items[count].hash, "%s", hash);
        count++;
    }
    sqlite3_finalize(stmt);
    return count;
}

static int spine_file_available(const wchar_t *dir, const wchar_t *file){
    wchar_t path[1300];
    if (swprintf(path, _countof(path), L"%ls\\%ls", dir, file) < 0) return 0;
    WIN32_FILE_ATTRIBUTE_DATA info;
    return GetFileAttributesExW(path, GetFileExInfoStandard, &info) &&
           !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           (info.nFileSizeHigh || info.nFileSizeLow);
}

static int spine_skeleton_available(const wchar_t *dir, const wchar_t *stem){
    static const wchar_t *const extensions[] = {L".json", L".skel", L".skel.asset", L".skel.bytes"};
    for (size_t i = 0; i < _countof(extensions); i++){
        wchar_t file[128];
        swprintf(file, _countof(file), L"%ls%ls", stem, extensions[i]);
        if (spine_file_available(dir, file)) return 1;
    }
    return 0;
}

static int default_spine_ready(const wchar_t *dir, const char *name){
    if (strcmp(name, "spine_carnival_commu_anime.unity3d") == 0)
        return spine_skeleton_available(dir, L"car_commuCharaNormal") &&
               spine_skeleton_available(dir, L"car_commuCharaSmall");
    if (strcmp(name, "sweets_spine_common_chara.unity3d") == 0)
        return spine_skeleton_available(dir, L"SPACSkeltonN") &&
               spine_skeleton_available(dir, L"SPACSkeltonS");
    if (strcmp(name, "spine_carnival_commu_100213.unity3d") == 0)
        return (spine_file_available(dir, L"SPC100213.atlas") ||
                spine_file_available(dir, L"SPC100213.atlas.asset")) &&
               spine_file_available(dir, L"SPC100213.png");
    return spine_skeleton_available(dir, L"SPKCStaff") &&
           (spine_file_available(dir, L"SPKCStaff.atlas") ||
            spine_file_available(dir, L"SPKCStaff.atlas.asset")) &&
           spine_file_available(dir, L"SPKCStaff.png");
}

static int unity_bundle_available(const wchar_t *path){
    FILE *file = _wfopen(path, L"rb");
    if (!file) return 0;
    char magic[8];
    size_t size = fread(magic, 1, sizeof magic, file);
    fclose(file);
    return size == sizeof magic &&
           (memcmp(magic, "UnityFS\0", sizeof magic) == 0 || memcmp(magic, "UnityRaw", sizeof magic) == 0);
}

static void ensure_default_spine_items(const BItem *items, const int *picked, int count){
    wchar_t root[1024], dir[1100];
    get_dl_root(root, _countof(root));
    if (swprintf(dir, _countof(dir), L"%ls\\常用Spine", root) < 0) return;

    DlTask *tasks = calloc(count, sizeof *tasks);
    if (!tasks) return;
    int queued = 0, ready = 0;
    for (int i = 0; i < count; i++){
        const BItem *item = &items[picked ? picked[i] : i];
        const size_t stem_len = strlen(item->name) - strlen(".unity3d");
        wchar_t filename[256];
        utf8_to_wide(item->name, filename, _countof(filename));
        wchar_t output[1300], old_output[1300];
        if (swprintf(output, _countof(output), L"%ls\\spine\\%.*ls", dir, (int)stem_len, filename) < 0 ||
            swprintf(old_output, _countof(old_output), L"%ls\\自定义\\spine\\%.*ls",
                     root, (int)stem_len, filename) < 0) continue;
        const wchar_t *category = strncmp(item->name, "sweets_", 7) == 0 ? L"甜点小游戏" : L"嘉年华";
        wchar_t discovered[1300];
        if (swprintf(discovered, _countof(discovered), L"%ls\\已发现Spine\\%ls\\%.*ls",
                     root, category, (int)stem_len, filename) < 0) continue;
        if (default_spine_ready(output, item->name) || default_spine_ready(old_output, item->name) ||
            default_spine_ready(discovered, item->name)){
            ready++;
            continue;
        }

        wchar_t raw[1300], old_raw[1300];
        if (swprintf(raw, _countof(raw), L"%ls\\%ls", dir, filename) < 0 ||
            swprintf(old_raw, _countof(old_raw), L"%ls\\自定义\\%ls", root, filename) < 0) continue;
        mkdirs(dir);
        if (!spine_file_available(dir, filename) && unity_bundle_available(old_raw))
            CopyFileW(old_raw, raw, TRUE);
        if (unity_bundle_available(raw)){
            wchar_t stamp[1300];
            if (swprintf(stamp, _countof(stamp), L"%ls\\.done", output) >= 0)
                DeleteFileW(stamp);
            if (unpack_downloaded_unity(raw, dir) == 0 && default_spine_ready(output, item->name)){
                ready++;
                continue;
            }
        }
        tasks[queued++] = (DlTask){item->name, item->hash, dir};
    }
    if (queued){
        printf("正在下载 %d 个常用 Spine 资源…\n", queued);
        if (dl_many(tasks, (size_t)queued) > 0){
            for (int i = 0; i < queued; i++){
                wchar_t filename[256], output[1300];
                utf8_to_wide(tasks[i].name, filename, _countof(filename));
                filename[wcslen(filename) - wcslen(L".unity3d")] = L'\0';
                if (swprintf(output, _countof(output), L"%ls\\spine\\%ls", dir, filename) >= 0 &&
                    default_spine_ready(output, tasks[i].name)) ready++;
            }
        }
    }
    if (queued || picked || ready != count)
        printf("常用 Spine 资源已准备 %d/%d 个。\n", ready, count);
    free(tasks);
}

static DWORD WINAPI default_spine_worker(LPVOID manifest){
    AcquireSRWLockExclusive(&default_spine_lock);
    sqlite3 *rdb = NULL;
    if (sqlite3_open_v2(manifest, &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK){
        BItem *items = calloc(MAX_ITEMS, sizeof *items);
        if (items){
            int count = load_default_spine_items(rdb, items);
            if (count > 0) ensure_default_spine_items(items, NULL, count);
            free(items);
        }
    }
    sqlite3_close(rdb);
    free(manifest);
    InterlockedExchange(&default_spine_running, 0);
    ReleaseSRWLockExclusive(&default_spine_lock);
    return 0;
}

void start_default_spine_downloads(void){
    static int started;
    if (started) return;
    const char *name = find_manifest();
    if (!name) return;
    wchar_t assetstudio[1200];
    find_assetstudio(assetstudio, _countof(assetstudio));
    if (!*assetstudio) return;
    char *manifest = _strdup(name);
    if (!manifest) return;
    InterlockedExchange(&default_spine_running, 1);
    HANDLE thread = CreateThread(NULL, 0, default_spine_worker, manifest, 0, NULL);
    if (!thread){
        InterlockedExchange(&default_spine_running, 0);
        free(manifest);
        return;
    }
    started = 1;
    CloseHandle(thread);
}

static int browse_default_spine(sqlite3 *db, sqlite3 *rdb){
    static BItem items[MAX_ITEMS];
    static dbdef menu[MAX_ITEMS + 1];
    static int picked[MAX_ITEMS];
    int count = load_default_spine_items(rdb, items);
    if (!count){
        puts("当前清单没有常用 Spine 资源。");
        return 0;
    }
    wchar_t assetstudio[1200];
    find_assetstudio(assetstudio, _countof(assetstudio));
    if (!*assetstudio){
        puts("请把 AssetStudio.CLI.exe 和配套文件放在程序同目录的 AssetStudio 文件夹。");
        return -1;
    }
    make_menu(menu, items, count);
    for (int i = 0; i < count; i++) menu[i].state = 1;
    if (pager_picks("常用 Spine 动作包", menu, db, rdb, 1) <= 0) return 0;
    if (default_spine_downloads_running() || !TryAcquireSRWLockExclusive(&default_spine_lock)){
        puts("常用 Spine 资源正在后台准备，可在资源库中查看。");
        return 0;
    }
    InterlockedExchange(&default_spine_running, 1);
    ensure_default_spine_items(items, picked, collect(menu, count, picked));
    InterlockedExchange(&default_spine_running, 0);
    ReleaseSRWLockExclusive(&default_spine_lock);
    return 0;
}

/* ================== 通用: 搜 manifest 资源名 ================== */

static void browse_manifest(sqlite3 *rdb, const char *title,
                            const char *extra, const wchar_t *subdir){
    char buf[256];
    printf("输入关键词(留空=全部): ");
    if (fgets(buf, sizeof buf, stdin) == NULL) return;
    buf[strcspn(buf, "\r\n")] = 0;

    char like[300];
    snprintf(like, sizeof like, "%%%s%%", buf);

    char where[512], sql[1000];
    snprintf(where, sizeof where, "name LIKE ? %s", extra ? extra : "");
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM manifests WHERE %s", where);
    sqlite3_stmt *count_stmt = NULL;
    if (sqlite3_prepare_v2(rdb, sql, -1, &count_stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(rdb));
        return;
    }
    sqlite3_bind_text(count_stmt, 1, like, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(count_stmt);
    sqlite3_int64 total = rc == SQLITE_ROW ? sqlite3_column_int64(count_stmt, 0) : -1;
    sqlite3_finalize(count_stmt);
    if (total < 0 || total > INT_MAX){
        fprintf(stderr, "搜索结果数量无效: %s\n", sqlite3_errmsg(rdb));
        return;
    }
    if (total == 0){ printf("没有匹配的资源\n"); return; }

    snprintf(sql, sizeof sql,
             "SELECT name,hash FROM manifests WHERE %s ORDER BY name LIMIT ? OFFSET ?", where);
    sqlite3_stmt *page_stmt = NULL, *download_stmt = NULL;
    if (sqlite3_prepare_v2(rdb, sql, -1, &page_stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(rdb));
        return;
    }
    /* 每次换页绑定关键词和页范围。 */
    int rows = console_rows() - 4;
    if (rows < 1) rows = 1;
    BItem *items = calloc((size_t)rows, sizeof *items);
    unsigned char *selected = calloc((size_t)total, sizeof *selected);
    if (!items || !selected){
        fprintf(stderr, "搜索结果内存分配失败\n");
        free(items);
        free(selected);
        sqlite3_finalize(page_stmt);
        return;
    }

    int sel = 0, loaded_page = -1, loaded_n = 0, chosen = 0, cancelled = 0;
    printf("\x1b[?25l");
    while (1){
        int page = sel / rows;
        if (page != loaded_page){
            sqlite3_reset(page_stmt);
            sqlite3_clear_bindings(page_stmt);
            sqlite3_bind_text(page_stmt, 1, like, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(page_stmt, 2, rows);
            sqlite3_bind_int(page_stmt, 3, page * rows);
            loaded_n = 0;
            while ((rc = sqlite3_step(page_stmt)) == SQLITE_ROW && loaded_n < rows){
                const char *name = (const char*)sqlite3_column_text(page_stmt, 0);
                const char *hash = (const char*)sqlite3_column_text(page_stmt, 1);
                snprintf(items[loaded_n].name, sizeof items[loaded_n].name, "%s", name);
                snprintf(items[loaded_n].hash, sizeof items[loaded_n].hash, "%s", hash);
                snprintf(items[loaded_n].disp, sizeof items[loaded_n].disp, "%s", name);
                wcscpy(items[loaded_n].sub, subdir);
                loaded_n++;
            }
            if (rc != SQLITE_DONE && !(rc == SQLITE_ROW && loaded_n == rows)){
                fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(rdb));
                cancelled = 1;
                break;
            }
            loaded_page = page;
        }
        printf("\x1b[2J\x1b[H%s   [第%d页/%d页] 匹配%d 已选%d ↑↓选择  Space勾选  A全选/全不选  PgUp/PgDn翻页  Enter下载  Esc取消\n\n",
               title, page + 1, ((int)total - 1) / rows + 1, (int)total, chosen);
        for (int i = 0; i < loaded_n; i++){
            int index = page * rows + i;
            printf(index == sel ? "\x1b[7m%s %s\x1b[0m\n" : "%s %s\n",
                   selected[index] ? "[X]" : "[ ]", items[i].disp);
        }
        int key = _getch();
        if (key == 0xE0 || key == 0){
            key = _getch();
            switch (key){
            case 0x48: if (sel > 0) sel--; break;
            case 0x50: if (sel < total - 1) sel++; break;
            case 0x49: sel = sel > rows ? sel - rows : 0; break;
            case 0x51: sel = sel < total - rows ? sel + rows : (int)total - 1; break;
            case 0x47: sel = 0; break;
            case 0x4F: sel = (int)total - 1; break;
            }
        } else if (key == ' '){
            selected[sel] = !selected[sel];
            chosen += selected[sel] ? 1 : -1;
            if (sel < total - 1) sel++;
        } else if (key == 'a' || key == 'A'){
            int all = chosen != total;
            memset(selected, all, (size_t)total);
            chosen = all ? (int)total : 0;
        } else if (key == '\r' || key == '\n'){
            break;
        } else if (key == 27){
            cancelled = 1;
            break;
        }
    }
    printf("\x1b[?25h\x1b[2J\x1b[H");
    sqlite3_finalize(page_stmt);
    free(items);
    if (cancelled || chosen == 0){
        if (cancelled) printf("已取消\n");
        free(selected);
        return;
    }

    snprintf(sql, sizeof sql, "SELECT name,hash FROM manifests WHERE %s ORDER BY name", where);
    if (sqlite3_prepare_v2(rdb, sql, -1, &download_stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(rdb));
        free(selected);
        return;
    }
    sqlite3_bind_text(download_stmt, 1, like, -1, SQLITE_TRANSIENT);
    wchar_t wroot[1024];
    get_dl_root(wroot, 1024);
    BItem batch[DOWNLOAD_BATCH_SIZE];
    int index = 0, selected_count = 0, batch_count = 0, downloaded = 0;
    while ((rc = sqlite3_step(download_stmt)) == SQLITE_ROW && index < total){
        if (selected[index] && selected_count < chosen){
            BItem *item = &batch[batch_count++];
            memset(item, 0, sizeof *item);
            snprintf(item->name, sizeof item->name, "%s",
                     (const char*)sqlite3_column_text(download_stmt, 0));
            snprintf(item->hash, sizeof item->hash, "%s",
                     (const char*)sqlite3_column_text(download_stmt, 1));
            wcscpy(item->sub, subdir);
            selected_count++;
            if (batch_count == DOWNLOAD_BATCH_SIZE){
                downloaded += download_resources(batch, batch_count, wroot);
                batch_count = 0;
            }
        }
        index++;
    }
    if (rc != SQLITE_DONE)
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(rdb));
    sqlite3_finalize(download_stmt);
    if (batch_count)
        downloaded += download_resources(batch, batch_count, wroot);
    free(selected);
    printf("共下载 %d/%d 个 -> %ls\n", downloaded, selected_count, wroot);
}

/* 每个类别一个小包装(签名必须和 dbdef.func 一致) */
static int browse_all(sqlite3 *db, sqlite3 *rdb){
    (void)db;
    browse_manifest(rdb, "通用资源搜索", NULL, L"自定义");
    return 0;
}
static int browse_bgm(sqlite3 *db, sqlite3 *rdb){
    (void)db;
    browse_manifest(rdb, "BGM搜索", "AND name LIKE '%bgm%'", L"BGM");
    return 0;
}
static int browse_sticker(sqlite3 *db, sqlite3 *rdb){
    (void)db;
    browse_manifest(rdb, "贴纸搜索",
                    "AND name LIKE 'spine_motion_sticker%'", L"贴纸");
    return 0;
}

/* 谱面: 按歌名或 ID 查找并下载所选歌曲的全部谱面。 */
static int browse_chart(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_songs(db, ids, _countof(ids));
    if (nids <= 0) return 0;
    for (int s = 0; s < nids; s++){
        int id = ids[s];
        char sname[128];
        get_song_name(db, id, sname, sizeof sname);
        printf("\n========== %d|%s 的谱面 ==========\n", id, sname);

        static BItem items[MAX_ITEMS];
        int n = 0;
        char res[256];
        sqlite3_stmt *lstmt = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT id FROM live_data WHERE music_data_id=? ORDER BY id",
                -1, &lstmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(lstmt, 1, id);
            while (sqlite3_step(lstmt) == SQLITE_ROW && n < MAX_ITEMS){
                int live_id = sqlite3_column_int(lstmt, 0);
                snprintf(res, sizeof res, "musicscores_m%d.bdb", live_id);
                add_res(rdb, items, &n, res, L"谱面");
            }
            sqlite3_finalize(lstmt);
        }
        download_named_resources(items, n, id, sname);
    }
    return 0;
}

/* Return 1 when the manifest contains the package, including an existing entry. */
static int add_stage_package(sqlite3 *rdb, BItem *items, int *n, int capacity,
                             const char *name){
    for (int i = 0; i < *n; i++)
        if (strcmp(items[i].name, name) == 0 && wcscmp(items[i].sub, L"舞台") == 0)
            return 1;

    char hash[64];
    if (get_hash(rdb, name, hash, sizeof hash) != 0) return 0;
    if (*n >= capacity) return 1;
    BItem *item = &items[*n];
    snprintf(item->name, sizeof item->name, "%s", name);
    snprintf(item->hash, sizeof item->hash, "%s", hash);
    wcscpy(item->sub, L"舞台");
    (*n)++;
    return 1;
}

static int add_stage_3d_packages_for_bg(sqlite3 *rdb, BItem *items, int *n,
                                        int capacity, int bg_id){
    static const char *const formats[] = {
        "3d_stage_%04d.unity3d",
        "3d_stage_%04d_hq.unity3d",
        "3d_stage_%04d_variable.unity3d",
        "3d_stage_%04d_variable_hq.unity3d",
        "3d_stage_%04d_variable_low.unity3d"
    };
    int found = 0;
    char name[256];
    for (size_t i = 0; i < _countof(formats); i++){
        snprintf(name, sizeof name, formats[i], bg_id);
        found += add_stage_package(rdb, items, n, capacity, name);
    }
    return found;
}

static void add_stage_2d_packages_for_bg(sqlite3 *rdb, BItem *items, int *n,
                                         int capacity, int bg_id){
    static const char *const formats[] = {
        "live_bg2d_bg_live_%d.unity3d",
        "anime_fl_liv_2dbg_%d.unity3d",
        "anime_fl_liv_2dbg_%d_hq.unity3d"
    };
    char name[256];
    for (size_t i = 0; i < _countof(formats); i++){
        snprintf(name, sizeof name, formats[i], bg_id);
        add_stage_package(rdb, items, n, capacity, name);
    }
}

/* Include conditional background substitutions recorded by the master DB. */
static int add_stage_packages_for_live(sqlite3 *db, sqlite3 *rdb,
                                       BItem *items, int *n,
                                       int capacity, int live_id, int live_bg){
    int stage_bg = 0;
    int found_3d = 0;
    if (stage_bg_for_live(live_id, &stage_bg))
        found_3d = add_stage_3d_packages_for_bg(rdb, items, n, capacity, stage_bg);

    if (live_bg <= 0) return found_3d;
    add_stage_2d_packages_for_bg(rdb, items, n, capacity, live_bg);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT after_bg_id FROM live_bg_replace WHERE before_bg_id=? "
            "AND (include_live_id=0 OR include_live_id=?) "
            "AND (exclude_live_id=0 OR exclude_live_id<>?) ORDER BY id",
            -1, &stmt, NULL) != SQLITE_OK)
        return found_3d;
    sqlite3_bind_int(stmt, 1, live_bg);
    sqlite3_bind_int(stmt, 2, live_id);
    sqlite3_bind_int(stmt, 3, live_id);
    while (sqlite3_step(stmt) == SQLITE_ROW){
        int replacement_bg = sqlite3_column_int(stmt, 0);
        if (replacement_bg > 0 && replacement_bg != live_bg)
            add_stage_2d_packages_for_bg(rdb, items, n, capacity, replacement_bg);
    }
    sqlite3_finalize(stmt);
    return found_3d;
}

/* 每个不同的舞台包最多入队一次，容量取自当前资源清单。 */
static int browse_stage(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_songs(db, ids, _countof(ids));
    if (nids <= 0) return 0;

    sqlite3_stmt *count_stmt = NULL;
    if (sqlite3_prepare_v2(rdb,
            "SELECT count(*) FROM manifests WHERE name GLOB '3d_stage_*.unity3d' "
            "OR name GLOB 'live_bg2d_bg_live_*.unity3d' "
            "OR name GLOB 'anime_fl_liv_2dbg_*.unity3d'",
            -1, &count_stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "查询舞台清单失败：%s\n", sqlite3_errmsg(rdb));
        return 0;
    }
    int capacity = sqlite3_step(count_stmt) == SQLITE_ROW ? sqlite3_column_int(count_stmt, 0) : 0;
    sqlite3_finalize(count_stmt);
    if (capacity <= 0){ printf("清单中没有可下载的舞台包\n"); return 0; }
    BItem *items = calloc((size_t)capacity, sizeof *items);
    if (!items){ fprintf(stderr, "无法分配舞台下载列表\n"); return 0; }
    int n = 0, missing = 0;
    for (int s = 0; s < nids; s++){
        sqlite3_stmt *lstmt = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT id, live_bg FROM live_data WHERE music_data_id=? ORDER BY id",
                -1, &lstmt, NULL) != SQLITE_OK){
            fprintf(stderr, "查询歌曲%d舞台失败: %s\n", ids[s], sqlite3_errmsg(db));
            continue;
        }
        sqlite3_bind_int(lstmt, 1, ids[s]);
        char song_name[128];
        get_song_name(db, ids[s], song_name, sizeof song_name);
        printf("歌曲 %d | %s\n", ids[s], song_name);
        while (sqlite3_step(lstmt) == SQLITE_ROW){
            int live_id = sqlite3_column_int(lstmt, 0);
            int live_bg = sqlite3_column_int(lstmt, 1);
            if (add_stage_packages_for_live(db, rdb, items, &n,
                                            capacity, live_id, live_bg) == 0){
                int stage_bg = 0;
                if (!stage_map_available()){
                    printf("歌%d | live%d：缺少 stage_live_map.csv，无法读取 Master3dLive 舞台映射\n",
                           ids[s], live_id);
                } else if (!stage_bg_for_live(live_id, &stage_bg)){
                    printf("歌%d | live%d：Master3dLive 中没有对应的 3D 舞台配置\n",
                           ids[s], live_id);
                } else {
                    printf("歌%d | live%d | 3D bg%d：资源清单中没有对应的舞台 Unity 包\n",
                           ids[s], live_id, stage_bg);
                }
                missing++;
            }
        }
        sqlite3_finalize(lstmt);
    }
    if (n == 0){
        printf(missing ? "没有可下载的舞台包；请确认 stage_live_map.csv、master.mdb 和资源清单可用\n"
                       : "所选歌曲没有舞台记录\n");
    } else {
        wchar_t wroot[1024];
        get_dl_root(wroot, _countof(wroot));
        int downloaded = download_resources(items, n, wroot);
        printf("共下载 %d/%d 个舞台包 -> %ls\\舞台\n", downloaded, n, wroot);
    }
    free(items);
    return 0;
}

/* 动作: 按所选歌曲下载动作包。 */
static int browse_action(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_songs(db, ids, _countof(ids));
    if (nids <= 0) return 0;
    for (int s = 0; s < nids; s++){
        int id = ids[s];
        char sname[128];
        get_song_name(db, id, sname, sizeof sname);
        printf("\n========== %d|%s 的动作 ==========\n", id, sname);

        static BItem items[MAX_ITEMS];
        int n = 0;
        char like[64];
        snprintf(like, sizeof like, "3d_cutt_an_chr_son%d%%", id);
        sqlite3_stmt *mstmt = NULL;
        if (sqlite3_prepare_v2(rdb,
                "SELECT name,hash FROM manifests WHERE name LIKE ? ORDER BY name",
                -1, &mstmt, NULL) == SQLITE_OK){
            sqlite3_bind_text(mstmt, 1, like, -1, SQLITE_TRANSIENT);
            while (sqlite3_step(mstmt) == SQLITE_ROW && n < MAX_ITEMS){
                snprintf(items[n].name, sizeof items[n].name, "%s",
                         (const char*)sqlite3_column_text(mstmt, 0));
                snprintf(items[n].hash, sizeof items[n].hash, "%s",
                         (const char*)sqlite3_column_text(mstmt, 1));
                snprintf(items[n].disp, sizeof items[n].disp, "%s", items[n].name);
                wcscpy(items[n].sub, L"动作");
                n++;
            }
            sqlite3_finalize(mstmt);
        }
        download_named_resources(items, n, id, sname);
    }
    return 0;
}

/* 3D 模型: 下载所选卡片的模型包。 */
static int browse_model(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_model_cards(db, ids, _countof(ids));
    if (nids <= 0) return 0;
    for (int s = 0; s < nids; s++){
        int card_id = ids[s]; /* 当前所选卡片主键，用它回查模型映射字段 */
        sqlite3_stmt *stmt = NULL; /* card_data 查询句柄 */
        if (sqlite3_prepare_v2(db,
                "SELECT id,name,chara_id,open_dress_id FROM card_data WHERE id=?",
                -1, &stmt, NULL) != SQLITE_OK)
            continue;
        sqlite3_bind_int(stmt, 1, card_id);
        if (sqlite3_step(stmt) != SQLITE_ROW){ sqlite3_finalize(stmt); continue; }
        char cname[128]; /* 创建该卡专用的本地下载目录 */
        snprintf(cname, sizeof cname, "%s",
                 (const char*)sqlite3_column_text(stmt, 1));
        int chara_id = sqlite3_column_int(stmt, 2); /* 专属头部资源名中的角色 ID */
        int dress_id = sqlite3_column_int(stmt, 3); /* 专属身体与纹理资源名中的服装 ID */
        sqlite3_finalize(stmt);
        printf("\n========== %d|%s | chara_id=%d", card_id, cname, chara_id);
        if (dress_id > 0) printf(" | dress_id=%d", dress_id);
        printf(" 的3D模型 ==========\n");

        static BItem items[MAX_ITEMS]; /* 本卡在 manifest 中存在的身体、头部和材质包 */
        int n = 0; /* 已加入的模型文件数 */
        char res[256]; /* 构造并查询每个模型 manifest 名称 */
        if (dress_id > 0){
            /* HQ 身体/头部优先，若清单没有 HQ 文件则回退到普通质量版本。 */
            snprintf(res, sizeof res, "3d_chara_body_%04d.unity3d", dress_id);
            add_res(rdb, items, &n, res, L"3D模型");
            snprintf(res, sizeof res, "3d_chara_head_%04d_%04d_hq.unity3d",
                     chara_id, dress_id);
            if (get_hash(rdb, res, items[n].hash, 64) != 0)
                snprintf(res, sizeof res, "3d_chara_head_%04d_%04d.unity3d",
                         chara_id, dress_id);
            add_res(rdb, items, &n, res, L"3D模型");
            snprintf(res, sizeof res, "3d_md_body%04d_hq.unity3d", dress_id);
            if (get_hash(rdb, res, items[n].hash, 64) != 0)
                snprintf(res, sizeof res, "3d_md_body%04d.unity3d", dress_id);
            add_res(rdb, items, &n, res, L"3D模型");
            const char *tx[3] = {"hq","multi","spec"}; /* 服装身体纹理材质包后缀 */
            for (int i = 0; i < 3; i++){
                snprintf(res, sizeof res, "3d_tx_body%04d_%s.unity3d",
                         dress_id, tx[i]);
                add_res(rdb, items, &n, res, L"3D模型");
            }
        } else {
            printf("该卡没有专属服装, 没有3D模型\n");
        }
        download_named_resources(items, n, card_id, cname);
    }
    return 0;
}

/* Spine: 下载所选卡片的 Spine 资源。 */
static int browse_spine(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_cards(db, ids, _countof(ids));
    if (nids <= 0) return 0;
    for (int s = 0; s < nids; s++){
        int card_id = ids[s];
        char cname[128] = "";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id,name FROM card_data WHERE id=?",
                               -1, &stmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(stmt, 1, card_id);
            if (sqlite3_step(stmt) == SQLITE_ROW)
                snprintf(cname, sizeof cname, "%s",
                         (const char*)sqlite3_column_text(stmt, 1));
            sqlite3_finalize(stmt);
        }
        printf("\n========== %d|%s 的Spine ==========\n", card_id, cname);

        static BItem items[MAX_ITEMS];
        int n = 0;
        char res[256];
        snprintf(res, sizeof res, "card_spine_%d.unity3d", card_id);
        add_res(rdb, items, &n, res, L"Spine");
        add_res(rdb, items, &n, "spine_sprachen_petit_chara_common.unity3d", L"Spine");
        snprintf(res, sizeof res, "card_cartoon_%d.unity3d", card_id);
        add_res(rdb, items, &n, res, L"Spine_Live");

        download_named_resources(items, n, card_id, cname);
    }
    return 0;
}

/* ================== CG影片: 搜 usm, 自动带上同 movie 的音频 ================== */

static int browse_cg(sqlite3 *db, sqlite3 *rdb){
    char buf[128];
    printf("输入CG关键词(如 anivcount / movie_0029, 留空=全部): ");
    if (fgets(buf, sizeof buf, stdin) == NULL) return 0;
    buf[strcspn(buf, "\r\n")] = 0;

    char like[300];
    snprintf(like, sizeof like, "%%%s%%", buf);

    static dbdef tmp[513];
    static char row_name[513][256];   /* 选中的 usm 原始资源名 */
    int n = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(rdb,
            "SELECT name FROM manifests WHERE name LIKE '%.usm' AND name LIKE ? "
            "ORDER BY name LIMIT 512",
            -1, &stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(rdb));
        return 0;
    }
    sqlite3_bind_text(stmt, 1, like, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW && n < 512){
        snprintf(row_name[n], sizeof row_name[n], "%s",
                 (const char*)sqlite3_column_text(stmt, 0));
        /* 显示名: movie_XXXX[_alt]; 2drich 则显示 2drich<id> | 歌名 */
        const char *p = strstr(row_name[n], "movie_");
        if (p){
            snprintf(tmp[n].name, sizeof tmp[n].name, "%s", p);
        } else if (strncmp(row_name[n], "m/live/high/2drich", 18) == 0){
            const char *d = row_name[n] + 18;
            char sid[16] = "";
            int k = 0;
            while (d[k] && isdigit((unsigned char)d[k]) && k < 14){
                sid[k] = d[k];
                k++;
            }
            sid[k] = 0;
            char sname[128] = "";
            if (sid[0]){
                sqlite3_stmt *sstmt = NULL;
                if (sqlite3_prepare_v2(db,
                        "SELECT name FROM music_data WHERE id=?",
                        -1, &sstmt, NULL) == SQLITE_OK){
                    sqlite3_bind_int(sstmt, 1, atoi(sid));
                    if (sqlite3_step(sstmt) == SQLITE_ROW)
                        snprintf(sname, sizeof sname, "%s",
                                 (const char*)sqlite3_column_text(sstmt, 0));
                    sqlite3_finalize(sstmt);
                }
            }
            if (sname[0])
                snprintf(tmp[n].name, sizeof tmp[n].name,
                         "2drich%s | %s", sid, sname);
            else
                snprintf(tmp[n].name, sizeof tmp[n].name, "2drich%s", sid);
        } 
        /* 针对为数不多真正的2D动画显示对应歌曲 */
        else if(strncmp(row_name[n], "m/live/high/movie", 17) == 0){
            const char *d = row_name[n] + 17;
            char sid[16] = "";
            int k = 0;
            while (d[k] && isdigit((unsigned char)d[k]) && k < 14){
                sid[k] = d[k];
                k++;
            }
            sid[k] = 0;
            char sname[128] = "";
            if (sid[0]){
                sqlite3_stmt *sstmt = NULL;
                if (sqlite3_prepare_v2(db,
                        "SELECT name FROM music_data WHERE id=?",
                        -1, &sstmt, NULL) == SQLITE_OK){
                    sqlite3_bind_int(sstmt, 1, atoi(sid));
                    if (sqlite3_step(sstmt) == SQLITE_ROW)
                        snprintf(sname, sizeof sname, "%s",
                                 (const char*)sqlite3_column_text(sstmt, 0));
                    sqlite3_finalize(sstmt);
                }
            }
            if (sname[0])
                snprintf(tmp[n].name, sizeof tmp[n].name,
                         "2dmovie%s | %s", sid, sname);
            else
                snprintf(tmp[n].name, sizeof tmp[n].name, "2dmovie%s", sid);
        }
        
        else {
            snprintf(tmp[n].name, sizeof tmp[n].name, "%s", row_name[n]);
        }
        tmp[n].func = NULL;
        tmp[n].state = 0;
        n++;
    }
    sqlite3_finalize(stmt);
    if (n == 0){ printf("没有匹配的CG\n"); return 0; }

    static int picked_idx[512];
    int np = 0;
    if (n == 1){
        picked_idx[np++] = 0;
    } else {
        snprintf(tmp[n].name, sizeof tmp[n].name, "END");
        tmp[n].func = NULL;
        tmp[n].state = 0;
        int r = pager_picks("CG影片(空格勾选, Enter确认)", tmp, NULL, rdb, 1);
        if (r <= 0){ if (r == -1) printf("已取消\n"); return 0; }
        for (int i = 0; i < n; i++)
            if (tmp[i].state) picked_idx[np++] = i;
    }

    for (int s = 0; s < np; s++){
        int idx = picked_idx[s];
        const char *usm_name = row_name[idx];
        int is2dmovie = 0;
        /* 提取 movie_XXXX */
        char movie[64] = "";
        if(strstr(usm_name, "movie_")){
            const char *pm = strstr(usm_name,"movie_"); 
            if (pm){
                const char *d = pm + 6;
                int k = 0;
                while (d[k] && isdigit((unsigned char)d[k]) && k < 60){
                    movie[k] = d[k];
                    k++;
                }
                movie[k] = 0;
            }
            is2dmovie = 1;
        }else if(strstr(usm_name,"movie")){
            const char *pm = strstr(usm_name,"movie"); 
            if (pm){
                const char *d = pm + 5;
                int k = 0;
                while (d[k] && isdigit((unsigned char)d[k]) && k < 60){
                    movie[k] = d[k];
                    k++;
                }
                movie[k] = 0;
            }
            is2dmovie = 1;
        }
        printf("\n========== %s ==========\n", usm_name);

        /* 自动组合: 选中的 usm + 精确配对的音频, 不再弹第二个选择菜单 */
        static BItem items[16];
        int n2 = 0;
        char hash[64];
        if (get_hash(rdb, usm_name, hash, 64) == 0){
            snprintf(items[n2].name, sizeof items[n2].name, "%s", usm_name);
            snprintf(items[n2].hash, sizeof items[n2].hash, "%s", hash);
            snprintf(items[n2].disp, sizeof items[n2].disp, "%s", usm_name);
            wcscpy(items[n2].sub, L"影片");
            n2++;
        }
        /* 配对音频: m/AnivCount/<dir>/movie_<id>.usm
         *        -> m/bgm_anivcount_<dir>_movie_<id>.acb (同一个 dir+id) */
        char dirnum[16] = "";
        {
            const char *a = strstr(usm_name, "AnivCount/");
            if (a){
                const char *d = a + 10;
                int k = 0;
                while (d[k] && isdigit((unsigned char)d[k]) && k < 14){
                    dirnum[k] = d[k];
                    k++;
                }
                dirnum[k] = 0;
            }
        }
        if (dirnum[0] && movie[0]){
            char cand[512];
            snprintf(cand, sizeof cand, "m/bgm_anivcount_%s_movie_%s.acb",
                     dirnum, movie);
            if (get_hash(rdb, cand, hash, 64) == 0 && n2 < 16){
                snprintf(items[n2].name, sizeof items[n2].name, "%s", cand);
                snprintf(items[n2].hash, sizeof items[n2].hash, "%s", hash);
                snprintf(items[n2].disp, sizeof items[n2].disp, "%s", cand);
                wcscpy(items[n2].sub, L"音频");
                n2++;
            }
        } else if (strncmp(usm_name, "m/live/high/2drich", 18) == 0){
            /* 2D rich MV: 2drich<歌id>.usm -> l/song_<歌id>.acb */
            const char *d = usm_name + 18;
            char sid[16] = "";
            int k = 0;
            while (d[k] && isdigit((unsigned char)d[k]) && k < 14){
                sid[k] = d[k];
                k++;
            }
            sid[k] = 0;
            if (sid[0]){
                char cand[512];
                snprintf(cand, sizeof cand, "l/song_%s.acb", sid);
                if (get_hash(rdb, cand, hash, 64) == 0 && n2 < 16){
                    snprintf(items[n2].name, sizeof items[n2].name, "%s", cand);
                    snprintf(items[n2].hash, sizeof items[n2].hash, "%s", hash);
                    snprintf(items[n2].disp, sizeof items[n2].disp, "%s", cand);
                    wcscpy(items[n2].sub, L"音频");
                    n2++;
                }
            }
        }
        else if (strncmp(usm_name, "m/live/high/movie", 17) == 0) {
            /* m/live/high/movie5044.usm 这种没有下划线的情况 */
            const char *d = usm_name + 17;   /* 跳过 "m/live/high/movie" */
            char sid[16] = "";
            int k = 0;
            while (d[k] && isdigit((unsigned char)d[k]) && k < 14) {
                sid[k] = d[k];
                k++;
            }
            sid[k] = 0;
            if (sid[0]) {
                char cand[512];
                snprintf(cand, sizeof cand, "l/song_%s.acb", sid);
                if (get_hash(rdb, cand, hash, 64) == 0 && n2 < 16) {
                    snprintf(items[n2].name, sizeof items[n2].name, "%s", cand);
                    snprintf(items[n2].hash, sizeof items[n2].hash, "%s", hash);
                    snprintf(items[n2].disp, sizeof items[n2].disp, "%s", cand);
                    wcscpy(items[n2].sub, L"音频");
                    n2++;
                }
            }
        } 
        else if (movie[0]){
            /* 兜底: 同 movie id 的所有 acb */
            char mlike[128];
            if(!is2dmovie)
                snprintf(mlike, sizeof mlike, "%%movie_%s%%.acb", movie);
            else
                snprintf(mlike,sizeof mlike,"%%song_%s%%.acb",movie);
            sqlite3_stmt *mstmt = NULL;
            if (sqlite3_prepare_v2(rdb,
                    "SELECT name,hash FROM manifests WHERE name LIKE ? ORDER BY name",
                    -1, &mstmt, NULL) == SQLITE_OK){
                sqlite3_bind_text(mstmt, 1, mlike, -1, SQLITE_TRANSIENT);
                while (sqlite3_step(mstmt) == SQLITE_ROW && n2 < 16){
                    const char *nm = (const char*)sqlite3_column_text(mstmt, 0);
                    snprintf(items[n2].name, sizeof items[n2].name, "%s", nm);
                    snprintf(items[n2].hash, sizeof items[n2].hash, "%s",
                             (const char*)sqlite3_column_text(mstmt, 1));
                    snprintf(items[n2].disp, sizeof items[n2].disp, "%s", nm);
                    wcscpy(items[n2].sub, L"音频");
                    n2++;
                }
                sqlite3_finalize(mstmt);
            }
        }
        if (n2 == 0){ printf("没有相关文件\n"); continue; }

        /* 目录: CGSS_DOWN\CG\movie_XXXX 或 CG\2drichXXXX */
        char folder[512];
        if (movie[0]){
            snprintf(folder, sizeof folder, "CG\\movie_%s", movie);
        } else {
            char b2[256];
            snprintf(b2, sizeof b2, "%s", base_name(usm_name));
            char *dot = strrchr(b2, '.');
            if (dot) *dot = 0;
            snprintf(folder, sizeof folder, "CG\\%s", b2);
        }
        wchar_t wroot[1024], wfolder[1024], wfoldername[512];
        get_dl_root(wroot, 1024);
        utf8_to_wide(folder, wfoldername, 512);
        swprintf(wfolder, 1024, L"%ls\\%ls", wroot, wfoldername);
        mkdirs(wfolder);

        /* 自动下载全部(影片 + 配对音频), 不弹选择菜单 */
        printf("自动下载 %d 个文件(影片+配对音频)...\n", n2);
        int downloaded = download_resources(items, n2, wfolder);
        printf("成功下载 %d/%d 个文件\n", downloaded, n2);

    }
    return 0;
}

/* ================== 第一级选择: 通用"查对象" ================== */

/* 把查询结果(id,name)列出多选, 选中的 id 写入 out, 返回个数
 * 只有一条结果时自动选中, 不用按空格 */
static int pick_rows(sqlite3_stmt *stmt, int *out, int max){
    static int row_ids[MAX_SEARCH_ROWS]; /* 暂存查询每行第 0 列的对象 ID，与菜单行号一一对应 */
    static dbdef tmp[MAX_SEARCH_ROWS + 1]; /* 末尾一格放 pager 要求的 END */
    int n = 0; /* SQL 实际读入候选记录条数 */
    while (n < MAX_SEARCH_ROWS && sqlite3_step(stmt) == SQLITE_ROW){
        row_ids[n] = sqlite3_column_int(stmt, 0);
        snprintf(tmp[n].name, sizeof tmp[n].name, "%d | %s", row_ids[n],
                 (const char*)sqlite3_column_text(stmt, 1));
        tmp[n].func = NULL;
        tmp[n].state = 0;
        n++;
    }
    sqlite3_finalize(stmt);
    if (n == 0){ printf("没有匹配的记录\n"); return 0; }
    if (n == 1){ out[0] = row_ids[0]; return 1; }

    snprintf(tmp[n].name, sizeof tmp[n].name, "END");
    tmp[n].func = NULL;
    tmp[n].state = 0;
    int rc = pager_picks("搜索结果(空格勾选, Enter确认)", tmp, NULL, NULL, 1); /* rc 为勾选数，Esc 时为 -1 */
    if (rc <= 0) return 0;
    int c = 0; /* 已复制到 out[] 的 ID 数量，最多 max 个 */
    for (int i = 0; i < n && c < max; i++)
        if (tmp[i].state) out[c++] = row_ids[i];
    return c;
}

/* ================== 第一级选择: 增加服装,角色显示的"查对象" ================== */

/* 把查询结果(id,name)列出多选, 选中的 id 写入 out, 返回个数
 * 只有一条结果时自动选中, 不用按空格 */
static int pick_rows_id(sqlite3_stmt* stmt, int* out, int max) {
    static int row_ids[MAX_SEARCH_ROWS];
    static dbdef tmp[MAX_SEARCH_ROWS + 1];
    int n = 0; /* SQL 实际读入候选记录条数 */
    while (n < MAX_SEARCH_ROWS && sqlite3_step(stmt) == SQLITE_ROW) {
        row_ids[n] = sqlite3_column_int(stmt, 0);
        if (sqlite3_column_int(stmt, 3) > 0) {
            snprintf(tmp[n].name, sizeof tmp[n].name, "%d | chara_id=%d | dress_id=%d | %s", row_ids[n],sqlite3_column_int(stmt,2),sqlite3_column_int(stmt,3),
                (const char*)sqlite3_column_text(stmt, 1));
        }
        else {
            snprintf(tmp[n].name, sizeof tmp[n].name, "%d | chara_id=%d | %s", row_ids[n], sqlite3_column_int(stmt, 2),
            (const char*)sqlite3_column_text(stmt, 1));
        }
        tmp[n].func = NULL;
        tmp[n].state = 0;
        n++;
    }
    sqlite3_finalize(stmt);
    if (n == 0) { printf("没有匹配的记录\n"); return 0; }
    if (n == 1) { out[0] = row_ids[0]; return 1; }

    snprintf(tmp[n].name, sizeof tmp[n].name, "END");
    tmp[n].func = NULL;
    tmp[n].state = 0;
    int rc = pager_picks("搜索结果(空格勾选, Enter确认)", tmp, NULL, NULL, 1); /* rc 为勾选数，Esc 时为 -1 */
    if (rc <= 0) return 0;
    int c = 0; /* 已复制到 out[] 的 ID 数量，最多 max 个 */
    for (int i = 0; i < n && c < max; i++)
        if (tmp[i].state) out[c++] = row_ids[i];
    return c;
}


/* 选歌曲: 输入歌名(模糊)或歌曲id */
static int choose_songs(sqlite3 *db, int *ids, int max){
    char buf[128];
    printf("输入歌曲名(模糊)或歌曲id: ");
    if (fgets(buf, sizeof buf, stdin) == NULL) return 0;
    buf[strcspn(buf, "\r\n")] = 0;
    if (!buf[0]) return 0;

    sqlite3_stmt *stmt = NULL;
    int mid = 0;
    int numeric = parse_decimal_id(buf, &mid);
    if (numeric != 0){
        if (numeric < 0){
            printf("歌曲ID超出有效范围\n");
            return 0;
        }
        if (sqlite3_prepare_v2(db, "SELECT id,name FROM music_data WHERE id=?",
                               -1, &stmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(stmt, 1, mid);
            return pick_rows(stmt, ids, max);
        }
        return 0;
    }
    char like[256];
    snprintf(like, sizeof like, "%%%s%%", buf);
    if (sqlite3_prepare_v2(db,
            "SELECT id,name FROM music_data WHERE name LIKE ? ORDER BY id",
            -1, &stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(db));
        return 0;
    }
    sqlite3_bind_text(stmt, 1, like, -1, SQLITE_TRANSIENT);
    return pick_rows(stmt, ids, max);
}

/* 卡片和 Spine/语音共用的选择器：输入卡名/角色名模糊词、卡 ID 或角色 ID。
 * 返回值是选中卡片数，ids[] 中存的是 card_data.id，不是 chara_id。 */
static int choose_cards(sqlite3 *db, int *ids, int max){
    char buf[128]; /* 搜索文本；数字走 ID 分支，其它内容走名称 LIKE 分支 */
    printf("输入卡名/角色名(模糊)或id: ");
    if (fgets(buf, sizeof buf, stdin) == NULL) return 0;
    buf[strcspn(buf, "\r\n")] = 0;
    if (!buf[0]) return 0;

    sqlite3_stmt *stmt = NULL; /* 参数化查询；传给 pick_rows 后由该函数 finalize */
    if (isdigit((unsigned char)buf[0])){
        int nid = atoi(buf); /* 通用卡片选择器按首字符判断数字，再转换成 int */
        /* 先按卡id查, 查不到再按角色id查 */
        if (sqlite3_prepare_v2(db, "SELECT id, name, chara_id, open_dress_id FROM card_data WHERE id=?",
                               -1, &stmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(stmt, 1, nid);
            int r = pick_rows_id(stmt, ids, max);
            if (r > 0) return r;
        }
        if (sqlite3_prepare_v2(db,
                "SELECT id, name, chara_id, open_dress_id FROM card_data WHERE chara_id = ? ORDER BY id",
                -1, &stmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(stmt, 1, nid);
            return pick_rows_id(stmt, ids, max);
        }
        return 0;
    }
    /* 卡名 或 角色名 模糊匹配 */
    char like[256];
    snprintf(like, sizeof like, "%%%s%%", buf);
    if (sqlite3_prepare_v2(db,
            "SELECT id, name, chara_id, open_dress_id FROM card_data c WHERE c.name LIKE ? "
            "OR c.chara_id IN (SELECT chara_id FROM chara_data WHERE name LIKE ?) "
            "ORDER BY c.id",
            -1, &stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(db));
        return 0;
    }
    sqlite3_bind_text(stmt, 1, like, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, like, -1, SQLITE_TRANSIENT);
    return pick_rows_id(stmt, ids, max);
}

/* 3D 模型候选显示器：SQL 列 0/1/2/3 分别为 card_id/name/chara_id/dress_id。
 * 用户最终选中后仍只回传 card_id；模型包名要由 card_data 的角色/服装 ID 推导。 */
static int pick_model_rows(sqlite3_stmt *stmt, int *out, int max){
    static int row_ids[MAX_SEARCH_ROWS];
    static dbdef tmp[MAX_SEARCH_ROWS + 1];
    int n = 0;
    while (n < MAX_SEARCH_ROWS && sqlite3_step(stmt) == SQLITE_ROW){
        int card_id = sqlite3_column_int(stmt, 0); /* 后续传给 browse_model 的卡片主键 */
        int chara_id = sqlite3_column_int(stmt, 2); /* 用于解释和构造专属头部资源名 */
        int dress_id = sqlite3_column_int(stmt, 3); /* open_dress_id；大于 0 才有专属 3D 包组 */
        const char *name = (const char*)sqlite3_column_text(stmt, 1); /* 卡名，仅供候选行显示 */
        row_ids[n] = card_id;
        if (dress_id > 0)
            snprintf(tmp[n].name, sizeof tmp[n].name,
                     "%d | chara_id=%d | dress_id=%d | %s",
                     card_id, chara_id, dress_id, name ? name : "");
        else
            snprintf(tmp[n].name, sizeof tmp[n].name,
                     "%d | chara_id=%d | %s", card_id, chara_id,
                     name ? name : "");
        tmp[n].func = NULL;
        tmp[n].state = 0;
        n++;
    }
    sqlite3_finalize(stmt);
    if (n == 0){ printf("没有匹配的记录\n"); return 0; }
    if (n == 1){ out[0] = row_ids[0]; return 1; }

    snprintf(tmp[n].name, sizeof tmp[n].name, "END");
    tmp[n].func = NULL;
    tmp[n].state = 0;
    int rc = pager_picks("3D模型搜索结果(空格勾选, Enter确认)",
                         tmp, NULL, NULL, 1);
    if (rc <= 0) return 0;
    int c = 0; /* 按勾选状态复制 card_id 到 out[]，最多写入 max 项 */
    for (int i = 0; i < n && c < max; i++)
        if (tmp[i].state) out[c++] = row_ids[i];
    return c;
}

static int read_model_search_term(char *buf, size_t cap){
    if (!buf || cap < 2) return 0;

    HANDLE input = GetStdHandle(STD_INPUT_HANDLE); /* Windows 标准输入句柄 */
    DWORD mode = 0; /* GetConsoleMode 成功说明输入来自真实控制台，可调用 ReadConsoleW */
    if (input != INVALID_HANDLE_VALUE && GetConsoleMode(input, &mode)){
        wchar_t wide[256]; /* 直接以 UTF-16 读取日文/中文卡名和角色名 */
        DWORD count = 0; /* ReadConsoleW 读到的 UTF-16 字符数 */
        if (!ReadConsoleW(input, wide, (DWORD)(sizeof wide / sizeof wide[0] - 1),
                          &count, NULL))
            return 0;
        while (count > 0 && (wide[count - 1] == L'\r' || wide[count - 1] == L'\n'))
            count--;
        int bytes = count == 0 ? 0 : WideCharToMultiByte( /* 查询数据库前将 UTF-16 转成 SQLite 所用 UTF-8 */
            CP_UTF8, 0, wide, (int)count, buf, (int)cap - 1, NULL, NULL);
        if (count > 0 && bytes <= 0) return 0;
        buf[bytes] = 0;
        return 1;
    }

    if (!fgets(buf, (int)cap, stdin)) return 0;
    buf[strcspn(buf, "\r\n")] = 0;
    return 1;
}

/* 3D 模型菜单的卡片选择器。匹配规则与 choose_cards 相同，但查询额外读取
 * chara_id/open_dress_id 用于列表显示；数字严格解析，优先按卡 ID、再按角色 ID 查。 */
static int choose_model_cards(sqlite3 *db, int *ids, int max){
    char buf[128]; /* read_model_search_term 返回的 UTF-8 搜索词 */
    printf("输入卡名/角色名(模糊)或id: ");
    if (!read_model_search_term(buf, sizeof buf)) return 0;
    if (!buf[0]) return 0;

    sqlite3_stmt *stmt = NULL; /* 当前执行的 card_data 参数化查询 */
    int nid = 0; /* 数字输入解析结果；依次作为 card_id 和 chara_id 使用 */
    int numeric = parse_decimal_id(buf, &nid); /* 1=合法数字，0=名称，-1=整数超出范围 */
    if (numeric != 0){
        if (numeric < 0){
            printf("卡片/角色ID超出有效范围\n");
            return 0;
        }
        if (sqlite3_prepare_v2(db,
                "SELECT id,name,chara_id,open_dress_id FROM card_data WHERE id=?",
                -1, &stmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(stmt, 1, nid);
            int r = pick_model_rows(stmt, ids, max); /* 卡 ID 命中时只展示该卡 */
            if (r > 0) return r;
        }
        if (sqlite3_prepare_v2(db,
                "SELECT id,name,chara_id,open_dress_id FROM card_data "
                "WHERE chara_id=? ORDER BY id",
                -1, &stmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(stmt, 1, nid);
            return pick_model_rows(stmt, ids, max);
        }
        return 0;
    }

    char like[256];
    snprintf(like, sizeof like, "%%%s%%", buf);
    if (sqlite3_prepare_v2(db,
            "SELECT c.id,c.name,c.chara_id,c.open_dress_id FROM card_data c "
            "WHERE c.name LIKE ? "
            "OR c.chara_id IN (SELECT chara_id FROM chara_data WHERE name LIKE ?) "
            "ORDER BY c.id",
            -1, &stmt, NULL) != SQLITE_OK){
        fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(db));
        return 0;
    }
    sqlite3_bind_text(stmt, 1, like, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, like, -1, SQLITE_TRANSIENT);
    return pick_model_rows(stmt, ids, max);
}

/* ================== 歌曲 ================== */

static int browse_song(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_songs(db, ids, _countof(ids));
    if (nids <= 0) return 0;

    for (int s = 0; s < nids; s++){
        int id = ids[s];
        char sname[128] = "";
        sqlite3_stmt *nstmt = NULL;
        if (sqlite3_prepare_v2(db, "SELECT name FROM music_data WHERE id=?",
                               -1, &nstmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(nstmt, 1, id);
            if (sqlite3_step(nstmt) == SQLITE_ROW)
                snprintf(sname, sizeof sname, "%s",
                         (const char*)sqlite3_column_text(nstmt, 0));
            sqlite3_finalize(nstmt);
        }
        printf("\n========== %d|%s ==========\n", id, sname);

        static BItem items[MAX_ITEMS];
        int n = 0;
        char res[256];

        /* 音频 */
        snprintf(res, sizeof res, "l/song_%d.acb", id);
        add_res(rdb, items, &n, res, L"acb文件");
        /* 封面 */
        sqlite3_stmt *jstmt = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT jacket_id FROM live_data WHERE music_data_id=? AND jacket_id > 0 LIMIT 1",
                -1, &jstmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(jstmt, 1, id);
            if (sqlite3_step(jstmt) == SQLITE_ROW){
                snprintf(res, sizeof res, "jacket_%d.unity3d",
                         sqlite3_column_int(jstmt, 0));
                add_res(rdb, items, &n, res, L"封面");
            }
            sqlite3_finalize(jstmt);
        }
        /* 谱面 + 舞台 */
        sqlite3_stmt *lstmt = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT id, live_bg FROM live_data WHERE music_data_id=? ORDER BY id",
                -1, &lstmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(lstmt, 1, id);
            while (sqlite3_step(lstmt) == SQLITE_ROW && n < MAX_ITEMS){
                int live_id = sqlite3_column_int(lstmt, 0);
                int live_bg = sqlite3_column_int(lstmt, 1);
                snprintf(res, sizeof res, "musicscores_m%d.bdb", live_id);
                add_res(rdb, items, &n, res, L"谱面");
                add_stage_packages_for_live(db, rdb, items, &n,
                                            MAX_ITEMS, live_id, live_bg);
            }
            sqlite3_finalize(lstmt);
        }
        /* 动作 */
        char like[64];
        snprintf(like, sizeof like, "3d_cutt_an_chr_son%d%%", id);
        sqlite3_stmt *mstmt = NULL;
        if (sqlite3_prepare_v2(rdb,
                "SELECT name,hash FROM manifests WHERE name LIKE ? ORDER BY name",
                -1, &mstmt, NULL) == SQLITE_OK){
            sqlite3_bind_text(mstmt, 1, like, -1, SQLITE_TRANSIENT);
            while (sqlite3_step(mstmt) == SQLITE_ROW && n < MAX_ITEMS){
                snprintf(items[n].name, sizeof items[n].name, "%s",
                         (const char*)sqlite3_column_text(mstmt, 0));
                snprintf(items[n].hash, sizeof items[n].hash, "%s",
                         (const char*)sqlite3_column_text(mstmt, 1));
                snprintf(items[n].disp, sizeof items[n].disp, "%s", items[n].name);
                wcscpy(items[n].sub, L"动作");
                n++;
            }
            sqlite3_finalize(mstmt);
        }

        download_named_resources(items, n, id, sname);
    }
    return 0;
}

/* ================== 卡片 ================== */

static int browse_card(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_cards(db, ids, _countof(ids));
    if (nids <= 0) return 0;

    for (int s = 0; s < nids; s++){
        int card_id = ids[s]; /* 当前卡的数据库主键，也是 card_* 资源名里的 ID */
        sqlite3_stmt *stmt = NULL; /* 按 card_id 回查卡名、角色 ID 和服装 ID */
        if (sqlite3_prepare_v2(db,
                "SELECT id,name,chara_id,open_dress_id FROM card_data WHERE id=?",
                -1, &stmt, NULL) != SQLITE_OK){
            fprintf(stderr, "SQL错误: %s\n", sqlite3_errmsg(db));
            continue;
        }
        sqlite3_bind_int(stmt, 1, card_id);
        if (sqlite3_step(stmt) != SQLITE_ROW){
            sqlite3_finalize(stmt);
            continue;
        }
        char cname[128]; /* 卡名用于结果说明及下载目录名 */
        snprintf(cname, sizeof cname, "%s",
                 (const char*)sqlite3_column_text(stmt, 1));
        int chara_id = sqlite3_column_int(stmt, 2); /* 头部模型包名所需的角色 ID */
        int dress_id = sqlite3_column_int(stmt, 3); /* open_dress_id；大于 0 才追加专属 3D 文件 */
        sqlite3_finalize(stmt);
        printf("\n========== %d|%s chara_id=%d", card_id, cname,chara_id);
        if (dress_id > 0)
            printf(" | dress_id=%d", dress_id);
        printf(" ==========\n");
        static BItem items[MAX_ITEMS]; /* 当前卡所有在资源清单中找到的下载候选 */
        int n = 0; /* 有效资源条目数；add_res 成功加入时递增 */
        char res[256]; /* 暂存即将查询 manifest 的精确资源名 */
        const char *sizes[6] = {"circle","sm","s","m","l","xl"}; /* 同一卡面资源的尺寸/用途变体 */
        /* 卡面、背景、Live2D、3D 写真、语音与 Spine 均按精确资源名查清单；缺失项由 add_res 跳过。 */
        for (int i = 0; i < 6; i++){
            snprintf(res, sizeof res, "card_%d_%s.unity3d", card_id, sizes[i]);
            add_res(rdb, items, &n, res, L"卡面");
        }
        snprintf(res, sizeof res, "card_bg_%d.unity3d", card_id);
        add_res(rdb, items, &n, res, L"背景");
        snprintf(res, sizeof res, "card_bg_%d_01.unity3d", card_id);
        add_res(rdb, items, &n, res, L"背景");
        snprintf(res, sizeof res, "card_bg_%d_s.unity3d", card_id);
        add_res(rdb, items, &n, res, L"背景");
        snprintf(res, sizeof res, "card_cartoon_%d.unity3d", card_id);
        add_res(rdb, items, &n, res, L"Live2D");
        snprintf(res, sizeof res, "idol_3d_%d_l.unity3d", card_id);
        add_res(rdb, items, &n, res, L"3d照片");
        snprintf(res, sizeof res, "idol_3d_%d_s.unity3d", card_id);
        add_res(rdb, items, &n, res, L"3d照片");
        snprintf(res, sizeof res, "v/card_%d.acb", card_id);
        add_res(rdb, items, &n, res, L"语音");
        snprintf(res, sizeof res, "card_spine_%d.unity3d", card_id);
        add_res(rdb, items, &n, res, L"Spine");
        add_res(rdb, items, &n, "spine_sprachen_petit_chara_common.unity3d", L"Spine");
        if (dress_id > 0 && n < MAX_ITEMS){
            /* 卡片专属模型组：服装 ID 决定身体/纹理，角色 ID + 服装 ID 决定头部。 */
            snprintf(res, sizeof res, "3d_chara_body_%04d.unity3d", dress_id);
            add_res(rdb, items, &n, res, L"3D模型");
            snprintf(res, sizeof res, "3d_chara_head_%04d_%04d_hq.unity3d",
                     chara_id, dress_id);
            if (get_hash(rdb, res, items[n].hash, 64) != 0)
                snprintf(res, sizeof res, "3d_chara_head_%04d_%04d.unity3d",
                         chara_id, dress_id);
            add_res(rdb, items, &n, res, L"3D模型");
            snprintf(res, sizeof res, "3d_md_body%04d_hq.unity3d", dress_id);
            if (get_hash(rdb, res, items[n].hash, 64) != 0)
                snprintf(res, sizeof res, "3d_md_body%04d.unity3d", dress_id);
            add_res(rdb, items, &n, res, L"3D模型");
            const char *tx[3] = {"hq","multi","spec"}; /* 身体材质纹理包的三个资源变体 */
            for (int i = 0; i < 3; i++){
                snprintf(res, sizeof res, "3d_tx_body%04d_%s.unity3d", dress_id, tx[i]);
                add_res(rdb, items, &n, res, L"3D模型");
            }
        }

        download_named_resources(items, n, card_id, cname);
    }
    return 0;
}

/* ================== 语音 ================== */

static int browse_voice(sqlite3 *db, sqlite3 *rdb){
    int ids[MAX_SEARCH_ROWS];
    int nids = choose_cards(db, ids, _countof(ids));
    if (nids <= 0) return 0;

    for (int s = 0; s < nids; s++){
        int card_id = ids[s];
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id,name FROM card_data WHERE id=?",
                               -1, &stmt, NULL) == SQLITE_OK){
            sqlite3_bind_int(stmt, 1, card_id);
            if (sqlite3_step(stmt) != SQLITE_ROW){
                sqlite3_finalize(stmt);
                continue;
            }
            char cname[128];
            snprintf(cname, sizeof cname, "%s",
                     (const char*)sqlite3_column_text(stmt, 1));
            sqlite3_finalize(stmt);

            static BItem items[8];
            int n = 0;
            char res[256];
            snprintf(res, sizeof res, "v/card_%d.acb", card_id);
            add_res(rdb, items, &n, res, L"语音");
            if (n == 0) continue;

            wchar_t wfolder[1024];
            if (make_named_download_dir(card_id, cname, wfolder, _countof(wfolder)) != 0) continue;
            download_item(&items[0], wfolder);
            printf("语音已下载 -> %ls\n", wfolder);
        }
    }
    return 0;
}

/* ================== 模块入口 ================== */

static int process_local_downloads(sqlite3 *db, sqlite3 *rdb){
    (void)db;
    (void)rdb;
    wchar_t root[1100];
    get_dl_root(root, _countof(root));
    int result = process_download_directory(root);
    system("pause");
    return result;
}

int browse_main(void){
    sqlite3 *db = NULL, *rdb = NULL; /* db=master.mdb 主数据；rdb=manifest_*.db 资源清单 */
    const char *mp = find_manifest(); /* 当前本地选中的资源清单数据库路径 */
    if (GetFileAttributesA(DB_PATH) == INVALID_FILE_ATTRIBUTES){
        fprintf(stderr, "缺少 master.mdb，请把它放到程序同目录\n");
        return -1;
    }
    if (!mp){
        fprintf(stderr, "缺少 manifest_*.db（资源清单库）；联网同步失败且本地没有可用清单\n");
        return -1;
    }
    if (sqlite3_open(DB_PATH, &db) != SQLITE_OK){
        fprintf(stderr, "打开 master.mdb 失败（%s）\n", sqlite3_errmsg(db));
        return -1;
    }
    if (sqlite3_open(mp, &rdb) != SQLITE_OK){
        fprintf(stderr, "打开 %s 失败（%s）\n", mp, sqlite3_errmsg(rdb));
        sqlite3_close(db);
        return -1;
    }

    dbdef menu[] = { /* 一级菜单项的 func 分别指向各类别处理函数 */
        {"1.自由搜索(按资源名)", browse_all, 0},
        {"2.BGM", browse_bgm, 0},
        {"3.歌曲(名/id)", browse_song, 0},
        {"4.卡片(名/角色名/id)", browse_card, 0},
        {"5.角色语音(名/id)", browse_voice, 0},
        {"6.谱面(歌名/id)", browse_chart, 0},
        {"7.舞台(歌名/id)", browse_stage, 0},
        {"8.动作(歌名/id)", browse_action, 0},
        {"9.3D模型(卡名/角色名/id)", browse_model, 0},
        {"10.Spine小人(卡名/角色名/id)", browse_spine, 0},
        {"11.贴纸", browse_sticker, 0},
        {"12.CG影片(关键词)", browse_cg, 0},
        {"13.常用 Spine 动作包", browse_default_spine, 0},
        {"14.补处理已下载资源", process_local_downloads, 0},
        {"15.返回", NULL, 0},
        {"END", NULL, 0}
    };
    while (1){
        int rc = pager_picks("资源查找与下载", menu, db, rdb, 0); /* 单选：paper.c 直接调用选中项 func(db,rdb) */
        if (rc == -1)
            continue;
        if (rc == 14)
            break;
    }
    sqlite3_close(rdb);
    sqlite3_close(db);
    return 0;
}
