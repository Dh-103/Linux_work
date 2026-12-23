/*
 * thread_map.c —— 线程矩阵的统一创建/等待，以及线程同步函数库的二次封装
 *
 * 结构与课程框架 src/thread.c 一致：
 *   g_mapTh2Hnd[]  描述要启动哪些功能线程
 *   thread_create() 按矩阵依次 pthread_create
 *   thread_wait()   逐个 pthread_join
 *   thread_syn_*    用“互斥锁 + 条件变量 + 标志位”实现退出同步
 */

#include "thread_map.h"

#include <stdio.h>

#include "chat.h"

/* 线程矩阵：新增功能线程时只需在这里加一行 */
s_mapTh2Hnd g_mapTh2Hnd[] = {
    {1, 0, srv_thread_forward},   /* 消息转发线程：从消息队列取任务并分发 */
    {1, 0, srv_thread_listen},    /* 监听线程：accept 后为每个客户端建线程 */
    {1, 0, srv_thread_heartbeat}, /* 心跳线程：摘除超时连接并上报统计 */
};

pthread_t g_thread_id[FRAME_MAX_THREAD_NUM];
int       g_thread_num = 0;

static s_syn_ctrl g_sys_quit_syn;

/* ---------------- 同步函数库 ---------------- */

void thread_syn_init(pthread_mutex_t *mutex, pthread_cond_t *cond, int *flag)
{
    g_sys_quit_syn.mutex = mutex;
    g_sys_quit_syn.cond = cond;
    g_sys_quit_syn.flag = flag;
}

/* 阻塞等待，直到 flag 被置 1（与框架 thread_syn_wait 行为一致） */
void thread_syn_wait(void)
{
    pthread_mutex_lock(g_sys_quit_syn.mutex);
    while (*(g_sys_quit_syn.flag) == 0)
        pthread_cond_wait(g_sys_quit_syn.cond, g_sys_quit_syn.mutex);
    pthread_mutex_unlock(g_sys_quit_syn.mutex);
}

/* 置位并唤醒所有等待者 */
void thread_syn_flag_set(void)
{
    pthread_mutex_lock(g_sys_quit_syn.mutex);
    *(g_sys_quit_syn.flag) = 1;
    pthread_cond_broadcast(g_sys_quit_syn.cond);
    pthread_mutex_unlock(g_sys_quit_syn.mutex);
}

/* 任意线程请求整个功能进程退出时调用 */
void sys_quit(void)
{
    printf("[sys_quit] quit request received\n");
    fflush(stdout);
    thread_syn_flag_set();
}

/* ---------------- 线程创建 / 等待 ---------------- */

int thread_create(void)
{
    int i;
    int n = (int)(sizeof(g_mapTh2Hnd) / sizeof(g_mapTh2Hnd[0]));

    g_thread_num = 0;
    for (i = 0; i < n && g_thread_num < FRAME_MAX_THREAD_NUM; i++) {
        if (g_mapTh2Hnd[i].start_flag == 0)
            continue;

        if (pthread_create(&g_thread_id[g_thread_num], NULL,
                           g_mapTh2Hnd[i].thread_Handler, NULL) != 0) {
            perror("[thread_create] pthread_create");
            return -1;
        }
        g_thread_num++;
    }

    printf("[thread_create] %d threads created\n", g_thread_num);
    return 0;
}

int thread_wait(void)
{
    int i;

    for (i = 0; i < g_thread_num; i++)
        pthread_join(g_thread_id[i], NULL);

    printf("[thread_wait] all threads exited\n");
    return 0;
}
