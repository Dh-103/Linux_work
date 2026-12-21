/*
 * client.c —— 多人聊天室客户端
 *
 * 三个执行流：
 *   主线程     ：读取键盘输入，解析命令并发送
 *   接收线程   ：不断 recv 服务器发来的消息并打印
 *   心跳线程   ：定时发送心跳包，让服务器知道本客户端仍然存活
 */

#include "chat.h"

static volatile sig_atomic_t g_stop = 0;

/* 去掉首尾空白字符和换行 */
static void trim(char *s)
{
    char *p = s;
    size_t n;

    while (*p == ' ' || *p == '\t')
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);

    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' ||
                     s[n - 1] == '\n'))
        s[--n] = '\0';
}

static void print_help(void)
{
    printf("\n=============== 命令说明 ===============\n");
    printf("  直接输入文字        发送群聊消息\n");
    printf("  /to 昵称 消息        发送私聊消息\n");
    printf("  /passwd 旧 新        修改密码\n");
    printf("  /list               查看在线用户\n");
    printf("  /help               显示本帮助\n");
    printf("  /quit               退出聊天室\n");
    printf("========================================\n\n");
}

/* 接收线程：打印服务器发来的所有消息 */
static void *recv_thread(void *arg)
{
    int fd = *(int *)arg;
    chat_msg_t msg;

    free(arg);

    while (1) {
        int r = msg_recv(fd, &msg);

        if (r <= 0) {
            printf("\n[系统] 与服务器的连接已断开，客户端退出\n");
            fflush(stdout);
            exit(0); /* 服务器关闭或网络中断，直接结束客户端 */
        }

        switch (msg.type) {
        case MSG_LOGIN_ACK:
            printf("\n[系统] %s\n", msg.text);
            break;
        case MSG_SYSTEM:
            printf("\n[系统] %s\n", msg.text);
            break;
        case MSG_GROUP:
            printf("\n[群聊] %s: %s\n", msg.from, msg.text);
            break;
        case MSG_PRIVATE:
            printf("\n[私聊] %s: %s\n", msg.from, msg.text);
            break;
        case MSG_LIST_ACK:
            printf("\n%s\n", msg.text);
            break;
        default:
            break;
        }

        fflush(stdout);
        printf("> ");
        fflush(stdout);
    }

    return NULL;
}

/* 心跳线程：定时发送心跳包 */
static void *heartbeat_thread(void *arg)
{
    int fd = *(int *)arg;
    chat_msg_t msg;

    free(arg);
    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_HEARTBEAT;

    while (!g_stop) {
        int i;

        for (i = 0; i < HEARTBEAT_INTERVAL; i++) {
            sleep(1);
            if (g_stop)
                return NULL;
        }
        if (msg_send(fd, &msg) < 0)
            return NULL;
    }

    return NULL;
}

int client_start(const char *ip, int port)
{
    struct sockaddr_in srv;
    char name[NAME_LEN];
    char pass[PASS_LEN];
    char line[TEXT_LEN];
    chat_msg_t msg;
    pthread_t tid;
    int *pfd;
    int fd;

    signal(SIGPIPE, SIG_IGN); /* 服务器断开后写入会触发 SIGPIPE，忽略即可 */

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &srv.sin_addr) != 1) {
        fprintf(stderr, "服务器地址不合法: %s\n", ip);
        close(fd);
        return -1;
    }

    /*
     * 需求（七）：客户端主动绑定本地端口 0，由内核自动选择一个
     * 未被占用的端口作为源端口，并打印出来。
     */
    {
        struct sockaddr_in local;
        socklen_t llen = sizeof(local);

        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = 0;
        if (bind(fd, (struct sockaddr *)&local, sizeof(local)) == 0 &&
            getsockname(fd, (struct sockaddr *)&local, &llen) == 0) {
            printf("本机自动分配的源端口: %u\n",
                   (unsigned)ntohs(local.sin_port));
        }
    }

    if (connect(fd, (struct sockaddr *)&srv, sizeof(srv)) < 0) {
        perror("connect");
        fprintf(stderr, "无法连接服务器 %s:%d\n", ip, port);
        close(fd);
        return -1;
    }

    printf("已连接服务器 %s:%d\n", ip, port);

    /* 需求（二）：进入聊天室前先选择登录还是注册新账号 */
    for (;;) {
        char choice[16];

        printf("请选择：1-登录  2-注册新账号\n> ");
        fflush(stdout);
        if (fgets(choice, sizeof(choice), stdin) == NULL) {
            close(fd);
            return -1;
        }
        trim(choice);

        if (strcmp(choice, "1") == 0)
            break;

        if (strcmp(choice, "2") == 0) {
            chat_msg_t rmsg;
            chat_msg_t rack;

            printf("注册用户名（不超过 %d 个字符，不含空格）: ", NAME_LEN - 1);
            fflush(stdout);
            if (fgets(name, sizeof(name), stdin) == NULL) {
                close(fd);
                return -1;
            }
            trim(name);

            printf("设置密码（不超过 %d 个字符）: ", PASS_LEN - 1);
            fflush(stdout);
            if (fgets(pass, sizeof(pass), stdin) == NULL) {
                close(fd);
                return -1;
            }
            trim(pass);

            memset(&rmsg, 0, sizeof(rmsg));
            rmsg.type = MSG_REG;
            snprintf(rmsg.from, NAME_LEN, "%s", name);
            snprintf(rmsg.text, TEXT_LEN, "%s", pass);

            if (msg_send(fd, &rmsg) < 0) {
                printf("注册请求发送失败\n");
                close(fd);
                return -1;
            }

            memset(&rack, 0, sizeof(rack));
            if (msg_recv(fd, &rack) <= 0) {
                printf("注册失败：服务器无响应\n");
                close(fd);
                return -1;
            }
            printf("[系统] %s\n", rack.text);
            break;  /* 注册完成后进入登录流程 */
        }

        printf("请输入 1 或 2\n");
    }

    /* 输入昵称并登录（账号必须已注册） */
    while (1) {
        printf("请输入昵称（不超过 %d 个字符，不含空格）: ", NAME_LEN - 1);
        fflush(stdout);

        if (fgets(name, sizeof(name), stdin) == NULL) {
            close(fd);
            return -1;
        }
        trim(name);
        if (name[0] != '\0')
            break;
        printf("昵称不能为空\n");
    }

    /* 输入密码：登录时放在 msg.text 中发给服务器 */
    while (1) {
        printf("请输入密码（不超过 %d 个字符）: ", PASS_LEN - 1);
        fflush(stdout);

        if (fgets(pass, sizeof(pass), stdin) == NULL) {
            close(fd);
            return -1;
        }
        trim(pass);
        if (pass[0] != '\0')
            break;
        printf("密码不能为空\n");
    }

    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_LOGIN;
    snprintf(msg.from, NAME_LEN, "%s", name);
    snprintf(msg.text, TEXT_LEN, "%s", pass);
    if (msg_send(fd, &msg) < 0) {
        printf("登录请求发送失败\n");
        close(fd);
        return -1;
    }

    /* 等待登录回执 */
    memset(&msg, 0, sizeof(msg));
    if (msg_recv(fd, &msg) <= 0) {
        printf("登录失败：服务器无响应\n");
        close(fd);
        return -1;
    }
    if (msg.type != MSG_LOGIN_ACK) {
        printf("登录失败：%s\n", msg.text);
        close(fd);
        return -1;
    }
    printf("[系统] %s\n", msg.text);

    print_help();

    /* 启动接收线程与心跳线程 */
    pfd = (int *)malloc(sizeof(int));
    if (pfd != NULL) {
        *pfd = fd;
        if (pthread_create(&tid, NULL, recv_thread, pfd) != 0) {
            free(pfd);
            close(fd);
            return -1;
        }
        pthread_detach(tid);
    }

    pfd = (int *)malloc(sizeof(int));
    if (pfd != NULL) {
        *pfd = fd;
        if (pthread_create(&tid, NULL, heartbeat_thread, pfd) == 0)
            pthread_detach(tid);
        else
            free(pfd);
    }

    /* 主线程：处理键盘输入 */
    while (1) {
        printf("> ");
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL)
            break; /* Ctrl+D */

        trim(line);
        if (line[0] == '\0')
            continue;

        if (strcmp(line, "/quit") == 0 || strcmp(line, "/exit") == 0) {
            memset(&msg, 0, sizeof(msg));
            msg.type = MSG_LOGOUT;
            snprintf(msg.from, NAME_LEN, "%s", name);
            msg_send(fd, &msg);
            break;
        }

        if (strcmp(line, "/help") == 0) {
            print_help();
            continue;
        }

        if (strcmp(line, "/list") == 0) {
            memset(&msg, 0, sizeof(msg));
            msg.type = MSG_LIST;
            snprintf(msg.from, NAME_LEN, "%s", name);
            msg_send(fd, &msg);
            continue;
        }

        if (strncmp(line, "/to ", 4) == 0) {
            char *target = line + 4;
            char *text = strchr(target, ' ');

            if (text == NULL) {
                printf("用法: /to 昵称 消息内容\n");
                continue;
            }
            *text++ = '\0';
            trim(target);
            trim(text);

            if (target[0] == '\0' || text[0] == '\0') {
                printf("用法: /to 昵称 消息内容\n");
                continue;
            }

            memset(&msg, 0, sizeof(msg));
            msg.type = MSG_PRIVATE;
            snprintf(msg.from, NAME_LEN, "%s", name);
            snprintf(msg.to, NAME_LEN, "%s", target);
            snprintf(msg.text, TEXT_LEN, "%s", text);
            if (msg_send(fd, &msg) < 0) {
                printf("[系统] 消息发送失败，连接可能已断开\n");
                break;
            }
            continue;
        }

        if (strncmp(line, "/passwd ", 8) == 0) {
            char *oldp = line + 8;
            char *newp = strchr(oldp, ' ');

            if (newp == NULL) {
                printf("用法: /passwd 旧密码 新密码\n");
                continue;
            }
            *newp++ = '\0';
            trim(oldp);
            trim(newp);

            if (oldp[0] == '\0' || newp[0] == '\0') {
                printf("用法: /passwd 旧密码 新密码\n");
                continue;
            }

            memset(&msg, 0, sizeof(msg));
            msg.type = MSG_PASSWD;
            snprintf(msg.from, NAME_LEN, "%s", name);
            snprintf(msg.text, TEXT_LEN, "%s %s", oldp, newp);
            if (msg_send(fd, &msg) < 0) {
                printf("[系统] 修改密码请求发送失败，连接可能已断开\n");
                break;
            }
            continue;
        }

        if (line[0] == '/') {
            printf("未知命令，输入 /help 查看帮助\n");
            continue;
        }

        /* 普通文字：群聊 */
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_GROUP;
        snprintf(msg.from, NAME_LEN, "%s", name);
        snprintf(msg.text, TEXT_LEN, "%s", line);
        if (msg_send(fd, &msg) < 0) {
            printf("[系统] 消息发送失败，连接可能已断开\n");
            break;
        }
    }

    g_stop = 1;
    shutdown(fd, SHUT_RDWR); /* 唤醒可能阻塞在 recv 的接收线程 */
    close(fd);
    printf("已退出聊天室\n");

    return 0;
}

int main(int argc, char *argv[])
{
    const char *ip = "127.0.0.1";
    int port = SERVER_PORT;

    if (argc > 1)
        ip = argv[1];
    if (argc > 2)
        port = atoi(argv[2]);

    return client_start(ip, port) == 0 ? 0 : 1;
}
