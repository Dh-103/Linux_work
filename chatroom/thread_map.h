/*
 * thread_map.h —— 课程《多进程、多线程应用程序框架》线程矩阵与同步封装接口
 *
 * 与实验指导 src/thread.h 保持一致：线程矩阵 g_mapTh2Hnd[] 描述“启动标志 +
 * 退出标志 + 线程入口”，thread_create()/thread_wait() 统一创建与回收，
 * thread_syn_* 提供“互斥锁 + 条件变量 + 标志位”的退出同步。
 */

#ifndef THREAD_MAP_H
#define THREAD_MAP_H

#include <pthread.h>

#define FRAME_MAX_THREAD_NUM 8

/* 线程矩阵中的一项 */
typedef struct tagthread2handler {
    int   start_flag;               /* 0-不启动，1-启动 */
    int   thread_quit_flag;         /* 1-请求该线程退出 */
    void *(*thread_Handler)(void *);
} s_mapTh2Hnd;

/* 同步控制封装：互斥锁 + 条件变量 + 标志位 */
typedef struct tag_syn_ctrl {
    pthread_mutex_t *mutex;
    pthread_cond_t  *cond;
    int             *flag;
} s_syn_ctrl;

extern s_mapTh2Hnd g_mapTh2Hnd[];
extern pthread_t   g_thread_id[];
extern int         g_thread_num;

int thread_create(void);
int thread_wait(void);

void thread_syn_init(pthread_mutex_t *mutex, pthread_cond_t *cond, int *flag);
void thread_syn_wait(void);
void thread_syn_flag_set(void);
void sys_quit(void);

/* server.c 提供、填进线程矩阵的三个功能线程入口 */
void *srv_thread_listen(void *arg);
void *srv_thread_forward(void *arg);
void *srv_thread_heartbeat(void *arg);

#endif /* THREAD_MAP_H */
