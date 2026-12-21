/*
 * storage.c —— 文件持久化与字符设备上报的实现
 *
 * 设计说明（可在报告中引用）：
 *   - 账号文件每条记录为 “用户名:盐值:口令散列”，口令用加盐 FNV-1a 散列保存，
 *     不存明文；盐值取自 /dev/urandom，保证同名口令散列不同。
 *   - 聊天记录按天写入 logs/chat-YYYYMMDD.log，用追加方式打开。
 *   - users.txt / stats.txt / 日志文件的读写都由 g_lock 保护，
 *     多个客户端线程并发调用本模块时不会互相踩踏，这就是“文件也是临界资源”。
 *   - /dev/chatstat 是可选的内核模块，打不开时所有上报退化为空操作，
 *     保证未加载驱动的机器也能正常运行主程序。
 */

#include "storage.h"
#include "chat.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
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

static void trim_eol(char *s)
{
    size_t n = strlen(s);

    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = '\0';
}

/*
 * 在 users.txt 中查找用户（调用者必须已持有 g_lock）。
 * 找到返回 1 并填 salt/hash，找不到返回 0。
 */
static int find_user_locked(const char *name, char *salt, size_t saltlen,
                            char *hash, size_t hashlen)
{
    FILE *fp = fopen(USER_FILE, "r");
    char line[512];
    int found = 0;

    if (fp == NULL)
        return 0;

    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p1, *p2;

        trim_eol(line);
        if (line[0] == '\0')
            continue;

        p1 = strchr(line, ':');
        if (p1 == NULL)
            continue;
        *p1 = '\0';
        if (strcmp(line, name) != 0)
            continue;

        p2 = strchr(p1 + 1, ':');
        if (p2 == NULL)
            continue;
        *p2 = '\0';

        snprintf(salt, saltlen, "%s", p1 + 1);
        snprintf(hash, hashlen, "%s", p2 + 1);
        found = 1;
        break;
    }

    fclose(fp);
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
    return 0;
}

int user_login(const char *name, const char *pass, int *is_new,
               char *err, size_t errlen)
{
    char salt[32] = {0};
    char hash[32] = {0};
    char calc[32] = {0};
    int ret = 0;

    if (is_new != NULL)
        *is_new = 0;

    if (!name_valid(name)) {
        if (err != NULL)
            snprintf(err, errlen, "用户名不合法（不能为空、不能含冒号或空白、长度小于 %d）",
                     NAME_LEN);
        return -1;
    }
    if (!pass_valid(pass)) {
        if (err != NULL)
            snprintf(err, errlen, "密码不合法（不能为空且长度小于 %d）", PASS_LEN);
        return -1;
    }

    pthread_mutex_lock(&g_lock);

    if (find_user_locked(name, salt, sizeof(salt), hash, sizeof(hash))) {
        hash_pass(salt, pass, calc, sizeof(calc));
        if (strcmp(calc, hash) != 0) {
            if (err != NULL)
                snprintf(err, errlen, "账号 %s 已存在，密码错误", name);
            ret = -2;
        }
    } else {
        /* 首次登录即注册 */
        FILE *fp;

        make_salt(salt, sizeof(salt));
        hash_pass(salt, pass, calc, sizeof(calc));
        fp = fopen(USER_FILE, "a");
        if (fp == NULL) {
            if (err != NULL)
                snprintf(err, errlen, "无法写入账号文件: %s", strerror(errno));
            ret = -1;
        } else {
            fprintf(fp, "%s:%s:%s\n", name, salt, calc);
            fclose(fp);
            if (is_new != NULL)
                *is_new = 1;
        }
    }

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
    FILE *in = NULL;
    FILE *out = NULL;
    char line[512];
    int found = 0;
    int ret = -1;
    char tmp[] = "data/users.tmp";

    if (!name_valid(name) || !pass_valid(oldp) || !pass_valid(newp)) {
        if (err != NULL)
            snprintf(err, errlen, "参数不合法");
        return -1;
    }

    pthread_mutex_lock(&g_lock);

    if (!find_user_locked(name, salt, sizeof(salt), hash, sizeof(hash))) {
        if (err != NULL)
            snprintf(err, errlen, "账号 %s 不存在", name);
        goto out;
    }

    hash_pass(salt, oldp, calc, sizeof(calc));
    if (strcmp(calc, hash) != 0) {
        if (err != NULL)
            snprintf(err, errlen, "旧密码错误");
        ret = -2;
        goto out;
    }

    make_salt(new_salt, sizeof(new_salt));
    hash_pass(new_salt, newp, new_hash, sizeof(new_hash));

    in = fopen(USER_FILE, "r");
    out = fopen(tmp, "w");
    if (in == NULL || out == NULL) {
        if (err != NULL)
            snprintf(err, errlen, "无法读写账号文件: %s", strerror(errno));
        goto out;
    }

    while (fgets(line, sizeof(line), in) != NULL) {
        char copy[512];
        char *p1;

        snprintf(copy, sizeof(copy), "%s", line);
        trim_eol(copy);
        p1 = strchr(copy, ':');
        if (p1 != NULL) {
            *p1 = '\0';
            if (strcmp(copy, name) == 0) {
                fprintf(out, "%s:%s:%s\n", name, new_salt, new_hash);
                found = 1;
                continue;
            }
        }
        fputs(line, out);
    }

    if (!found) {
        if (err != NULL)
            snprintf(err, errlen, "账号 %s 不存在", name);
        goto out;
    }

    ret = 0;

out:
    if (in != NULL)
        fclose(in);
    if (out != NULL)
        fclose(out);
    if (ret == 0) {
        if (rename(tmp, USER_FILE) < 0) {
            if (err != NULL)
                snprintf(err, errlen, "更新账号文件失败: %s", strerror(errno));
            ret = -1;
        }
    } else {
        remove(tmp);
    }
    pthread_mutex_unlock(&g_lock);
    return ret;
}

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
