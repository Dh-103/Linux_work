/*
 * storage.c —— SQLite3 账号数据库 + 文件持久化 + 字符设备上报
 *
 * 设计说明（可在报告中引用）：
 *   - 账号保存在 SQLite3 数据库 data/chat.db 的 users 表中，字段为：
 *       name(唯一) / salt(盐值) / hash(加盐散列) / created_at(注册时间)
 *     数据库只保存散列，不保存明文密码；盐值取自 /dev/urandom。
 *   - 所有数据库操作都在 g_lock 保护下串行执行；连接使用 SQLite 默认的
 *     serialized 线程模式，多客户端线程并发调用本模块不会互相踩踏。
 *   - 聊天记录按天写入 logs/chat-YYYYMMDD.log，用追加方式打开。
 *   - /dev/chatstat 是可选的内核模块，打不开时所有上报退化为空操作，
 *     保证未加载驱动的机器也能正常运行主程序。
 */

#include "storage.h"
#include "chat.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static sqlite3 *g_db = NULL;            /* 账号数据库连接 */

static unsigned long g_msg_total = 0;   /* 启动以来的消息总数 */
static unsigned long g_login_total = 0; /* 启动以来的登录次数 */
static time_t g_start_time = 0;         /* 进程启动时刻，用于计算运行时长 */
static int g_driver_fd = -1;            /* /dev/chatstat 的 fd，-1 表示不可用 */

/* ---------------- 基础工具 ---------------- */

static void ensure_dir(const char *path)
{
    if (mkdir(path, 0755) < 0 && errno != EEXIST)
        fprintf(stderr, "创建目录 %s 失败: %s\n", path, strerror(errno));
}

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (err == NULL || errlen == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static uint64_t fnv1a(const char *data, size_t len)
{
    uint64_t h = 1469598103934665603ULL;
    size_t i;

    for (i = 0; i < len; i++) {
        h ^= (unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void make_salt(char *out, size_t outlen)
{
    unsigned char raw[4] = {0, 0, 0, 0};
    int fd = open("/dev/urandom", O_RDONLY);

    if (fd >= 0) {
        if (read(fd, raw, sizeof(raw)) != (ssize_t)sizeof(raw)) {
            uint32_t v = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16);
            memcpy(raw, &v, sizeof(v));
        }
        close(fd);
    } else {
        uint32_t v = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16);
        memcpy(raw, &v, sizeof(v));
    }
    snprintf(out, outlen, "%02x%02x%02x%02x", raw[0], raw[1], raw[2], raw[3]);
}

static void hash_pass(const char *salt, const char *pass, char *out, size_t outlen)
{
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%s%s", salt, pass);
    uint64_t h;

    if (n < 0)
        n = 0;
    if ((size_t)n > sizeof(buf))
        n = (int)sizeof(buf);
    h = fnv1a(buf, (size_t)n);
    snprintf(out, outlen, "%016llx", (unsigned long long)h);
}

static int name_valid(const char *name)
{
    size_t i, n;

    if (name == NULL || name[0] == '\0')
        return 0;
    n = strlen(name);
    if (n >= NAME_LEN)
        return 0;
    for (i = 0; i < n; i++) {
        if (name[i] == ':' || name[i] == ' ' || name[i] == '\t' ||
            name[i] == '\r' || name[i] == '\n')
            return 0;
    }
    return 1;
}

static int pass_valid(const char *pass)
{
    size_t i, n;

    if (pass == NULL || pass[0] == '\0')
        return 0;
    n = strlen(pass);
    if (n >= PASS_LEN)
        return 0;
    for (i = 0; i < n; i++) {
        if (pass[i] == '\r' || pass[i] == '\n')
            return 0;
    }
    return 1;
}

/* 打开数据库并建表（调用者必须已持有 g_lock） */
static int db_init_locked(void)
{
    const char *sql =
        "CREATE TABLE IF NOT EXISTS users ("
        "  id         INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  name       TEXT UNIQUE NOT NULL,"
        "  salt       TEXT NOT NULL,"
        "  hash       TEXT NOT NULL,"
        "  created_at INTEGER NOT NULL"
        ");";
    char *emsg = NULL;

    if (g_db != NULL)
        return 0;

    if (sqlite3_open(USER_DB, &g_db) != SQLITE_OK) {
        fprintf(stderr, "打开数据库 %s 失败: %s\n", USER_DB, sqlite3_errmsg(g_db));
        sqlite3_close(g_db);
        g_db = NULL;
        return -1;
    }
    sqlite3_busy_timeout(g_db, 3000);

    if (sqlite3_exec(g_db, sql, NULL, NULL, &emsg) != SQLITE_OK) {
        fprintf(stderr, "创建 users 表失败: %s\n", emsg != NULL ? emsg : "unknown");
        sqlite3_free(emsg);
        sqlite3_close(g_db);
        g_db = NULL;
        return -1;
    }
    return 0;
}

/* 查询某个账号的盐值与散列（调用者必须已持有 g_lock）
 * 返回：1 找到；0 不存在；-1 出错 */
static int query_user_locked(const char *name, char *salt, size_t saltlen,
                             char *hash, size_t hashlen)
{
    sqlite3_stmt *st = NULL;
    int rc;
    int found = 0;

    rc = sqlite3_prepare_v2(g_db, "SELECT salt, hash FROM users WHERE name = ?;",
                            -1, &st, NULL);
    if (rc != SQLITE_OK)
        return -1;

    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const unsigned char *s = sqlite3_column_text(st, 0);
        const unsigned char *h = sqlite3_column_text(st, 1);

        snprintf(salt, saltlen, "%s", s != NULL ? (const char *)s : "");
        snprintf(hash, hashlen, "%s", h != NULL ? (const char *)h : "");
        found = 1;
    } else if (rc != SQLITE_DONE) {
        found = -1;
    }

    sqlite3_finalize(st);
    return found;
}

/* ---------------- 对外接口 ---------------- */

int storage_init(void)
{
    ensure_dir(DATA_DIR);
    ensure_dir(LOG_DIR);

    g_start_time = time(NULL);
    g_msg_total = 0;
    g_login_total = 0;

    pthread_mutex_lock(&g_lock);
    db_init_locked();
    pthread_mutex_unlock(&g_lock);

    return 0;
}

int user_register(const char *name, const char *pass, char *err, size_t errlen)
{
    sqlite3_stmt *st = NULL;
    char salt[32] = {0};
    char hash[32] = {0};
    char old_salt[32] = {0};
    char old_hash[32] = {0};
    int ret = -1;
    int rc;

    if (!name_valid(name)) {
        set_err(err, errlen, "用户名不合法（不能为空、不能含冒号或空白、长度小于 %d）",
                NAME_LEN);
        return -1;
    }
    if (!pass_valid(pass)) {
        set_err(err, errlen, "密码不合法（不能为空且长度小于 %d）", PASS_LEN);
        return -1;
    }

    pthread_mutex_lock(&g_lock);

    if (db_init_locked() != 0) {
        set_err(err, errlen, "数据库不可用");
        goto out;
    }

    rc = query_user_locked(name, old_salt, sizeof(old_salt),
                           old_hash, sizeof(old_hash));
    if (rc == 1) {
        set_err(err, errlen, "账号 %s 已存在", name);
        ret = -2;
        goto out;
    }
    if (rc < 0) {
        set_err(err, errlen, "查询数据库失败");
        goto out;
    }

    make_salt(salt, sizeof(salt));
    hash_pass(salt, pass, hash, sizeof(hash));

    rc = sqlite3_prepare_v2(g_db,
            "INSERT INTO users(name, salt, hash, created_at) VALUES(?, ?, ?, ?);",
            -1, &st, NULL);
    if (rc != SQLITE_OK) {
        set_err(err, errlen, "写入数据库失败: %s", sqlite3_errmsg(g_db));
        goto out;
    }

    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, salt, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, hash, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)time(NULL));

    rc = sqlite3_step(st);
    if (rc != SQLITE_DONE) {
        set_err(err, errlen, "注册失败: %s", sqlite3_errmsg(g_db));
        goto out;
    }

    ret = 0;

out:
    if (st != NULL)
        sqlite3_finalize(st);
    pthread_mutex_unlock(&g_lock);
    return ret;
}

int user_login(const char *name, const char *pass, char *err, size_t errlen)
{
    char salt[32] = {0};
    char hash[32] = {0};
    char calc[32] = {0};
    int ret = -1;
    int rc;

    if (!name_valid(name)) {
        set_err(err, errlen, "用户名不合法");
        return -1;
    }
    if (!pass_valid(pass)) {
        set_err(err, errlen, "密码不能为空且长度小于 %d", PASS_LEN);
        return -1;
    }

    pthread_mutex_lock(&g_lock);

    if (db_init_locked() != 0) {
        set_err(err, errlen, "数据库不可用");
        goto out;
    }

    rc = query_user_locked(name, salt, sizeof(salt), hash, sizeof(hash));
    if (rc == 0) {
        set_err(err, errlen, "账号 %s 不存在，请先注册", name);
        ret = -3;
        goto out;
    }
    if (rc < 0) {
        set_err(err, errlen, "查询数据库失败");
        goto out;
    }

    hash_pass(salt, pass, calc, sizeof(calc));
    if (strcmp(calc, hash) != 0) {
        set_err(err, errlen, "账号 %s 密码错误", name);
        ret = -2;
        goto out;
    }

    ret = 0;

out:
    pthread_mutex_unlock(&g_lock);
    return ret;
}

int user_change_pass(const char *name, const char *oldp, const char *newp,
                     char *err, size_t errlen)
{
    char salt[32] = {0};
    char hash[32] = {0};
    char calc[32] = {0};
    char new_salt[32] = {0};
    char new_hash[32] = {0};
    sqlite3_stmt *st = NULL;
    int ret = -1;
    int rc;

    if (!name_valid(name) || !pass_valid(oldp) || !pass_valid(newp)) {
        set_err(err, errlen, "参数不合法");
        return -1;
    }

    pthread_mutex_lock(&g_lock);

    if (db_init_locked() != 0) {
        set_err(err, errlen, "数据库不可用");
        goto out;
    }

    rc = query_user_locked(name, salt, sizeof(salt), hash, sizeof(hash));
    if (rc == 0) {
        set_err(err, errlen, "账号 %s 不存在", name);
        goto out;
    }
    if (rc < 0) {
        set_err(err, errlen, "查询数据库失败");
        goto out;
    }

    hash_pass(salt, oldp, calc, sizeof(calc));
    if (strcmp(calc, hash) != 0) {
        set_err(err, errlen, "旧密码错误");
        ret = -2;
        goto out;
    }

    make_salt(new_salt, sizeof(new_salt));
    hash_pass(new_salt, newp, new_hash, sizeof(new_hash));

    rc = sqlite3_prepare_v2(g_db,
            "UPDATE users SET salt = ?, hash = ? WHERE name = ?;",
            -1, &st, NULL);
    if (rc != SQLITE_OK) {
        set_err(err, errlen, "更新数据库失败: %s", sqlite3_errmsg(g_db));
        goto out;
    }

    sqlite3_bind_text(st, 1, new_salt, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, new_hash, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, name, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(st);
    if (rc != SQLITE_DONE) {
        set_err(err, errlen, "修改密码失败: %s", sqlite3_errmsg(g_db));
        goto out;
    }

    ret = 0;

out:
    if (st != NULL)
        sqlite3_finalize(st);
    pthread_mutex_unlock(&g_lock);
    return ret;
}

/* ---------------- 聊天记录与统计 ---------------- */

void chat_log(const char *fmt, ...)
{
    char text[1024];
    char ts[32];
    char file[128];
    char date[16];
    time_t now = time(NULL);
    struct tm tm_now;
    va_list ap;
    FILE *fp;

    localtime_r(&now, &tm_now);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);
    strftime(date, sizeof(date), "%Y%m%d", &tm_now);

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    snprintf(file, sizeof(file), "%s/chat-%s.log", LOG_DIR, date);

    pthread_mutex_lock(&g_lock);
    fp = fopen(file, "a");
    if (fp != NULL) {
        fprintf(fp, "[%s] %s\n", ts, text);
        fclose(fp);
    }
    pthread_mutex_unlock(&g_lock);
}

void stats_note_login(void)
{
    pthread_mutex_lock(&g_lock);
    g_login_total++;
    pthread_mutex_unlock(&g_lock);
}

void stats_note_msg(void)
{
    pthread_mutex_lock(&g_lock);
    g_msg_total++;
    pthread_mutex_unlock(&g_lock);
}

void stats_write(int online)
{
    FILE *fp;
    unsigned long uptime;

    pthread_mutex_lock(&g_lock);
    uptime = (unsigned long)(time(NULL) - g_start_time);
    fp = fopen(STATS_FILE, "w");
    if (fp != NULL) {
        fprintf(fp, "online=%d\n", online);
        fprintf(fp, "total_msgs=%lu\n", g_msg_total);
        fprintf(fp, "total_logins=%lu\n", g_login_total);
        fprintf(fp, "uptime=%lu\n", uptime);
        fclose(fp);
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---------------- 字符设备上报（可选） ---------------- */

void driver_init(void)
{
    g_driver_fd = open(CHATSTAT_DEV, O_WRONLY | O_NONBLOCK);
}

void driver_report(int online)
{
    char buf[128];
    unsigned long uptime;
    int n;
    ssize_t w;

    if (g_driver_fd < 0)
        return;

    uptime = (unsigned long)(time(NULL) - g_start_time);
    n = snprintf(buf, sizeof(buf), "online=%d msgs=%lu uptime=%lu\n",
                 online, g_msg_total, uptime);
    if (n <= 0)
        return;

    w = write(g_driver_fd, buf, (size_t)n);
    if (w < 0) {
        close(g_driver_fd);
        g_driver_fd = -1; /* 设备被卸载，后续上报自动降级 */
    }
}

void driver_close(void)
{
    if (g_driver_fd >= 0) {
        close(g_driver_fd);
        g_driver_fd = -1;
    }
}
