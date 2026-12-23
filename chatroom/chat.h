/*
 * chat.h —— 多人聊天室系统公共定义
 *
 * 系统由以下源码组成（进程/线程框架与课程实验一致）：
 *   main.c      程序入口，分发 server / client 子命令（最终只生成一个可执行文件 chatroom）
 *   main_core.c 功能子进程主体：init → thread_create → thread_syn_wait → thread_wait
 *   thread_map.c 线程矩阵 g_mapTh2Hnd[] 与 thread_syn_* 同步封装
 *   config.c    读取服务器配置文件
 *   log.c       线程安全的日志（终端 + 日志文件）
 *   list.c      在线用户链表
 *   queue.c     消息队列（互斥锁 + 条件变量 + 信号量）
 *   storage.c   SQLite3 账号库、聊天日志、统计与字符设备上报
 *   server.c    服务器：主进程 fork 守护 + 功能子进程多线程
 *   client.c    客户端：连接、收线程、心跳线程、命令解析
 */

#ifndef CHAT_H
#define CHAT_H

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_PORT 8888  /* 默认监听端口 */
#define DEFAULT_MAX_CLIENTS 64 /* 默认最大在线人数 */
#define DEFAULT_QUEUE_CAP 256  /* 默认消息队列容量 */
#define NAME_LEN 32       /* 昵称长度（含 '\0'） */
#define TEXT_LEN 1024     /* 消息正文长度（含 '\0'） */
#define PATH_LEN 256      /* 文件路径长度 */
#define FILE_NAME_LEN 128 /* 文件名长度（含 '\0'） */
#define FILE_CHUNK_LEN TEXT_LEN /* 文件数据块最大长度（复用 text 缓冲区存放二进制数据） */
#define PASS_LEN 64       /* 密码长度（含 '\0'） */

/* 账号数据库、日志与统计文件的路径（相对于服务器工作目录） */
#define DATA_DIR "data"               /* 账号数据库目录 */
#define LOG_DIR "logs"                /* 聊天记录目录 */
#define USER_DB "data/chat.db"        /* SQLite3 数据库：保存账号信息 */
#define STATS_FILE "data/stats.txt"   /* 在线人数、消息总数、运行时长 */
#define CHATSTAT_DEV "/dev/chatstat"  /* 字符设备驱动节点（可选，打不开时自动降级） */

/* 功能子进程的返回值：主进程据此决定“重启”还是“整体退出” */
#define CHILD_EXIT_NORMAL 0    /* 正常退出，主进程结束 */
#define CHILD_EXIT_RESTART 100 /* 请求重启，主进程重新 fork 功能进程 */

/* 消息类型 */
typedef enum {
    MSG_LOGIN = 1,    /* 客户端 -> 服务器：登录，昵称在 from，密码在 text */
    MSG_LOGIN_ACK,    /* 服务器 -> 客户端：登录成功 */
    MSG_GROUP,        /* 群聊消息 */
    MSG_PRIVATE,      /* 私聊消息，目标昵称放在 to 中 */
    MSG_PRIVATE_ECHO, /* 服务器 -> 发送者：私聊回显 */
    MSG_LIST,         /* 客户端 -> 服务器：请求在线用户列表 */
    MSG_LIST_ACK,     /* 服务器 -> 客户端：在线用户列表 */
    MSG_SYSTEM,       /* 服务器 -> 客户端：系统通知 */
    MSG_HEARTBEAT,    /* 心跳包 */
    MSG_FILE_META,    /* 文件元信息：客户端->服务器上传；服务器->客户端下载 */
    MSG_FILE_READY,   /* 服务器 -> 客户端：允许开始发送文件数据 */
    MSG_FILE_DATA,    /* 文件数据块，text 中存放二进制数据 */
    MSG_FILE_END,     /* 文件数据发送结束 */
    MSG_FILE_ACK,     /* 服务器 -> 客户端：上传完成确认 */
    MSG_FILE_REJECT,  /* 服务器 -> 客户端：上传被拒绝及原因 */
    MSG_FILE_GET,     /* 客户端 -> 服务器：请求下载服务器上的文件 */
    MSG_FILE_NOTIFY,  /* 服务器 -> 客户端：文件上传/接收通知 */
    MSG_LOGOUT,       /* 客户端 -> 服务器：退出登录 */
    MSG_REG,          /* 客户端 -> 服务器：注册账号，from=用户名，text=密码 */
    MSG_REG_ACK       /* 服务器 -> 客户端：注册成功回执 */
} msg_type_t;

/* 统一的消息结构体：所有通信都收发该结构体 */
typedef struct {
    int type;            /* 消息类型 msg_type_t */
    char from[NAME_LEN]; /* 发送者昵称 */
    char to[NAME_LEN];   /* 私聊/定向文件目标昵称，群发时为空 */
    char text[TEXT_LEN]; /* 文本消息正文；文件数据帧中存放二进制块 */
    char file_name[FILE_NAME_LEN]; /* 文件名（不含路径） */
    int file_size;       /* 文件总大小（字节） */
    int chunk_seq;       /* 文件数据块序号，从 0 开始 */
    int chunk_len;       /* 当前数据块有效字节数 */
} chat_msg_t;

/*
 * 从路径中提取安全的文件名（不含目录），拒绝空名、"."、".." 及控制字符。
 * 返回：0 成功；-1 非法或超长。
 */
static inline int safe_basename(const char *in, char *out, size_t outsz)
{
    const char *base;
    const char *p;
    size_t len;

    if (in == NULL || out == NULL || outsz == 0)
        return -1;
    if (in[0] == '\0')
        return -1;

    base = in;
    for (p = in; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\')
            base = p + 1;
    }
    if (base[0] == '\0')
        return -1;
    if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
        return -1;

    len = strlen(base);
    if (len >= outsz)
        return -1;

    for (p = base; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c == 127)
            return -1;
    }

    memcpy(out, base, len + 1);
    return 0;
}

/*
 * 完整收发一个 chat_msg_t。
 * 返回：1 成功（仅 msg_recv）；0 对端已关闭；-1 出错。
 * TCP 是字节流，一次 send/recv 可能只传一部分，所以必须循环。
 */
static inline int msg_send(int fd, const chat_msg_t *msg)
{
    const char *p = (const char *)msg;
    size_t left = sizeof(*msg);

    while (left > 0) {
        ssize_t n = send(fd, p, left, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        left -= (size_t)n;
    }
    return 0;
}

static inline int msg_recv(int fd, chat_msg_t *msg)
{
    char *p = (char *)msg;
    size_t left = sizeof(*msg);

    while (left > 0) {
        ssize_t n = recv(fd, p, left, 0);
        if (n == 0)
            return 0;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        left -= (size_t)n;
    }
    return 1;
}

/* server.c：conf_path 为配置文件路径，不存在时使用默认配置 */
int server_start(const char *conf_path);

/* server.c 提供给 main_core.c 的功能进程生命周期函数 */
int server_ipc_init(void);      /* 初始化：返回 0 成功，-1 失败 */
void server_ipc_stop(void);     /* 唤醒阻塞在消息队列 / accept 上的线程 */
void server_ipc_fini(void);     /* 通知在线用户并释放资源 */
int server_ipc_exit_code(void); /* 功能进程退出码：0 正常结束，100 请求重启 */

/* client.c：连接服务器并交互 */
int client_start(const char *ip, int port);

#endif /* CHAT_H */
