/*
 * server.c —— 多人聊天室服务器
 *
 * 架构（与报告描述一致）：
 *   main()
 *     └── fork()
 *           ├── 父进程：waitpid 等待子进程，按返回值决定重启还是退出（守护）
 *           └── 子进程：功能进程
 *                 ├── 初始化（互斥锁、条件变量、在线用户表、监听套接字）
 *                 ├── 监听线程 listen_thread   ：accept + 为每个客户端创建处理线程
 *                 ├── 客户端线程 client_thread ：收消息、解析、转发
 *                 ├── 心跳线程 heartbeat_thread：摘除长时间无数据的连接
 *                 ├── 控制台线程 console_thread：restart / quit 管理命令
 *                 └── 主线程：条件变量等待退出请求，收尾后返回退出码
 */

#include "chat.h"
#include "storage.h"

#include <stdarg.h>
#include <sys/time.h>

#define BACKLOG 16 /* listen 的最大排队长度 */

/* ---------------- 全局数据 ---------------- */

static client_node_t g_clients[MAX_CLIENTS]; /* 在线用户表，受 g_mutex 保护 */
static int g_client_count = 0;               /* 当前在线人数 */
static int g_next_session = 1;               /* 会话号发生器 */

static int g_listen_fd = -1; /* 监听套接字 */
static int g_port = SERVER_PORT;
static int g_max_clients = MAX_CLIENTS;   /* 允许同时登录的最大账号数 */
static pid_t g_child_pid = -1; /* 功能子进程 pid，供主进程转发信号 */

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER; /* 保护在线用户表与退出标志 */
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;    /* 线程间退出通知 */
static int g_exit_flag = 0;                                 /* 1：功能进程准备退出 */
static int g_child_ret = CHILD_EXIT_NORMAL;                 /* 功能进程的退出码 */

/* 信号处理函数中只能改动这两个变量，真正的动作留给主线程 */
static volatile sig_atomic_t g_signal_exit = 0;
static volatile sig_atomic_t g_signal_restart = 0;

/* ---------------- 基础工具 ---------------- */

/* 带时间戳的日志，便于观察多进程/多线程的运行顺序 */
static void log_info(const char *fmt, ...)
{
    char text[512];
    char ts[16];
    time_t now = time(NULL);
    struct tm tm_now;
    va_list ap;

    localtime_r(&now, &tm_now);
    strftime(ts, sizeof(ts), "%H:%M:%S", &tm_now);

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    printf("[%s] %s\n", ts, text);
    fflush(stdout);
}

static void on_signal(int sig)
{
    if (sig == SIGUSR2)
        g_signal_restart = 1;
    else
        g_signal_exit = 1;
}

/* 主进程收到 SIGUSR2 时转给功能子进程，实现“外部触发重启” */
static void on_parent_signal(int sig)
{
    (void)sig;
    if (g_child_pid > 0)
        kill(g_child_pid, SIGUSR2);
}

/* 线程同步：设置退出标志并唤醒等待在条件变量上的主线程 */
static void thread_syn_flag_set(int ret)
{
    pthread_mutex_lock(&g_mutex);
    g_exit_flag = 1;
    g_child_ret = ret;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_mutex);
}

static int server_is_exiting(void)
{
    int v;

    pthread_mutex_lock(&g_mutex);
    v = g_exit_flag;
    pthread_mutex_unlock(&g_mutex);
    return v;
}

/* ---------------- 在线用户表（调用者必须已持有 g_mutex） ---------------- */

static int name_in_use_locked(const char *name)
{
    int i;

    for (i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].online && strcmp(g_clients[i].name, name) == 0)
            return 1;
    }
    return 0;
}

/* 按槽位号 + 会话号定位节点，避免槽位被新用户复用后误伤 */
static client_node_t *slot_by_session_locked(int idx, int session)
{
    if (idx < 0 || idx >= MAX_CLIENTS)
        return NULL;
    if (!g_clients[idx].online || g_clients[idx].session != session)
        return NULL;
    return &g_clients[idx];
}

/*
 * 广播消息。发送失败的客户端只做“标记离线 + shutdown”，
 * 套接字由它自己的处理线程负责 close，避免多线程同时 close 同一个 fd。
 */
static void send_to_all_locked(const chat_msg_t *msg, int except_fd)
{
    int i;

    for (i = 0; i < MAX_CLIENTS; i++) {
        client_node_t *c = &g_clients[i];

        if (!c->online || c->fd == except_fd)
            continue;

        if (msg_send(c->fd, msg) < 0) {
            log_info("向用户 %s 发送数据失败，标记其离线", c->name);
            c->online = 0;
            if (g_client_count > 0)
                g_client_count--;
            shutdown(c->fd, SHUT_RDWR); /* 唤醒对方处理线程的 recv，由它关闭 fd */
        }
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

/* ---------------- 监听线程 ---------------- */

typedef struct {
    int fd;
    struct sockaddr_in addr;
} client_arg_t;

static void client_unregister(int idx, int session, int fd, const char *name);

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

        /* 给写给该客户端的 send 加上超时，防止个别客户端卡住拖死整个服务器 */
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
    int idx = -1;
    int session = 0;
    int r;

    inet_ntop(AF_INET, &ca->addr.sin_addr, ip, sizeof(ip));
    port = ntohs(ca->addr.sin_port);
    free(ca);

    /*
     * 第一步：登录前的准备。
     * 客户端可以在登录之前先发注册请求（MSG_REG），服务器处理完注册后
     * 继续等待同一个连接上的登录消息（MSG_LOGIN）。
     */
    for (;;) {
        r = msg_recv(fd, &msg);
        if (r <= 0) {
            close(fd);
            return NULL;
        }

        if (msg.type == MSG_REG) {
            char errtext[256] = {0};
            chat_msg_t ack;

            memset(&ack, 0, sizeof(ack));
            snprintf(name, sizeof(name), "%s", msg.from);

            if (user_register(name, msg.text, errtext, sizeof(errtext)) == 0) {
                ack.type = MSG_REG_ACK;
                snprintf(ack.text, TEXT_LEN, "注册成功，请登录");
                log_info("新账号 %s 注册成功", name);
                chat_log("[注册] %s", name);
            } else {
                ack.type = MSG_SYSTEM;
                snprintf(ack.text, TEXT_LEN, "注册失败：%s", errtext);
                log_info("账号 %s 注册失败：%s", name, errtext);
            }
            msg_send(fd, &ack);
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
        msg_send(fd, &err);
        close(fd);
        return NULL;
    }

    /*
     * 账号校验：msg.text 中携带客户端输入的密码。
     * 账号必须已经注册过（由 MSG_REG 创建），密码必须正确。
     */
    {
        char errtext[256] = {0};

        if (user_login(name, msg.text, errtext, sizeof(errtext)) != 0) {
            chat_msg_t err;

            memset(&err, 0, sizeof(err));
            err.type = MSG_SYSTEM;
            snprintf(err.text, TEXT_LEN, "登录失败：%s", errtext);
            msg_send(fd, &err);
            log_info("登录被拒绝：%s（%s）", name, errtext);
            close(fd);
            return NULL;
        }
        stats_note_login();
        chat_log("[登录] %s (%s:%d)", name, ip, port);
    }

    /* 第二步：登记到在线用户表 */
    pthread_mutex_lock(&g_mutex);

    if (name_in_use_locked(name)) {
        pthread_mutex_unlock(&g_mutex);
        chat_msg_t err;

        memset(&err, 0, sizeof(err));
        err.type = MSG_SYSTEM;
        snprintf(err.text, TEXT_LEN, "昵称 %s 已被占用，请换一个", name);
        msg_send(fd, &err);
        close(fd);
        return NULL;
    }

    for (int i = 0; i < g_max_clients; i++) {
        if (!g_clients[i].online) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&g_mutex);
        chat_msg_t err;

        memset(&err, 0, sizeof(err));
        err.type = MSG_SYSTEM;
        snprintf(err.text, TEXT_LEN, "聊天室已满（最多 %d 人），请稍后再试", g_max_clients);
        msg_send(fd, &err);
        close(fd);
        return NULL;
    }

    {
        client_node_t *c = &g_clients[idx];

        memset(c, 0, sizeof(*c));
        c->fd = fd;
        c->online = 1;
        c->session = g_next_session++;
        c->last_active = time(NULL);
        snprintf(c->name, NAME_LEN, "%s", name);
        snprintf(c->ip, sizeof(c->ip), "%s", ip);
        c->port = port;
        g_client_count++;
        session = c->session;
    }

    log_info("用户 %s (%s:%d) 登录成功，当前在线 %d 人", name, ip, port, g_client_count);

    /* 登录回执 */
    {
        chat_msg_t ack;

        memset(&ack, 0, sizeof(ack));
        ack.type = MSG_LOGIN_ACK;
        snprintf(ack.from, NAME_LEN, "server");
        snprintf(ack.text, TEXT_LEN, "欢迎 %s 加入聊天室，当前在线 %d 人", name, g_client_count);
        msg_send(fd, &ack);
    }

    /* 广播上线通知（自己也会收到，方便确认） */
    {
        char notice[TEXT_LEN];

        snprintf(notice, sizeof(notice), "用户 %s 进入聊天室，当前在线 %d 人", name, g_client_count);
        notice_all_locked(notice);
    }

    pthread_mutex_unlock(&g_mutex);

    /* 第三步：消息循环 */
    while (1) {
        client_node_t *self;
        int quit;

        r = msg_recv(fd, &msg);
        if (r <= 0) {
            log_info("用户 %s 的连接已断开", name);
            break;
        }

        pthread_mutex_lock(&g_mutex);

        self = slot_by_session_locked(idx, session);
        if (self == NULL) {
            /* 已被心跳线程判定超时并摘除，直接收尾 */
            pthread_mutex_unlock(&g_mutex);
            break;
        }
        self->last_active = time(NULL); /* 收到任何消息都视为活跃 */

        if (msg.type == MSG_GROUP) {
            chat_msg_t out;

            memset(&out, 0, sizeof(out));
            out.type = MSG_GROUP;
            snprintf(out.from, NAME_LEN, "%s", name);
            snprintf(out.text, TEXT_LEN, "%s", msg.text);
            send_to_all_locked(&out, -1); /* 群聊：转发给所有在线用户（含发送者） */
            stats_note_msg();
            chat_log("[群聊] %s: %s", name, msg.text);
        } else if (msg.type == MSG_PRIVATE) {
            int i;
            int found = 0;

            for (i = 0; i < MAX_CLIENTS; i++) {
                client_node_t *t = &g_clients[i];

                if (!t->online || strcmp(t->name, msg.to) != 0)
                    continue;

                chat_msg_t out;

                memset(&out, 0, sizeof(out));
                out.type = MSG_PRIVATE;
                snprintf(out.from, NAME_LEN, "%s", name);
                snprintf(out.to, NAME_LEN, "%s", msg.to);
                snprintf(out.text, TEXT_LEN, "%s", msg.text);
                if (msg_send(t->fd, &out) < 0) {
                    log_info("私聊投递给 %s 失败，标记其离线", t->name);
                    t->online = 0;
                    if (g_client_count > 0)
                        g_client_count--;
                    shutdown(t->fd, SHUT_RDWR);
                }
                found = 1;
                break;
            }

            if (!found) {
                chat_msg_t err;

                memset(&err, 0, sizeof(err));
                err.type = MSG_SYSTEM;
                snprintf(err.text, TEXT_LEN, "用户 %s 不在线", msg.to);
                msg_send(fd, &err);
            }
            stats_note_msg();
            chat_log("[私聊] %s -> %s: %s", name, msg.to, msg.text);
        } else if (msg.type == MSG_LIST) {
            char buf[TEXT_LEN];
            int off;
            int i;

            off = snprintf(buf, sizeof(buf), "在线用户（%d 人）: ", g_client_count);
            for (i = 0; i < MAX_CLIENTS; i++) {
                if (!g_clients[i].online)
                    continue;
                if (off >= (int)sizeof(buf) - NAME_LEN)
                    break;
                off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s ", g_clients[i].name);
            }
            if (g_client_count == 0)
                snprintf(buf + off, sizeof(buf) - (size_t)off, "(无)");

            {
                chat_msg_t ack;

                memset(&ack, 0, sizeof(ack));
                ack.type = MSG_LIST_ACK;
                snprintf(ack.from, NAME_LEN, "server");
                snprintf(ack.text, TEXT_LEN, "%s", buf);
                msg_send(fd, &ack);
            }
        } else if (msg.type == MSG_HEARTBEAT) {
            /* 活跃时间已在上方刷新，无需其它处理 */
        } else if (msg.type == MSG_PASSWD) {
            /* text 内容为“旧密码 新密码”，由客户端组装 */
            char oldp[PASS_LEN] = {0};
            char newp[PASS_LEN] = {0};
            char errtext[256] = {0};
            chat_msg_t reply;

            memset(&reply, 0, sizeof(reply));
            reply.type = MSG_SYSTEM;

            if (sscanf(msg.text, "%63s %63s", oldp, newp) != 2) {
                snprintf(reply.text, TEXT_LEN, "用法：/passwd 旧密码 新密码");
                msg_send(fd, &reply);
            } else if (user_change_pass(name, oldp, newp, errtext, sizeof(errtext)) == 0) {
                snprintf(reply.text, TEXT_LEN, "密码修改成功");
                msg_send(fd, &reply);
                chat_log("[改密] %s", name);
            } else {
                snprintf(reply.text, TEXT_LEN, "修改失败：%s", errtext);
                msg_send(fd, &reply);
            }
        }

        quit = (msg.type == MSG_LOGOUT);
        pthread_mutex_unlock(&g_mutex);

        if (quit) {
            log_info("用户 %s 退出聊天室", name);
            break;
        }
    }

    client_unregister(idx, session, fd, name);
    return NULL;
}

/* 下线：从在线表中摘除并广播，最后关闭自己的套接字 */
static void client_unregister(int idx, int session, int fd, const char *name)
{
    int removed = 0;
    int left = 0;
    char notice[TEXT_LEN];
    client_node_t *c;

    pthread_mutex_lock(&g_mutex);
    c = slot_by_session_locked(idx, session);
    if (c != NULL) {
        c->online = 0;
        if (g_client_count > 0)
            g_client_count--;
        removed = 1;
        left = g_client_count;
        snprintf(notice, sizeof(notice), "用户 %s 离开聊天室，当前在线 %d 人", name, left);
        notice_all_locked(notice);
    }
    pthread_mutex_unlock(&g_mutex);

    close(fd); /* fd 只由本线程关闭 */

    if (removed) {
        chat_log("[下线] %s", name);
        log_info("用户 %s 已下线，当前在线 %d 人", name, left);
    }
}

/* ---------------- 心跳线程 ---------------- */

static void *heartbeat_thread(void *arg)
{
    (void)arg;

    while (1) {
        int s;
        time_t now;
        int i;
        int online_now = 0;

        for (s = 0; s < SCAN_INTERVAL; s++) {
            sleep(1);
            if (server_is_exiting())
                return NULL;
        }

        now = time(NULL);

        pthread_mutex_lock(&g_mutex);
        for (i = 0; i < MAX_CLIENTS; i++) {
            client_node_t *c = &g_clients[i];
            char name[NAME_LEN];
            char notice[TEXT_LEN];

            if (!c->online)
                continue;
            if (now - c->last_active <= CLIENT_TIMEOUT)
                continue;

            snprintf(name, sizeof(name), "%s", c->name);
            log_info("用户 %s 已 %ld 秒无数据，判定心跳超时并断开", name,
                     (long)(now - c->last_active));

            c->online = 0;
            if (g_client_count > 0)
                g_client_count--;
            shutdown(c->fd, SHUT_RDWR);

            snprintf(notice, sizeof(notice), "用户 %s 心跳超时，已被服务器断开，当前在线 %d 人",
                     name, g_client_count);
            notice_all_locked(notice);
        }
        online_now = g_client_count;
        pthread_mutex_unlock(&g_mutex);

        /* 周期性把统计落到文件，并上报给字符设备（未加载驱动时为空操作） */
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
            thread_syn_flag_set(CHILD_EXIT_RESTART);
            break;
        } else if (strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            log_info("收到管理命令 quit，聊天服务器准备关闭");
            thread_syn_flag_set(CHILD_EXIT_NORMAL);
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

static int child_process(void)
{
    struct sigaction sa;
    pthread_t ltid;
    pthread_t htid;
    pthread_t ctid;
    int hb_ok = 0;
    int on = 1;
    struct sockaddr_in addr;

    /* 客户端异常断开时写操作会触发 SIGPIPE，忽略它，让 send 返回 -1 */
    signal(SIGPIPE, SIG_IGN);

    g_child_pid = getpid();

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL); /* kill -USR2 可让功能进程重启 */

    /* 初始化：在线用户表、退出标志（互斥锁、条件变量为静态初始化） */
    memset(g_clients, 0, sizeof(g_clients));
    g_client_count = 0;
    g_exit_flag = 0;
    g_child_ret = CHILD_EXIT_NORMAL;

    /* 初始化文件持久化目录，并尝试打开可选字符设备 /dev/chatstat */
    storage_init();
    driver_init();

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) {
        log_info("创建监听套接字失败: %s", strerror(errno));
        return CHILD_EXIT_NORMAL;
    }

    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    /*
     * 需求（七）：端口被占用时自动向后寻找可用端口。
     * 从指定端口开始最多尝试 20 个，找到后把实际端口回写到 g_port，
     * 客户端用日志里打印的实际端口连接即可。
     */
    {
        int try_port;
        int bound = 0;

        for (try_port = g_port; try_port < g_port + 20 && try_port < 65536; try_port++) {
            addr.sin_port = htons((uint16_t)try_port);
            if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                if (try_port != g_port)
                    log_info("端口 %d 已被占用，自动改用 %d", g_port, try_port);
                g_port = try_port;
                bound = 1;
                break;
            }
            if (errno != EADDRINUSE) {
                log_info("bind 端口 %d 失败: %s", try_port, strerror(errno));
                close(g_listen_fd);
                return CHILD_EXIT_NORMAL;
            }
        }

        if (!bound) {
            log_info("从 %d 开始连续 20 个端口都被占用，启动失败", g_port);
            close(g_listen_fd);
            return CHILD_EXIT_NORMAL;
        }
    }

    if (listen(g_listen_fd, BACKLOG) < 0) {
        log_info("listen 失败: %s", strerror(errno));
        close(g_listen_fd);
        return CHILD_EXIT_NORMAL;
    }

    log_info("聊天服务器已启动，监听 0.0.0.0:%d（功能进程 pid=%d，最大在线 %d 人）",
             g_port, getpid(), g_max_clients);
    log_info("输入 restart 重启功能进程，输入 quit 关闭服务器");

    if (pthread_create(&ltid, NULL, listen_thread, NULL) != 0) {
        log_info("创建监听线程失败");
        close(g_listen_fd);
        return CHILD_EXIT_NORMAL;
    }
    if (pthread_create(&htid, NULL, heartbeat_thread, NULL) != 0) {
        log_info("创建心跳线程失败");
        hb_ok = 0;
        thread_syn_flag_set(CHILD_EXIT_NORMAL);
    } else {
        hb_ok = 1;
    }
    if (pthread_create(&ctid, NULL, console_thread, NULL) == 0)
        pthread_detach(ctid);

    /* 主线程：条件变量等待退出请求（带超时，顺带检查信号标志） */
    while (1) {
        struct timespec ts;
        int stop;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;

        pthread_mutex_lock(&g_mutex);
        if (!g_exit_flag && !g_signal_exit && !g_signal_restart)
            pthread_cond_timedwait(&g_cond, &g_mutex, &ts);
        stop = g_exit_flag || g_signal_exit || g_signal_restart;
        pthread_mutex_unlock(&g_mutex);

        if (stop)
            break;
    }

    if (g_signal_restart)
        thread_syn_flag_set(CHILD_EXIT_RESTART);
    else if (g_signal_exit)
        thread_syn_flag_set(CHILD_EXIT_NORMAL);

    log_info("开始关闭聊天服务器...");

    /* 通知所有在线用户并断开（套接字仍由各客户端线程关闭） */
    pthread_mutex_lock(&g_mutex);
    {
        chat_msg_t bye;
        int i;

        memset(&bye, 0, sizeof(bye));
        bye.type = MSG_SYSTEM;
        snprintf(bye.text, TEXT_LEN, "服务器正在关闭，连接即将断开");

        for (i = 0; i < MAX_CLIENTS; i++) {
            if (!g_clients[i].online)
                continue;
            msg_send(g_clients[i].fd, &bye);
            g_clients[i].online = 0;
            shutdown(g_clients[i].fd, SHUT_RDWR);
        }
        g_client_count = 0;
    }
    pthread_mutex_unlock(&g_mutex);

    shutdown(g_listen_fd, SHUT_RDWR); /* 唤醒阻塞在 accept 的监听线程 */
    pthread_join(ltid, NULL);
    if (hb_ok)
        pthread_join(htid, NULL);
    close(g_listen_fd);
    g_listen_fd = -1;

    stats_write(0);
    driver_close();

    log_info("功能进程退出，返回值 %d（%d 表示请求主进程重启）", g_child_ret, CHILD_EXIT_RESTART);
    return g_child_ret;
}

/* ---------------- 主进程：fork + 守护 ---------------- */

int server_start(void)
{
    pid_t pid;

    log_info("主进程启动 (pid=%d)", getpid());

    pid = fork();
    if (pid < 0) {
        log_info("fork 失败: %s", strerror(errno));
        return 1;
    }
    if (pid == 0)
        exit(child_process()); /* 功能子进程 */

    /* 父进程只做守护：终端信号交给子进程处理，自己等待子进程结束 */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGUSR2, on_parent_signal);
    g_child_pid = pid;

    while (1) {
        int status = 0;
        pid_t r = waitpid(pid, &status, 0);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            log_info("waitpid 失败: %s", strerror(errno));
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
            return 1;
        }
        if (pid == 0)
            exit(child_process());
        g_child_pid = pid;
    }

    return 0;
}

int main(int argc, char *argv[])
{
    if (argc > 1) {
        int p = atoi(argv[1]);

        if (p > 0 && p < 65536)
            g_port = p;
    }

    /* 需求（五）：最大同时在线账号数可以在命令行指定，不能超过数组容量 */
    if (argc > 2) {
        int m = atoi(argv[2]);

        if (m > 0 && m <= MAX_CLIENTS)
            g_max_clients = m;
    }

    return server_start();
}
