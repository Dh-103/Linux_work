/*
 * main_core.c —— 功能子进程 ipc_core 的主体
 *
 * 流程与课程框架《多进程、多线程应用程序框架设计》一致：
 *   1. server_ipc_init()   初始化账号库、消息队列、监听套接字等；
 *   2. thread_create()     按线程矩阵统一创建各功能线程；
 *   3. thread_syn_wait()   阻塞等待“退出请求”（quit / restart / 信号）；
 *   4. server_ipc_stop()   唤醒阻塞在队列与 accept 上的线程；
 *   5. thread_wait()       等待所有功能线程结束；
 *   6. server_ipc_fini()   通知在线用户并释放资源，返回退出码。
 *
 * 退出码 0 表示正常退出（主进程不再重启），100 表示请求重启。
 */

#include "chat.h"
#include "main_core.h"
#include "thread_map.h"

int main_core(void)
{
    if (server_ipc_init() != 0) {
        server_ipc_fini();
        return server_ipc_exit_code();
    }

    if (thread_create() != 0) {
        server_ipc_stop();
        server_ipc_fini();
        return server_ipc_exit_code();
    }

    thread_syn_wait(); /* 阻塞，直到 console 线程或信号处理请求退出 */

    server_ipc_stop();
    thread_wait();
    server_ipc_fini();

    return server_ipc_exit_code();
}
