/*
 * server.c —— 多人聊天室服务器
 *
 * 架构（与课程《多进程、多线程应用程序框架设计》一致）：
 *   main()
 *     └── server_start(): fork()                       ← 对应框架 main.c 的守护逻辑
 *           ├── 父进程：waitpid 等待子进程，按返回值/信号决定重启还是退出（守护）
 *           └── 功能子进程 main_core():                ← 对应框架 main_core.c
 *                 ├── server_ipc_init()  ：读取配置、日志、账号库、链表、消息队列、监听套接字
 *                 ├── thread_create()    ：按线程矩阵 g_mapTh2Hnd[] 创建功能线程
 *                 │     ├── listen_thread    ：accept，为每个客户端创建处理线程
 *                 │     ├── forward_thread   ：从消息队列取任务，群聊/私聊/列表转发
 *                 │     └── heartbeat_thread ：扫描在线链表，摘除超时连接并上报统计
 *                 ├── client_thread      ：收消息、解析、把转发任务放进消息队列
 *                 ├── console_thread     ：restart / quit 管理命令（自动置退出标志）
 *                 ├── thread_syn_wait()  ：阻塞等待退出请求
 *                 ├── server_ipc_stop()  ：唤醒队列与 accept 上的线程
 *                 ├── thread_wait()      ：回收所有功能线程
 *                 └── server_ipc_fini()  ：通知在线用户并释放资源，返回退出码
 */

#include "chat.h"
#include "config.h"
#include "list.h"
#include "log.h"
#include "main_core.h"
#include "queue.h"
#include "storage.h"
#include "thread_map.h"

#include <limits.h>
#include <sys/time.h>

#define BACKLOG 64 /* listen 的最大排队长度 */

/* ---------------- 全局数据 ---------------- */

static server_config_t g_cfg;              /* 配置，fork 前读取，子进程继承 */
static client_list_t g_clients;            /* 在线用户链表，受 g_mutex 保护 */

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER; /* 保护在线链表与退出标志 */
static pthread_mutex_t g_send_mutex = PTHREAD_MUTEX_INITIALIZER; /* 保证发往同一套接字的帧不交错 */
static pthread_mutex_t g_file_mutex = PTHREAD_MUTEX_INITIALIZER; /* 保护上传文件命名与创建 */
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;    /* 线程间退出通知 */
static pthread_cond_t g_client_cond = PTHREAD_COND_INITIALIZER; /* 等待客户端线程退出 */

static int g_exit_flag = 0;             /* 1：功能进程准备退出 */
static int g_child_ret = CHILD_EXIT_NORMAL; /* 功能进程的退出码 */
static int g_next_session = 1;          /* 会话号发生器 */
static int g_active_clients = 0;        /* 仍在运行的客户端处理线程数 */

static int g_listen_fd = -1;            /* 监听套接字 */
static msg_queue_t g_queue;             /* 消息队列 */
static int g_queue_ready = 0;

/* 信号处理函数中只改动这两个变量，真正的动作留给主线程 */
static volatile sig_atomic_t g_signal_exit = 0;
static volatile sig_atomic_t g_signal_restart = 0;
static volatile sig_atomic_t g_child_pid = -1; /* 功能子进程 pid */

/* ---------------- 基础工具 ---------------- */

static void on_signal(int sig)
{
    if (sig == SIGUSR2)
        g_signal_restart = 1;
    else
        g_signal_exit = 1;
}

/* 主进程收到信号时转发给功能子进程，实现 kill 主进程 = 优雅退出/重启 */
static void on_parent_signal(int sig)
{
    if (g_child_pid > 0)
        kill((pid_t)g_child_pid, sig);
}

/*
 * 线程同步：记录退出码、置退出标志并唤醒等待在条件变量上的 main_core。
 * 与课程框架的 sys_quit()/thread_syn_flag_set() 配合工作。
 */
static void server_flag_exit(int ret)
{
    pthread_mutex_lock(&g_mutex);
    g_exit_flag = 1;
    g_child_ret = ret;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_mutex);

    sys_quit(); /* 框架层同步：置位标志并唤醒 thread_syn_wait() */
}

static int server_is_exiting(void)
{
    int v;

    pthread_mutex_lock(&g_mutex);
    v = g_exit_flag || g_signal_exit || g_signal_restart;
    pthread_mutex_unlock(&g_mutex);
    return v;
}

/* 多个线程可能同时向同一个客户端发送数据，用 g_send_mutex 保证一帧一帧完整发出 */
static int safe_send(int fd, const chat_msg_t *msg)
{
    int r;

    pthread_mutex_lock(&g_send_mutex);
    r = msg_send(fd, msg);
    pthread_mutex_unlock(&g_send_mutex);
    return r;
}

/* 刷新指定会话的活跃时间（文件上传/下载过程中也要防止被心跳线程误判超时） */
static void touch_active(int session)
{
    client_node_t *p;

    pthread_mutex_lock(&g_mutex);
    p = list_find_session(&g_clients, session);
    if (p != NULL)
        p->last_active = time(NULL);
    pthread_mutex_unlock(&g_mutex);
}

/* 发送失败：标记节点失效并 shutdown，套接字仍由它自己的处理线程 close */
static void mark_dead_locked(client_node_t *node, const char *why)
{
    if (node->dead)
        return;
    node->dead = 1;
    shutdown(node->fd, SHUT_RDWR);
    log_info("向用户 %s 发送数据失败（%s），标记其离线", node->name, why);
}

/* 广播消息（调用者必须持有 g_mutex），跳过 dead 节点与 except_session */
static void send_to_all_locked(const chat_msg_t *msg, int except_session)
{
    client_node_t *p;

    for (p = g_clients.head; p != NULL; p = p->next) {
        if (p->dead || p->session == except_session)
            continue;
        if (safe_send(p->fd, msg) < 0)
            mark_dead_locked(p, "广播失败");
    }
}

static void notice_all_locked(const char *text)
{
    chat_msg_t msg;

    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_SYSTEM;
    snprintf(msg.from, NAME_LEN, "server");
    snprintf(msg.text, TEXT_LEN, "%s", text);
    send_to_all_locked(&msg, -1);
}

/* ---------------- 文件上传/下载处理 ---------------- */

/* 在 upload_dir 中为 base 选择一个不重名的路径并以写方式打开，返回 FILE* */
static FILE *open_unique_upload(const char *dir, const char *base, char *out, size_t outsz)
{
    char ext[64] = "";
    char stem[FILE_NAME_LEN];
    const char *dot;
    size_t slen;
    int i;
    FILE *fp = NULL;

    dot = strrchr(base, '.');
    if (dot != NULL && dot != base && strlen(dot) < sizeof(ext)) {
        snprintf(ext, sizeof(ext), "%s", dot);
        slen = (size_t)(dot - base);
        if (slen >= sizeof(stem))
            slen = sizeof(stem) - 1;
        memcpy(stem, base, slen);
        stem[slen] = '\0';
    } else {
        snprintf(stem, sizeof(stem), "%s", base);
    }

    pthread_mutex_lock(&g_file_mutex);
    out[0] = '\0';
    for (i = 0; i < 10000; i++) {
        int n;

        if (i == 0)
            n = snprintf(out, outsz, "%s/%s", dir, base);
        else
            n = snprintf(out, outsz, "%s/%s_%d%s", dir, stem, i, ext);

        if (n < 0 || (size_t)n >= outsz) {
            out[0] = '\0';
            break;
        }
        fp = fopen(out, "wb");
        if (fp != NULL)
            break;
        if (errno != EEXIST) {
            out[0] = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&g_file_mutex);
    return fp;
}

static void send_file_reject(int fd, const char *text)
{
    chat_msg_t msg;

    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_FILE_REJECT;
    snprintf(msg.from, NAME_LEN, "server");
    snprintf(msg.text, TEXT_LEN, "%s", text);
    safe_send(fd, &msg);
}

/*
 * 处理客户端上传：
 *   META -> 校验并创建文件 -> READY -> 循环接收 DATA -> END -> 保存并 ACK/通知
 */
static void handle_upload(int fd, int session, const char *uploader, const chat_msg_t *meta)
{
    char base[FILE_NAME_LEN];
    char stored[FILE_NAME_LEN];
    char target[NAME_LEN];
    char path[PATH_LEN + FILE_NAME_LEN];
    FILE *fp;
    long received = 0;
    long expected;
    int seq = 0;
    int ok = 1;
    chat_msg_t msg;

    memcpy(target, meta->to, NAME_LEN);
    target[NAME_LEN - 1] = '\0';

    expected = (long)meta->file_size;
    if (expected <= 0 || expected > g_cfg.max_file_size) {
        char err[256];

        snprintf(err, sizeof(err), "上传被拒绝：文件大小不合法或超过上限（%ld 字节）",
                 g_cfg.max_file_size);
        log_info("拒绝用户 %s 的上传：文件大小 %ld 超出限制", uploader, expected);
        send_file_reject(fd, err);
        return;
    }

    if (safe_basename(meta->file_name, base, sizeof(base)) != 0) {
        log_info("拒绝用户 %s 的上传：文件名不合法", uploader);
        send_file_reject(fd, "上传被拒绝：文件名不合法");
        return;
    }

    if (target[0] != '\0') {
        int online;

        pthread_mutex_lock(&g_mutex);
        online = (list_find_name(&g_clients, target) != NULL);
        pthread_mutex_unlock(&g_mutex);

        if (!online) {
            char err[128];

            snprintf(err, sizeof(err), "上传被拒绝：用户 %s 不在线", target);
            send_file_reject(fd, err);
            return;
        }
    }

    fp = open_unique_upload(g_cfg.upload_dir, base, path, sizeof(path));
    if (fp == NULL) {
        log_info("用户 %s 上传失败：无法创建文件（目录 %s）", uploader, g_cfg.upload_dir);
        send_file_reject(fd, "上传被拒绝：服务器无法创建文件，请检查 upload_dir 权限");
        return;
    }

    /* 从保存路径中取出实际文件名（可能因重名加了 _1 后缀） */
    if (safe_basename(path, stored, sizeof(stored)) != 0) {
        fclose(fp);
        unlink(path);
        send_file_reject(fd, "上传被拒绝：文件名不合法");
        return;
    }

    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_FILE_READY;
    snprintf(msg.from, NAME_LEN, "server");
    snprintf(msg.file_name, FILE_NAME_LEN, "%s", stored);
    msg.file_size = meta->file_size;
    if (safe_send(fd, &msg) < 0) {
        fclose(fp);
        unlink(path);
        return;
    }

    /* 接收数据块，直到 MSG_FILE_END 或出错 */
    while (1) {
        int r = msg_recv(fd, &msg);

        if (r <= 0) {
            log_info("用户 %s 上传过程中连接断开", uploader);
            ok = 0;
            break;
        }
        touch_active(session);

        if (msg.type == MSG_HEARTBEAT)
            continue;
        if (msg.type == MSG_FILE_DATA) {
            if (msg.chunk_seq != seq || msg.chunk_len <= 0 ||
                msg.chunk_len > FILE_CHUNK_LEN || received + msg.chunk_len > expected) {
                log_info("用户 %s 上传数据块序号/长度异常（seq=%d, len=%d）", uploader,
                         msg.chunk_seq, msg.chunk_len);
                ok = 0;
                break;
            }
            if (fwrite(msg.text, 1, (size_t)msg.chunk_len, fp) != (size_t)msg.chunk_len) {
                log_info("用户 %s 上传写入文件失败: %s", uploader, strerror(errno));
                ok = 0;
                break;
            }
            received += msg.chunk_len;
            seq++;
        } else if (msg.type == MSG_FILE_END) {
            break;
        } else {
            log_info("用户 %s 上传过程中出现非法消息类型 %d", uploader, msg.type);
            ok = 0;
            break;
        }
    }

    if (!ok || received != expected) {
        fclose(fp);
        unlink(path);
        send_file_reject(fd, "上传失败：数据传输不完整或中断，服务器已删除未完成文件");
        log_info("用户 %s 上传 %s 失败，已删除临时文件", uploader, base);
        return;
    }

    if (fclose(fp) != 0) {
        unlink(path);
        send_file_reject(fd, "上传失败：服务器保存文件出错");
        return;
    }

    log_info("用户 %s 上传文件成功：%s（%ld 字节）", uploader, stored, expected);

    /* 上传完成回执 */
    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_FILE_ACK;
    snprintf(msg.from, NAME_LEN, "server");
    snprintf(msg.file_name, FILE_NAME_LEN, "%s", stored);
    msg.file_size = (int)expected;
    snprintf(msg.text, TEXT_LEN, "上传成功：%s（%ld 字节），其他用户可输入 /get %s 下载",
             stored, expected, stored);
    safe_send(fd, &msg);

    /* 通过消息队列通知其他用户（群发或定向） */
    {
        forward_task_t task;

        memset(&task, 0, sizeof(task));
        task.type = MSG_FILE_NOTIFY;
        snprintf(task.from, NAME_LEN, "%s", uploader);
        snprintf(task.to, NAME_LEN, "%s", target);
        if (target[0] != '\0')
            snprintf(task.text, TEXT_LEN, "用户 %s 向你发送了文件 %s（%ld 字节），输入 /get %s 下载",
                     uploader, stored, expected, stored);
        else
            snprintf(task.text, TEXT_LEN, "用户 %s 上传了文件 %s（%ld 字节），输入 /get %s 下载",
                     uploader, stored, expected, stored);
        task.sender_session = session;
        if (queue_push(&g_queue, &task) != 0)
            log_info("文件通知入队失败（队列已满）: %s", stored);
    }
}

/*
 * 处理客户端下载请求：把 upload_dir 中的文件按 META/DATA/END 帧发给请求者。
 * 文件找不到或文件名不合法时回送 MSG_SYSTEM 提示。
 */
static void handle_download(int fd, int session, const char *username, const chat_msg_t *req)
{
    char base[FILE_NAME_LEN];
    char path[PATH_LEN + FILE_NAME_LEN];
    struct stat st;
    FILE *fp;
    int seq = 0;
    int ok = 1;
    chat_msg_t msg;

    if (safe_basename(req->file_name, base, sizeof(base)) != 0) {
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_SYSTEM;
        snprintf(msg.text, TEXT_LEN, "下载失败：文件名不合法");
        safe_send(fd, &msg);
        return;
    }

    snprintf(path, sizeof(path), "%s/%s", g_cfg.upload_dir, base);
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        log_info("用户 %s 请求下载 %s，但文件不存在", username, base);
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_SYSTEM;
        snprintf(msg.text, TEXT_LEN, "下载失败：文件 %s 不存在", base);
        safe_send(fd, &msg);
        return;
    }
    if (st.st_size <= 0 || st.st_size > INT_MAX) {
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_SYSTEM;
        snprintf(msg.text, TEXT_LEN, "下载失败：文件大小不合法");
        safe_send(fd, &msg);
        return;
    }

    fp = fopen(path, "rb");
    if (fp == NULL) {
        log_info("用户 %s 请求下载 %s，但打开失败: %s", username, base, strerror(errno));
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_SYSTEM;
        snprintf(msg.text, TEXT_LEN, "下载失败：无法打开文件 %s", base);
        safe_send(fd, &msg);
        return;
    }

    log_info("用户 %s 开始下载文件 %s（%ld 字节）", username, base, (long)st.st_size);

    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_FILE_META;
    snprintf(msg.from, NAME_LEN, "server");
    snprintf(msg.file_name, FILE_NAME_LEN, "%s", base);
    msg.file_size = (int)st.st_size;
    if (safe_send(fd, &msg) < 0) {
        fclose(fp);
        return;
    }

    while (1) {
        char buf[FILE_CHUNK_LEN];
        size_t n = fread(buf, 1, FILE_CHUNK_LEN, fp);

        if (n == 0) {
            if (ferror(fp))
                ok = 0;
            break;
        }
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_FILE_DATA;
        snprintf(msg.from, NAME_LEN, "server");
        snprintf(msg.file_name, FILE_NAME_LEN, "%s", base);
        msg.chunk_seq = seq++;
        msg.chunk_len = (int)n;
        memcpy(msg.text, buf, n);
        if (safe_send(fd, &msg) < 0) {
            ok = 0;
            break;
        }
        touch_active(session);
    }
    fclose(fp);

    if (ok) {
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_FILE_END;
        snprintf(msg.from, NAME_LEN, "server");
        snprintf(msg.file_name, FILE_NAME_LEN, "%s", base);
        msg.chunk_seq = seq;
        safe_send(fd, &msg);
        log_info("用户 %s 下载文件 %s 完成", username, base);
    } else {
        log_info("用户 %s 下载文件 %s 中断", username, base);
    }
}

/* ---------------- 监听线程 ---------------- */

typedef struct {
    int fd;
    struct sockaddr_in addr;
} client_arg_t;

static void *client_thread(void *arg);

static void *listen_thread(void *arg)
{
    (void)arg;

    while (1) {
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        client_arg_t *ca;
        pthread_t tid;
        struct timeval tv;
        int cfd;

        cfd = accept(g_listen_fd, (struct sockaddr *)&addr, &len);
        if (cfd < 0) {
            if (server_is_exiting())
                break;
            if (errno == EINTR)
                continue;
            log_info("accept 出错: %s", strerror(errno));
            break;
        }

        /* 给 send 加 5 秒超时，防止个别客户端卡住拖死整个服务器 */
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        ca = (client_arg_t *)malloc(sizeof(*ca));
        if (ca == NULL) {
            log_info("内存不足，拒绝新连接");
            close(cfd);
            continue;
        }
        ca->fd = cfd;
        ca->addr = addr;

        if (pthread_create(&tid, NULL, client_thread, ca) != 0) {
            log_info("创建客户端处理线程失败");
            close(cfd);
            free(ca);
            continue;
        }
        pthread_detach(tid);
    }

    return NULL;
}

/* ---------------- 客户端处理线程 ---------------- */

static void *client_thread(void *arg)
{
    client_arg_t *ca = (client_arg_t *)arg;
    int fd = ca->fd;
    char ip[INET_ADDRSTRLEN] = {0};
    int port;
    chat_msg_t msg;
    char name[NAME_LEN] = {0};
    int registered = 0;
    int session = 0;
    int r;

    inet_ntop(AF_INET, &ca->addr.sin_addr, ip, sizeof(ip));
    port = ntohs(ca->addr.sin_port);
    free(ca);

    pthread_mutex_lock(&g_mutex);
    g_active_clients++;
    pthread_mutex_unlock(&g_mutex);

    /*
     * 第一步：登录前的握手。
     * 客户端可以先在同一个连接上发 MSG_REG 注册账号，服务器处理完回执后
     * 继续等待 MSG_LOGIN；账号必须已注册且密码正确。
     */
    for (;;) {
        r = msg_recv(fd, &msg);
        if (r <= 0)
            goto finish;

        msg.from[NAME_LEN - 1] = '\0';
        msg.text[TEXT_LEN - 1] = '\0';

        if (msg.type == MSG_REG) {
            char errtext[256] = {0};
            char regname[NAME_LEN];
            chat_msg_t ack;

            snprintf(regname, sizeof(regname), "%s", msg.from);
            memset(&ack, 0, sizeof(ack));
            if (user_register(regname, msg.text, errtext, sizeof(errtext)) == 0) {
                ack.type = MSG_REG_ACK;
                snprintf(ack.text, TEXT_LEN, "注册成功，请登录");
                log_info("新账号 %s 注册成功", regname);
            } else {
                ack.type = MSG_SYSTEM;
                snprintf(ack.text, TEXT_LEN, "注册失败：%s", errtext);
                log_info("账号 %s 注册失败：%s", regname, errtext);
            }
            if (safe_send(fd, &ack) < 0)
                goto finish;
            continue;
        }

        if (msg.type == MSG_LOGIN)
            break;
    }

    snprintf(name, sizeof(name), "%s", msg.from);

    if (name[0] == '\0' || strpbrk(name, " \t\r\n") != NULL) {
        chat_msg_t err;

        memset(&err, 0, sizeof(err));
        err.type = MSG_SYSTEM;
        snprintf(err.text, TEXT_LEN, "昵称为空或包含空白字符，登录失败");
        safe_send(fd, &err);
        goto finish;
    }

    /* 账号密码校验：msg.text 中携带客户端输入的密码 */
    {
        char errtext[256] = {0};

        if (user_login(name, msg.text, errtext, sizeof(errtext)) != 0) {
            chat_msg_t err;

            memset(&err, 0, sizeof(err));
            err.type = MSG_SYSTEM;
            snprintf(err.text, TEXT_LEN, "登录失败：%s", errtext);
            safe_send(fd, &err);
            log_info("登录被拒绝：%s（%s）", name, errtext);
            goto finish;
        }
        stats_note_login();
    }

    /* 第二步：登记到在线用户链表 */
    pthread_mutex_lock(&g_mutex);

    if (list_find_name(&g_clients, name) != NULL) {
        pthread_mutex_unlock(&g_mutex);
        chat_msg_t err;

        memset(&err, 0, sizeof(err));
        err.type = MSG_SYSTEM;
        snprintf(err.text, TEXT_LEN, "昵称 %s 已被占用，请换一个", name);
        safe_send(fd, &err);
        goto finish;
    }

    if (g_clients.count >= g_cfg.max_clients) {
        pthread_mutex_unlock(&g_mutex);
        chat_msg_t err;

        memset(&err, 0, sizeof(err));
        err.type = MSG_SYSTEM;
        snprintf(err.text, TEXT_LEN, "聊天室已满（最多 %d 人），请稍后再试", g_cfg.max_clients);
        safe_send(fd, &err);
        goto finish;
    }

    {
        client_node_t *node = (client_node_t *)calloc(1, sizeof(client_node_t));

        if (node == NULL) {
            pthread_mutex_unlock(&g_mutex);
            goto finish;
        }
        node->fd = fd;
        node->session = g_next_session++;
        node->dead = 0;
        snprintf(node->name, NAME_LEN, "%s", name);
        snprintf(node->ip, sizeof(node->ip), "%s", ip);
        node->port = port;
        node->last_active = time(NULL);
        list_add(&g_clients, node);
        session = node->session;
        registered = 1;
    }

    log_info("用户 %s (%s:%d) 登录成功，当前在线 %d 人", name, ip, port, g_clients.count);

    /* 登录回执 */
    {
        chat_msg_t ack;

        memset(&ack, 0, sizeof(ack));
        ack.type = MSG_LOGIN_ACK;
        snprintf(ack.from, NAME_LEN, "server");
        snprintf(ack.text, TEXT_LEN, "欢迎 %s 加入聊天室，当前在线 %d 人", name, g_clients.count);
        safe_send(fd, &ack);
    }

    /* 广播上线通知 */
    {
        char notice[TEXT_LEN];

        snprintf(notice, sizeof(notice), "用户 %s 进入聊天室，当前在线 %d 人", name, g_clients.count);
        notice_all_locked(notice);
    }

    pthread_mutex_unlock(&g_mutex);

    /* 第三步：消息循环，解析后放入消息队列，由转发线程统一处理 */
    while (1) {
        client_node_t *self;
        forward_task_t task;
        int pushed = 0;

        r = msg_recv(fd, &msg);
        if (r <= 0) {
            log_info("用户 %s 的连接已断开", name);
            break;
        }
        msg.from[NAME_LEN - 1] = '\0';
        msg.to[NAME_LEN - 1] = '\0';
        msg.text[TEXT_LEN - 1] = '\0';
        msg.file_name[FILE_NAME_LEN - 1] = '\0';

        pthread_mutex_lock(&g_mutex);
        self = list_find_session(&g_clients, session);
        if (self == NULL || self->dead) {
            pthread_mutex_unlock(&g_mutex);
            break;
        }
        self->last_active = time(NULL); /* 收到任何消息都视为活跃 */
        pthread_mutex_unlock(&g_mutex);

        if (msg.type == MSG_LOGOUT) {
            log_info("用户 %s 退出聊天室", name);
            break;
        }
        if (msg.type == MSG_HEARTBEAT)
            continue;

        /* 文件上传与下载会占用当前客户端连接顺序传输，直接在客户端线程内处理 */
        if (msg.type == MSG_FILE_META) {
            handle_upload(fd, session, name, &msg);
            continue;
        }
        if (msg.type == MSG_FILE_GET) {
            handle_download(fd, session, name, &msg);
            continue;
        }

        if (msg.type != MSG_GROUP && msg.type != MSG_PRIVATE && msg.type != MSG_LIST)
            continue;

        memset(&task, 0, sizeof(task));
        task.type = msg.type;
        snprintf(task.from, NAME_LEN, "%s", name);
        snprintf(task.to, NAME_LEN, "%s", msg.to);
        snprintf(task.text, TEXT_LEN, "%s", msg.text);
        task.sender_session = session;
        pushed = queue_push(&g_queue, &task);

        if (pushed != 0) {
            chat_msg_t err;

            memset(&err, 0, sizeof(err));
            err.type = MSG_SYSTEM;
            snprintf(err.text, TEXT_LEN, "服务器繁忙（消息队列已满），本条消息未转发");
            safe_send(fd, &err);
        }
    }

finish:
    if (registered) {
        client_node_t *removed = NULL;

        pthread_mutex_lock(&g_mutex);
        if (list_remove_session(&g_clients, session, &removed)) {
            free(removed);
            {
                char notice[TEXT_LEN];

                snprintf(notice, sizeof(notice), "用户 %s 离开聊天室，当前在线 %d 人", name,
                         g_clients.count);
                notice_all_locked(notice);
            }
            log_info("用户 %s 已下线，当前在线 %d 人", name, g_clients.count);
        }
        pthread_mutex_unlock(&g_mutex);
    }

    close(fd); /* fd 只由本线程关闭 */

    pthread_mutex_lock(&g_mutex);
    g_active_clients--;
    pthread_cond_broadcast(&g_client_cond);
    pthread_mutex_unlock(&g_mutex);

    return NULL;
}

/* ---------------- 消息转发线程 ---------------- */

static void *forward_thread(void *arg)
{
    forward_task_t task;

    (void)arg;

    while (queue_pop(&g_queue, &task)) {
        pthread_mutex_lock(&g_mutex);

        if (task.type == MSG_GROUP) {
            chat_msg_t out;

            memset(&out, 0, sizeof(out));
            out.type = MSG_GROUP;
            snprintf(out.from, NAME_LEN, "%s", task.from);
            snprintf(out.text, TEXT_LEN, "%s", task.text);
            /* 群聊：转发给除发送者外的所有在线用户 */
            send_to_all_locked(&out, task.sender_session);
        } else if (task.type == MSG_PRIVATE) {
            client_node_t *target = list_find_name(&g_clients, task.to);
            client_node_t *sender = list_find_session(&g_clients, task.sender_session);

            if (target != NULL) {
                chat_msg_t out;

                memset(&out, 0, sizeof(out));
                out.type = MSG_PRIVATE;
                snprintf(out.from, NAME_LEN, "%s", task.from);
                snprintf(out.to, NAME_LEN, "%s", task.to);
                snprintf(out.text, TEXT_LEN, "%s", task.text);

                if (safe_send(target->fd, &out) < 0) {
                    mark_dead_locked(target, "私聊投递失败");
                } else if (sender != NULL && sender != target && !sender->dead) {
                    chat_msg_t echo;

                    memset(&echo, 0, sizeof(echo));
                    echo.type = MSG_PRIVATE_ECHO;
                    snprintf(echo.from, NAME_LEN, "%s", task.from);
                    snprintf(echo.to, NAME_LEN, "%s", task.to);
                    snprintf(echo.text, TEXT_LEN, "%s", task.text);
                    if (safe_send(sender->fd, &echo) < 0)
                        mark_dead_locked(sender, "私聊回显失败");
                }
            } else if (sender != NULL && !sender->dead) {
                chat_msg_t err;

                memset(&err, 0, sizeof(err));
                err.type = MSG_SYSTEM;
                snprintf(err.text, TEXT_LEN, "用户 %s 不在线", task.to);
                if (safe_send(sender->fd, &err) < 0)
                    mark_dead_locked(sender, "错误提示发送失败");
            }
        } else if (task.type == MSG_FILE_NOTIFY) {
            chat_msg_t out;

            memset(&out, 0, sizeof(out));
            out.type = MSG_FILE_NOTIFY;
            snprintf(out.from, NAME_LEN, "server");
            snprintf(out.text, TEXT_LEN, "%s", task.text);

            if (task.to[0] != '\0') {
                client_node_t *target = list_find_name(&g_clients, task.to);

                if (target != NULL) {
                    if (safe_send(target->fd, &out) < 0)
                        mark_dead_locked(target, "文件通知发送失败");
                } else {
                    log_info("文件通知失败：用户 %s 已不在线", task.to);
                }
            } else {
                send_to_all_locked(&out, task.sender_session);
            }
        } else if (task.type == MSG_LIST) {
            client_node_t *sender = list_find_session(&g_clients, task.sender_session);

            if (sender != NULL && !sender->dead) {
                char buf[TEXT_LEN];
                int off;
                client_node_t *p;

                off = snprintf(buf, sizeof(buf), "在线用户（%d 人）: ", g_clients.count);
                for (p = g_clients.head; p != NULL; p = p->next) {
                    if (p->dead)
                        continue;
                    if (off >= (int)sizeof(buf) - NAME_LEN)
                        break;
                    off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s ", p->name);
                }
                {
                    chat_msg_t ack;

                    memset(&ack, 0, sizeof(ack));
                    ack.type = MSG_LIST_ACK;
                    snprintf(ack.from, NAME_LEN, "server");
                    snprintf(ack.text, TEXT_LEN, "%s", buf);
                    if (safe_send(sender->fd, &ack) < 0)
                        mark_dead_locked(sender, "列表发送失败");
                }
            }
        }

        pthread_mutex_unlock(&g_mutex);

        /* 聊天内容同时写入 logs/chat-YYYYMMDD.log，并累计消息数用于统计 */
        if (task.type == MSG_GROUP) {
            chat_log("[群聊] %s: %s", task.from, task.text);
            stats_note_msg();
        } else if (task.type == MSG_PRIVATE) {
            chat_log("[私聊] %s -> %s: %s", task.from, task.to, task.text);
            stats_note_msg();
        }
    }

    return NULL;
}

/* ---------------- 心跳检测线程 ---------------- */

static void *heartbeat_thread(void *arg)
{
    (void)arg;

    while (1) {
        int s;
        int online_now;
        time_t now;
        client_node_t *p;

        /* 分秒睡眠，便于及时响应退出请求（信号由本线程转成框架的退出请求） */
        for (s = 0; s < g_cfg.scan_interval; s++) {
            sleep(1);

            if (g_signal_exit) {
                log_info("收到退出信号，通知 main_core 结束功能进程");
                server_flag_exit(CHILD_EXIT_NORMAL);
                return NULL;
            }
            if (g_signal_restart) {
                log_info("收到重启信号，通知 main_core 重启功能进程");
                server_flag_exit(CHILD_EXIT_RESTART);
                return NULL;
            }
            if (server_is_exiting())
                return NULL;
        }

        now = time(NULL);

        pthread_mutex_lock(&g_mutex);
        for (p = g_clients.head; p != NULL; p = p->next) {
            if (p->dead)
                continue;
            if (now - p->last_active <= g_cfg.client_timeout)
                continue;

            log_info("用户 %s 已 %ld 秒无数据，判定心跳超时并断开", p->name,
                     (long)(now - p->last_active));
            p->dead = 1;
            shutdown(p->fd, SHUT_RDWR); /* 该用户处理线程会摘除节点并广播离开 */
        }
        online_now = g_clients.count;
        pthread_mutex_unlock(&g_mutex);

        /* 定期把在线人数写入 data/stats.txt 与 /dev/chatstat（无驱动时自动降级） */
        stats_write(online_now);
        driver_report(online_now);
    }

    return NULL;
}

/* ---------------- 管理命令线程 ---------------- */

static void *console_thread(void *arg)
{
    char line[64];

    (void)arg;

    while (fgets(line, sizeof(line), stdin) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';

        if (strcmp(line, "restart") == 0) {
            log_info("收到管理命令 restart，功能进程准备重启");
            server_flag_exit(CHILD_EXIT_RESTART);
            break;
        } else if (strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            log_info("收到管理命令 quit，聊天服务器准备关闭");
            server_flag_exit(CHILD_EXIT_NORMAL);
            break;
        } else if (strcmp(line, "help") == 0) {
            printf("管理命令: restart 重启功能进程 / quit 关闭服务器 / help 帮助\n");
            fflush(stdout);
        } else if (line[0] != '\0') {
            printf("未知命令，输入 help 查看说明\n");
            fflush(stdout);
        }
    }

    return NULL;
}

/* ---------------- 功能子进程 ---------------- */

int server_ipc_init(void)
{
    struct sigaction sa;
    pthread_t ctid;
    int on = 1;
    struct sockaddr_in addr;

    /*
     * 退出同步：把课程框架的 s_syn_ctrl 绑定到本模块的互斥锁、条件变量和
     * 退出标志上，console 线程经 server_flag_exit() → sys_quit() 唤醒 main_core。
     */
    thread_syn_init(&g_mutex, &g_cond, &g_exit_flag);

    g_child_pid = getpid();

    /* 客户端异常断开时写操作会触发 SIGPIPE，忽略它，让 send 返回 -1 */
    signal(SIGPIPE, SIG_IGN);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL); /* 重启请求 */

    /* 初始化：在线链表、退出标志 */
    list_init(&g_clients);
    g_exit_flag = 0;
    g_child_ret = CHILD_EXIT_NORMAL;
    g_next_session = 1;
    g_active_clients = 0;
    g_signal_exit = 0;
    g_signal_restart = 0;

    /* 准备上传文件保存目录 */
    if (mkdir(g_cfg.upload_dir, 0755) != 0 && errno != EEXIST)
        log_info("警告：创建上传目录 %s 失败: %s", g_cfg.upload_dir, strerror(errno));

    /* 初始化账号数据库（SQLite3）与可选的字符设备上报 */
    storage_init();
    driver_init();
    log_info("账号数据库 %s 已就绪，字符设备 %s %s", USER_DB, CHATSTAT_DEV,
             "已连接（未加载驱动时自动降级）");

    /* 初始化消息队列：互斥锁 + 条件变量 + 信号量 */
    if (queue_init(&g_queue, g_cfg.queue_capacity) != 0) {
        log_info("初始化消息队列失败");
        return -1;
    }
    g_queue_ready = 1;
    log_info("消息队列初始化完成，容量 %d（信号量统计空槽位）", g_cfg.queue_capacity);

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) {
        log_info("创建监听套接字失败: %s", strerror(errno));
        goto fail;
    }

    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    /*
     * 端口冲突时自动向后寻找可用端口：从配置端口开始最多尝试 20 个，
     * 成功后把实际端口回写到 g_cfg.port，日志里打印出来供客户端连接。
     */
    {
        int try_port;
        int bound = 0;

        for (try_port = g_cfg.port; try_port < g_cfg.port + 20 && try_port < 65536;
             try_port++) {
            addr.sin_port = htons((uint16_t)try_port);
            if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                if (try_port != g_cfg.port)
                    log_info("端口 %d 已被占用，自动改用 %d", g_cfg.port, try_port);
                g_cfg.port = try_port;
                bound = 1;
                break;
            }
            if (errno != EADDRINUSE) {
                log_info("bind 端口 %d 失败: %s", try_port, strerror(errno));
                goto fail;
            }
        }
        if (!bound) {
            log_info("从 %d 开始连续 20 个端口都被占用，启动失败", g_cfg.port);
            goto fail;
        }
    }

    if (listen(g_listen_fd, BACKLOG) < 0) {
        log_info("listen 失败: %s", strerror(errno));
        goto fail;
    }

    log_info("聊天服务器已启动，监听 0.0.0.0:%d，最大在线 %d 人（功能进程 pid=%d）",
             g_cfg.port, g_cfg.max_clients, getpid());
    log_info("输入 restart 重启功能进程，输入 quit 关闭服务器");

    if (pthread_create(&ctid, NULL, console_thread, NULL) == 0)
        pthread_detach(ctid);

    /* 其余功能线程由 main_core 通过 thread_create() 按线程矩阵统一创建 */
    return 0;

fail:
    return -1;
}

/* ---------------- 功能进程收尾：由 main_core.c 调用 ---------------- */

void server_ipc_stop(void)
{
    log_info("开始关闭聊天服务器...");

    /* 1. 停止消息队列，唤醒阻塞在 queue_pop 的转发线程 */
    if (g_queue_ready)
        queue_stop(&g_queue);

    /* 2. 关闭监听套接字，唤醒阻塞在 accept 的监听线程 */
    if (g_listen_fd >= 0)
        shutdown(g_listen_fd, SHUT_RDWR);
}

void server_ipc_fini(void)
{
    /* 3. 通知所有在线用户并断开，清空在线链表 */
    pthread_mutex_lock(&g_mutex);
    {
        chat_msg_t bye;
        client_node_t *p;

        memset(&bye, 0, sizeof(bye));
        bye.type = MSG_SYSTEM;
        snprintf(bye.text, TEXT_LEN, "服务器正在关闭，连接即将断开");

        for (p = g_clients.head; p != NULL; p = p->next) {
            if (p->dead)
                continue;
            safe_send(p->fd, &bye);
            p->dead = 1;
            shutdown(p->fd, SHUT_RDWR);
        }
        list_clear(&g_clients);
    }
    pthread_mutex_unlock(&g_mutex);

    /* 4. 等待所有客户端处理线程收尾（最多 5 秒） */
    {
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;
        pthread_mutex_lock(&g_mutex);
        while (g_active_clients > 0) {
            if (pthread_cond_timedwait(&g_client_cond, &g_mutex, &ts) == ETIMEDOUT)
                break;
        }
        pthread_mutex_unlock(&g_mutex);
    }

    /* 5. 释放队列与监听套接字 */
    if (g_queue_ready) {
        queue_destroy(&g_queue);
        g_queue_ready = 0;
    }
    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
    }

    /* 6. 关闭字符设备上报与统计文件 */
    driver_close();

    log_info("功能进程退出，返回值 %d（%d 表示请求主进程重启）", g_child_ret, CHILD_EXIT_RESTART);
}

int server_ipc_exit_code(void)
{
    return g_child_ret;
}

/* ---------------- 线程矩阵入口（供 thread_map.c 使用） ---------------- */

void *srv_thread_listen(void *arg)
{
    return listen_thread(arg);
}

void *srv_thread_forward(void *arg)
{
    return forward_thread(arg);
}

void *srv_thread_heartbeat(void *arg)
{
    return heartbeat_thread(arg);
}

/* ---------------- 主进程：fork + 守护 ---------------- */

int server_start(const char *conf_path)
{
    pid_t pid;
    int loaded;

    config_defaults(&g_cfg);
    loaded = (config_load(conf_path, &g_cfg) == 0);

    if (log_init(g_cfg.log_file) != 0)
        fprintf(stderr, "警告：无法打开日志文件 %s，日志只输出到终端\n", g_cfg.log_file);

    if (loaded)
        log_info("已加载配置文件 %s（端口 %d，最大在线 %d，队列容量 %d，心跳 %ds/超时 %ds，上传目录 %s，文件上限 %ld 字节）",
                 conf_path, g_cfg.port, g_cfg.max_clients, g_cfg.queue_capacity,
                 g_cfg.heartbeat_interval, g_cfg.client_timeout, g_cfg.upload_dir,
                 g_cfg.max_file_size);
    else
        log_info("未找到配置文件 %s，使用默认配置（端口 %d，最大在线 %d）",
                 conf_path != NULL ? conf_path : "", g_cfg.port, g_cfg.max_clients);

    log_info("主进程启动 (pid=%d)", getpid());

    pid = fork();
    if (pid < 0) {
        log_info("fork 失败: %s", strerror(errno));
        log_close();
        return 1;
    }
    if (pid == 0)
        exit(main_core()); /* 功能子进程：走课程框架的 main_core 流程 */

    /* 父进程只做守护：把 SIGINT/SIGTERM/SIGUSR2 转发给功能子进程 */
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_parent_signal);
    signal(SIGTERM, on_parent_signal);
    signal(SIGUSR2, on_parent_signal);
    g_child_pid = pid;

    while (1) {
        int status = 0;
        pid_t r = waitpid(pid, &status, 0);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            log_info("waitpid 失败: %s", strerror(errno));
            log_close();
            return 1;
        }

        if (WIFEXITED(status)) {
            int code = WEXITSTATUS(status);

            if (code != CHILD_EXIT_RESTART) {
                log_info("功能进程正常退出（返回值 %d），主进程结束", code);
                break;
            }
            log_info("功能进程请求重启，主进程重新拉起");
        } else if (WIFSIGNALED(status)) {
            log_info("功能进程被信号 %d 终止，主进程自动重启", WTERMSIG(status));
        } else {
            break;
        }

        pid = fork();
        if (pid < 0) {
            log_info("重启时 fork 失败: %s", strerror(errno));
            log_close();
            return 1;
        }
        if (pid == 0)
            exit(main_core());
        g_child_pid = pid;
    }

    log_close();
    return 0;
}
