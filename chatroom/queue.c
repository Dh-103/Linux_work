/*
 * queue.c —— 消息队列实现
 */

#include "queue.h"

int queue_init(msg_queue_t *q, int capacity)
{
    memset(q, 0, sizeof(*q));
    if (capacity <= 0)
        capacity = DEFAULT_QUEUE_CAP;

    q->items = (forward_task_t *)malloc((size_t)capacity * sizeof(forward_task_t));
    if (q->items == NULL)
        return -1;

    q->capacity = capacity;
    q->head = 0;
    q->tail = 0;
    q->size = 0;
    q->stop = 0;

    if (pthread_mutex_init(&q->lock, NULL) != 0) {
        free(q->items);
        q->items = NULL;
        return -1;
    }
    if (pthread_cond_init(&q->not_empty, NULL) != 0) {
        pthread_mutex_destroy(&q->lock);
        free(q->items);
        q->items = NULL;
        return -1;
    }
    if (sem_init(&q->free_slots, 0, (unsigned int)capacity) != 0) {
        pthread_cond_destroy(&q->not_empty);
        pthread_mutex_destroy(&q->lock);
        free(q->items);
        q->items = NULL;
        return -1;
    }

    q->inited = 1;
    return 0;
}

int queue_push(msg_queue_t *q, const forward_task_t *task)
{
    if (!q->inited)
        return -1;

    /* 信号量申请空槽位：没有空位立即失败，避免客户端线程被堵死 */
    if (sem_trywait(&q->free_slots) != 0)
        return -1;

    pthread_mutex_lock(&q->lock);
    if (q->stop) {
        pthread_mutex_unlock(&q->lock);
        sem_post(&q->free_slots);
        return -1;
    }

    q->items[q->tail] = *task;
    q->tail = (q->tail + 1) % q->capacity;
    q->size++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

int queue_pop(msg_queue_t *q, forward_task_t *task)
{
    if (!q->inited)
        return 0;

    pthread_mutex_lock(&q->lock);
    while (q->size == 0 && !q->stop)
        pthread_cond_wait(&q->not_empty, &q->lock);

    if (q->size == 0 && q->stop) {
        pthread_mutex_unlock(&q->lock);
        return 0;
    }

    *task = q->items[q->head];
    q->head = (q->head + 1) % q->capacity;
    q->size--;
    pthread_mutex_unlock(&q->lock);

    sem_post(&q->free_slots);
    return 1;
}

void queue_stop(msg_queue_t *q)
{
    if (!q->inited)
        return;

    pthread_mutex_lock(&q->lock);
    q->stop = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
}

void queue_destroy(msg_queue_t *q)
{
    if (!q->inited)
        return;

    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->not_empty);
    sem_destroy(&q->free_slots);
    free(q->items);
    q->items = NULL;
    q->inited = 0;
}
