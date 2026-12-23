/*
 * client.c —— 多人聊天室客户端
 *
 * 三个执行流：
 *   主线程     ：读取键盘输入，解析命令并发送
 *   接收线程   ：不断 recv 服务器发来的消息并打印
 *   心跳线程   ：定时发送心跳包，让服务器知道本客户端仍然存活
 */

#include "chat.h"

#include <limits.h>

#define HEARTBEAT_SECONDS 15 /* 客户端心跳发送间隔（秒） */
#define DOWNLOAD_DIR "download" /* 下载文件保存目录（相对客户端当前目录） */

static volatile sig_atomic_t g_stop = 0;

/* 主线程与心跳线程都会向同一个套接字发送数据，用互斥锁保证帧不交错 */
static pthread_mutex_t g_send_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 上传握手状态：0 等待服务器允许，1 允许，-1 被拒绝 */
static pthread_mutex_t g_upload_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_upload_cond = PTHREAD_COND_INITIALIZER;
static int g_upload_state = 0;

/* 下载状态，仅接收线程访问 */
static FILE *g_dl_fp = NULL;
static char g_dl_part[PATH_LEN + FILE_NAME_LEN + 32];
static char g_dl_final[PATH_LEN + FILE_NAME_LEN + 32];
static long g_dl_expect = 0;
static long g_dl_got = 0;
static int g_dl_seq = 0;

static int client_send(int fd, const chat_msg_t *msg)
{
    int r;

    pthread_mutex_lock(&g_send_mutex);
    r = msg_send(fd, msg);
    pthread_mutex_unlock(&g_send_mutex);
    return r;
}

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
    printf("  直接输入文字            发送群聊消息\n");
    printf("  /to 昵称 消息            发送私聊消息\n");
    printf("  /list                   查看在线用户\n");
    printf("  /sendfile 路径           上传文件到服务器并群发通知\n");
    printf("  /img 路径                上传图片到服务器并群发通知\n");
    printf("  /sendfileto 昵称 路径     定向发送文件给指定用户\n");
    printf("  /imgto 昵称 路径          定向发送图片给指定用户\n");
    printf("  /get 文件名              下载服务器上的文件到 %s/ 目录\n", DOWNLOAD_DIR);
    printf("  /help                   显示本帮助\n");
    printf("  /quit                   退出聊天室\n");
    printf("========================================\n\n");
}

/* 连接服务器，返回套接字 fd；失败返回 -1 */
static int connect_server(const char *ip, int port)
{
    struct sockaddr_in srv;
    int fd;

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
     * 让内核为本机自动选择一个未被占用的端口作为源端口：
     * bind 到端口 0 之后用 getsockname 取回实际分配的端口号并打印。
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
            printf("本机自动分配的源端口: %u\n", (unsigned)ntohs(local.sin_port));
            fflush(stdout);
        }
    }

    if (connect(fd, (struct sockaddr *)&srv, sizeof(srv)) < 0) {
        fprintf(stderr, "无法连接服务器 %s:%d（%s）\n", ip, port, strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

/* ---------------- 下载文件处理（由接收线程调用） ---------------- */

static int ensure_download_dir(void)
{
    if (mkdir(DOWNLOAD_DIR, 0755) == 0 || errno == EEXIST)
        return 0;
    return -1;
}

static void download_reset(int remove_part)
{
    if (g_dl_fp != NULL) {
        fclose(g_dl_fp);
        g_dl_fp = NULL;
    }
    if (remove_part && g_dl_part[0] != '\0')
        unlink(g_dl_part);
    g_dl_part[0] = '\0';
    g_dl_final[0] = '\0';
    g_dl_expect = 0;
    g_dl_got = 0;
    g_dl_seq = 0;
}

static void handle_download_meta(const chat_msg_t *msg)
{
    char fname[FILE_NAME_LEN];
    int n1;
    int n2;

    download_reset(1); /* 若上一次下载未完成，先清理 */

    if (msg->file_size <= 0) {
        printf("\n[文件] 下载失败：文件大小不合法\n");
        return;
    }
    if (safe_basename(msg->file_name, fname, sizeof(fname)) != 0) {
        printf("\n[文件] 下载失败：服务器返回的文件名不合法\n");
        return;
    }
    if (ensure_download_dir() != 0) {
        printf("\n[文件] 下载失败：无法创建目录 %s（%s）\n", DOWNLOAD_DIR, strerror(errno));
        return;
    }

    n1 = snprintf(g_dl_final, sizeof(g_dl_final), "%s/%s", DOWNLOAD_DIR, fname);
    n2 = snprintf(g_dl_part, sizeof(g_dl_part), "%s/%s.part", DOWNLOAD_DIR, fname);
    if (n1 < 0 || (size_t)n1 >= sizeof(g_dl_final) || n2 < 0 ||
        (size_t)n2 >= sizeof(g_dl_part)) {
        printf("\n[文件] 下载失败：本地文件名过长\n");
        download_reset(1);
        return;
    }

    g_dl_fp = fopen(g_dl_part, "wb");
    if (g_dl_fp == NULL) {
        printf("\n[文件] 下载失败：无法创建本地文件 %s（%s）\n", g_dl_part, strerror(errno));
        download_reset(1);
        return;
    }

    g_dl_expect = (long)msg->file_size;
    g_dl_got = 0;
    g_dl_seq = 0;
    printf("\n[文件] 开始接收 %s（%ld 字节）...\n", fname, g_dl_expect);
}

static void handle_download_data(const chat_msg_t *msg)
{
    if (g_dl_fp == NULL)
        return;

    if (msg->chunk_len <= 0 || msg->chunk_len > FILE_CHUNK_LEN ||
        msg->chunk_seq != g_dl_seq) {
        printf("\n[文件] 下载失败：数据块序号/长度异常\n");
        download_reset(1);
        return;
    }
    if (fwrite(msg->text, 1, (size_t)msg->chunk_len, g_dl_fp) != (size_t)msg->chunk_len) {
        printf("\n[文件] 下载失败：写入本地文件出错（%s）\n", strerror(errno));
        download_reset(1);
        return;
    }
    g_dl_got += msg->chunk_len;
    g_dl_seq++;
}

static void handle_download_end(void)
{
    if (g_dl_fp == NULL)
        return;

    fclose(g_dl_fp);
    g_dl_fp = NULL;

    if (g_dl_got != g_dl_expect) {
        printf("\n[文件] 下载失败：文件不完整（期望 %ld 字节，实际 %ld 字节）\n",
               g_dl_expect, g_dl_got);
        download_reset(1);
        return;
    }
    if (rename(g_dl_part, g_dl_final) != 0) {
        printf("\n[文件] 下载失败：无法保存文件 %s（%s）\n", g_dl_final, strerror(errno));
        download_reset(1);
        return;
    }

    printf("\n[文件] 下载完成：%s（%ld 字节）\n", g_dl_final, g_dl_got);
    download_reset(0);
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

        msg.from[NAME_LEN - 1] = '\0';
        msg.to[NAME_LEN - 1] = '\0';
        if (msg.type != MSG_FILE_DATA)
            msg.text[TEXT_LEN - 1] = '\0'; /* 文件数据块是二进制，不能截断 */
        msg.file_name[FILE_NAME_LEN - 1] = '\0';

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
        case MSG_PRIVATE_ECHO:
            printf("\n[私聊->%s] %s\n", msg.to, msg.text);
            break;
        case MSG_LIST_ACK:
            printf("\n%s\n", msg.text);
            break;
        case MSG_FILE_READY:
            pthread_mutex_lock(&g_upload_mutex);
            if (g_upload_state == 0) {
                g_upload_state = 1;
                pthread_cond_broadcast(&g_upload_cond);
            }
            pthread_mutex_unlock(&g_upload_mutex);
            break;
        case MSG_FILE_REJECT:
            printf("\n[文件] %s\n", msg.text);
            pthread_mutex_lock(&g_upload_mutex);
            if (g_upload_state == 0) {
                g_upload_state = -1;
                pthread_cond_broadcast(&g_upload_cond);
            }
            pthread_mutex_unlock(&g_upload_mutex);
            break;
        case MSG_FILE_ACK:
            printf("\n[文件] %s\n", msg.text);
            break;
        case MSG_FILE_NOTIFY:
            printf("\n[文件] %s\n", msg.text);
            break;
        case MSG_FILE_META:
            handle_download_meta(&msg);
            break;
        case MSG_FILE_DATA:
            handle_download_data(&msg);
            break;
        case MSG_FILE_END:
            handle_download_end();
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

        for (i = 0; i < HEARTBEAT_SECONDS; i++) {
            sleep(1);
            if (g_stop)
                return NULL;
        }
        if (client_send(fd, &msg) < 0)
            return NULL;
    }

    return NULL;
}

/*
 * 上传文件：先发 META 等待服务器允许（READY/REJECT），再按块发送 DATA，最后发 END。
 * 返回值：0 数据已发送；-1 本地文件错误或被服务器拒绝/发送失败。
 */
static int send_file_upload(int fd, const char *nick, const char *target, const char *path)
{
    struct stat st;
    char fname[FILE_NAME_LEN];
    FILE *fp;
    chat_msg_t msg;
    unsigned char buf[FILE_CHUNK_LEN];
    long total;
    int seq = 0;
    size_t n;
    int state;

    if (stat(path, &st) != 0) {
        printf("[文件] 无法读取文件 %s：%s\n", path, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        printf("[文件] %s 不是普通文件\n", path);
        return -1;
    }
    if (st.st_size <= 0) {
        printf("[文件] 文件为空，无法上传\n");
        return -1;
    }
    if (st.st_size > INT_MAX) {
        printf("[文件] 文件过大，无法上传\n");
        return -1;
    }
    if (safe_basename(path, fname, sizeof(fname)) != 0) {
        printf("[文件] 文件名不合法\n");
        return -1;
    }

    fp = fopen(path, "rb");
    if (fp == NULL) {
        printf("[文件] 无法打开文件 %s：%s\n", path, strerror(errno));
        return -1;
    }
    total = (long)st.st_size;

    /* 发送元信息前先把握手状态置为等待 */
    pthread_mutex_lock(&g_upload_mutex);
    g_upload_state = 0;
    pthread_mutex_unlock(&g_upload_mutex);

    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_FILE_META;
    snprintf(msg.from, NAME_LEN, "%s", nick);
    snprintf(msg.to, NAME_LEN, "%s", target);
    snprintf(msg.file_name, FILE_NAME_LEN, "%s", fname);
    msg.file_size = (int)total;

    if (client_send(fd, &msg) < 0) {
        fclose(fp);
        printf("[文件] 上传请求发送失败，连接可能已断开\n");
        return -1;
    }

    /* 等待服务器校验结果 */
    pthread_mutex_lock(&g_upload_mutex);
    while (g_upload_state == 0)
        pthread_cond_wait(&g_upload_cond, &g_upload_mutex);
    state = g_upload_state;
    pthread_mutex_unlock(&g_upload_mutex);

    if (state < 0) {
        fclose(fp);
        return -1;
    }

    printf("[文件] 服务器已允许上传 %s（%ld 字节），开始发送...\n", fname, total);

    while ((n = fread(buf, 1, FILE_CHUNK_LEN, fp)) > 0) {
        memset(&msg, 0, sizeof(msg));
        msg.type = MSG_FILE_DATA;
        snprintf(msg.from, NAME_LEN, "%s", nick);
        snprintf(msg.to, NAME_LEN, "%s", target);
        snprintf(msg.file_name, FILE_NAME_LEN, "%s", fname);
        msg.file_size = (int)total;
        msg.chunk_seq = seq++;
        msg.chunk_len = (int)n;
        memcpy(msg.text, buf, n);

        if (client_send(fd, &msg) < 0) {
            fclose(fp);
            printf("[文件] 发送数据失败，连接可能已断开\n");
            return -1;
        }
    }
    if (ferror(fp)) {
        fclose(fp);
        printf("[文件] 读取本地文件失败\n");
        return -1;
    }
    fclose(fp);

    memset(&msg, 0, sizeof(msg));
    msg.type = MSG_FILE_END;
    snprintf(msg.from, NAME_LEN, "%s", nick);
    snprintf(msg.to, NAME_LEN, "%s", target);
    snprintf(msg.file_name, FILE_NAME_LEN, "%s", fname);
    msg.file_size = (int)total;
    msg.chunk_seq = seq;

    if (client_send(fd, &msg) < 0) {
        printf("[文件] 结束帧发送失败，连接可能已断开\n");
        return -1;
    }
    printf("[文件] 数据发送完毕，等待服务器确认...\n");
    return 0;
}

int client_start(const char *ip, int port)
{
    char name[NAME_LEN];
    char pass[PASS_LEN];
    char line[TEXT_LEN];
    chat_msg_t msg;
    pthread_t tid;
    int *pfd;
    int fd;

    signal(SIGPIPE, SIG_IGN); /* 服务器断开后写入会触发 SIGPIPE，忽略即可 */

    /* 连接并登录；昵称被占用或密码错误时服务器会断开，客户端重新连接后再试 */
    while (1) {
        fd = connect_server(ip, port);
        if (fd < 0)
            return -1;

        printf("已连接服务器 %s:%d\n", ip, port);

        /* 登录前先选：已有账号登录，还是注册新账号 */
        while (1) {
            char choice[16];

            printf("请选择：1-登录  2-注册新账号\n> ");
            fflush(stdout);
            if (fgets(choice, sizeof(choice), stdin) == NULL) {
                close(fd);
                return -1;
            }
            trim(choice);

            if (strcmp(choice, "2") == 0) {
                char reg_name[NAME_LEN];
                char reg_pass[PASS_LEN];
                chat_msg_t rmsg;

                printf("注册用户名（不超过 %d 个字符，不含空格）: ", NAME_LEN - 1);
                fflush(stdout);
                if (fgets(reg_name, sizeof(reg_name), stdin) == NULL) {
                    close(fd);
                    return -1;
                }
                trim(reg_name);

                printf("设置密码（不超过 %d 个字符）: ", PASS_LEN - 1);
                fflush(stdout);
                if (fgets(reg_pass, sizeof(reg_pass), stdin) == NULL) {
                    close(fd);
                    return -1;
                }
                trim(reg_pass);

                memset(&rmsg, 0, sizeof(rmsg));
                rmsg.type = MSG_REG;
                snprintf(rmsg.from, NAME_LEN, "%s", reg_name);
                snprintf(rmsg.text, TEXT_LEN, "%s", reg_pass);
                if (client_send(fd, &rmsg) < 0) {
                    printf("注册请求发送失败\n");
                    close(fd);
                    return -1;
                }

                memset(&rmsg, 0, sizeof(rmsg));
                if (msg_recv(fd, &rmsg) <= 0) {
                    printf("注册失败：服务器无响应\n");
                    close(fd);
                    return -1;
                }
                rmsg.text[TEXT_LEN - 1] = '\0';
                printf("[系统] %s\n", rmsg.text);
                continue; /* 注册完回到菜单，选 1 登录 */
            }

            if (strcmp(choice, "1") == 0)
                break;

            printf("请输入 1 或 2\n");
        }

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

        /* 输入密码：登录时放在 msg.text 中发给服务器校验 */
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
        if (client_send(fd, &msg) < 0) {
            printf("登录请求发送失败\n");
            close(fd);
            return -1;
        }

        memset(&msg, 0, sizeof(msg));
        if (msg_recv(fd, &msg) <= 0) {
            printf("登录失败：服务器无响应\n");
            close(fd);
            return -1;
        }
        msg.text[TEXT_LEN - 1] = '\0';

        if (msg.type == MSG_LOGIN_ACK) {
            printf("[系统] %s\n", msg.text);
            break; /* 登录成功 */
        }

        printf("登录失败：%s，请重新连接后再试\n", msg.text);
        close(fd);
    }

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

        /* 输入超过 TEXT_LEN-1 字节时，丢弃本行剩余内容并提示，避免拆成多条消息 */
        if (strchr(line, '\n') == NULL && !feof(stdin)) {
            int c;

            while ((c = getchar()) != '\n' && c != EOF) {
            }
            printf("[系统] 消息过长（最多 %d 字节），已忽略本条消息\n", TEXT_LEN - 1);
            continue;
        }

        trim(line);
        if (line[0] == '\0')
            continue;

        if (strcmp(line, "/quit") == 0 || strcmp(line, "/exit") == 0) {
            memset(&msg, 0, sizeof(msg));
            msg.type = MSG_LOGOUT;
            snprintf(msg.from, NAME_LEN, "%s", name);
            client_send(fd, &msg);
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
            client_send(fd, &msg);
            continue;
        }

        /* 文件/图片命令：/sendfile 与 /img 群发，/sendfileto 与 /imgto 定向发送 */
        if (strncmp(line, "/sendfileto ", 12) == 0 || strncmp(line, "/imgto ", 7) == 0) {
            char *p = (line[1] == 's') ? (line + 12) : (line + 7);
            char *sp = strchr(p, ' ');
            char *target;
            char *path;

            if (sp == NULL) {
                printf("用法: /sendfileto 昵称 文件路径\n");
                continue;
            }
            *sp++ = '\0';
            target = p;
            path = sp;
            trim(target);
            trim(path);
            if (target[0] == '\0' || path[0] == '\0') {
                printf("用法: /sendfileto 昵称 文件路径\n");
                continue;
            }
            send_file_upload(fd, name, target, path);
            continue;
        }

        if (strncmp(line, "/sendfile ", 10) == 0 || strncmp(line, "/img ", 5) == 0) {
            char *path = (line[1] == 's') ? (line + 10) : (line + 5);

            trim(path);
            if (path[0] == '\0') {
                printf("用法: /sendfile 文件路径\n");
                continue;
            }
            send_file_upload(fd, name, "", path);
            continue;
        }

        if (strncmp(line, "/get ", 5) == 0) {
            char *fname = line + 5;

            trim(fname);
            if (fname[0] == '\0') {
                printf("用法: /get 文件名\n");
                continue;
            }
            memset(&msg, 0, sizeof(msg));
            msg.type = MSG_FILE_GET;
            snprintf(msg.from, NAME_LEN, "%s", name);
            snprintf(msg.file_name, FILE_NAME_LEN, "%s", fname);
            if (client_send(fd, &msg) < 0) {
                printf("[文件] 下载请求发送失败，连接可能已断开\n");
                break;
            }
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
            if (client_send(fd, &msg) < 0) {
                printf("[系统] 消息发送失败，连接可能已断开\n");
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
        if (client_send(fd, &msg) < 0) {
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
