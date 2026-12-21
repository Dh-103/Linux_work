/*
 * queue.h —— 消息队列（环形缓冲区）
 *
 * 线程安全：使用互斥锁保护队列、条件变量实现“队列为空时等待”，
 * 信号量统计可用空槽位（队列满时丢弃新消息并返回 -1）。
 */

#ifndef QUEUE_H
#define QUEUE_H

#include "chat.h"

#include <semaphore.h>

/* 待转发的一项任务，由客户端处理线程放入队列，转发线程取出处理 */
typedef struct {
    int type;                  /* MSG_GROUP / MSG_PRIVATE / MSG_LIST */
    char from[NAME_LEN];       /* 发送者昵称 */
    char to[NAME_LEN];         /* 私聊目标昵称 */
    char text[TEXT_LEN];       /* 消息正文 */
    int sender_session;        /* 发送者会话号 */
} forward_task_t;

typedef struct {
    forward_task_t *items;     /* 环形缓冲区 */
    int capacity;              /* 容量 */
    int head;                  /* 队头下标 */
    int tail;                  /* 队尾下标 */
    int size;                  /* 当前元素个数 */
    int stop;                  /* 1：队列停止 */
    int inited;                /* 1：已初始化 */
    pthread_mutex_t lock;      /* 保护队列及 stop/size */
    pthread_cond_t not_empty;  /* 队列非空条件变量 */
    sem_t free_slots;          /* 可用空槽位信号量 */
} msg_queue_t;

/* 返回 0 成功；-1 失败 */
int queue_init(msg_queue_t *q, int capacity);

/* 入队。返回 0 成功；-1 队列已停止或已满 */
int queue_push(msg_queue_t *q, const forward_task_t *task);

/* 出队。返回 1 取到任务；0 队列已停止且无任务 */
int queue_pop(msg_queue_t *q, forward_task_t *task);

/* 停止队列并唤醒阻塞在 queue_pop 的线程 */
void queue_stop(msg_queue_t *q);

/* 销毁队列资源 */
void queue_destroy(msg_queue_t *q);

#endif /* QUEUE_H */
