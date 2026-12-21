/*
 * chat.h  —— 多人聊天室公共定义
 *
 * 服务器：主进程 fork 守护子进程，子进程内多线程（监听 + 客户端处理 + 心跳）
 * 客户端：连接服务器，收线程 + 心跳线程 + 主线程处理键盘输入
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
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_PORT 8888 /* 默认监听端口 */
#define MAX_CLIENTS 64   /* 最大同时在线人数 */
#define NAME_LEN 32      /* 昵称最大长度（含 '\0'） */
#define TEXT_LEN 1024    /* 消息正文最大长度（含 '\0'） */
#define PASS_LEN 64      /* 密码最大长度（含 '\0'） */

/* 数据目录与文件名（相对于服务器工作目录） */
#define DATA_DIR "data"     /* 账号、统计信息 */
#define LOG_DIR "logs"      /* 聊天记录 */
#define USER_DB "data/chat.db"        /* SQLite3 数据库：保存账号信息 */
#define STATS_FILE "data/stats.txt"   /* 在线人数、消息总数、运行时长 */
#define CHATSTAT_DEV "/dev/chatstat"  /* 字符设备驱动节点（可选） */


/* 功能子进程的返回值，主进程据此决定“重启”还是“整体退出” */
#define CHILD_EXIT_NORMAL 0   /* 正常退出，主进程结束 */
#define CHILD_EXIT_RESTART 100 /* 请求重启，主进程重新 fork 功能进程 */

/* 心跳相关：客户端每 HEARTBEAT_INTERVAL 秒发一次，服务器超过 CLIENT_TIMEOUT 秒未收到即断开 */
#define HEARTBEAT_INTERVAL 15
#define CLIENT_TIMEOUT 60
#define SCAN_INTERVAL 5 /* 服务器心跳线程的扫描间隔（秒） */

/* 消息类型 */
typedef enum {
    MSG_LOGIN = 1,  /* 客户端 -> 服务器：登录，昵称放在 from 中 */
    MSG_LOGIN_ACK,  /* 服务器 -> 客户端：登录成功 */
    MSG_GROUP,      /* 群聊消息 */
    MSG_PRIVATE,    /* 私聊消息，目标昵称放在 to 中 */
    MSG_LIST,       /* 客户端 -> 服务器：请求在线用户列表 */
    MSG_LIST_ACK,   /* 服务器 -> 客户端：在线用户列表 */
    MSG_SYSTEM,     /* 服务器 -> 客户端：系统通知（上下线、错误提示等） */
    MSG_HEARTBEAT,  /* 心跳包 */
    MSG_LOGOUT,     /* 客户端 -> 服务器：退出登录 */
    MSG_PASSWD,     /* 客户端 -> 服务器：修改密码，text 放 "旧密码 新密码" */
    MSG_REG,        /* 客户端 -> 服务器：注册账号，from=用户名，text=密码 */
    MSG_REG_ACK     /* 服务器 -> 客户端：注册结果 */
} msg_type_t;

/* 统一的消息结构体：所有通信都收发该结构体 */
typedef struct {
    int type;            /* 消息类型 msg_type_t */
    char from[NAME_LEN]; /* 发送者昵称 */
    char to[NAME_LEN];   /* 私聊目标昵称，群聊时为空 */
    char text[TEXT_LEN]; /* 消息正文 */
} chat_msg_t;

/* 在线用户节点（服务器端固定数组，online == 1 表示该槽位被占用） */
typedef struct {
    int fd;                 /* 与该客户端通信的套接字 */
    int online;             /* 1：在线；0：空槽位 */
    int session;            /* 会话号，防止槽位复用导致的误操作 */
    char name[NAME_LEN];    /* 昵称 */
    char ip[INET_ADDRSTRLEN]; /* 客户端 IP */
    int port;               /* 客户端端口 */
    time_t last_active;     /* 最后一次收到数据的时间，用于心跳检测 */
} client_node_t;

/*
 * 完整收发一个 chat_msg_t。
 * 返回：1 成功；0 对端已关闭；-1 出错。
 * 之所以要循环收发，是因为 TCP 是字节流，一次 send/recv 可能只传一部分。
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

/* server.c 提供的入口：主进程（fork + 守护 + 重启） */
int server_start(void);

/* client.c 提供的入口 */
int client_start(const char *ip, int port);

#endif /* CHAT_H */
