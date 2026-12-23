/*
 * main.c —— 多人聊天室系统统一入口
 *
 * 文档要求最终生成一个可执行文件，因此通过子命令区分服务器与客户端：
 *   ./chatroom server [配置文件路径]
 *   ./chatroom client [服务器IP] [端口]
 *
 * 服务器分支的进程模型与课程框架一致：
 *   main() → server_start()（对应框架 main.c：fork + waitpid 守护）
 *           → 功能子进程 main_core()（对应框架 main_core.c）
 *           → thread_create()/thread_wait() 按线程矩阵建线程与回收
 */

#include "chat.h"

static void usage(const char *prog)
{
    printf("多人聊天室系统用法：\n");
    printf("  %s server [配置文件]        启动服务器（默认读取 chatroom.conf）\n", prog);
    printf("  %s client [IP] [端口]       启动客户端（默认 127.0.0.1 8888）\n", prog);
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    if (strcmp(argv[1], "server") == 0) {
        const char *conf = "chatroom.conf";

        if (argc > 2) {
            if (strcmp(argv[2], "-c") == 0) {
                if (argc > 3)
                    conf = argv[3];
            } else {
                conf = argv[2];
            }
        }
        return server_start(conf);
    }

    if (strcmp(argv[1], "client") == 0) {
        const char *ip = "127.0.0.1";
        int port = SERVER_PORT;

        if (argc > 2)
            ip = argv[2];
        if (argc > 3) {
            int p = atoi(argv[3]);

            if (p > 0 && p < 65536)
                port = p;
        }
        return client_start(ip, port) == 0 ? 0 : 1;
    }

    usage(argv[0]);
    return 1;
}
