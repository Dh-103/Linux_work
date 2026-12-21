/*
 * list.h —— 在线用户链表
 *
 * 本模块只提供链表操作，不加锁；调用者（server.c）必须持有 g_mutex。
 */

#ifndef LIST_H
#define LIST_H

#include "chat.h"

/* 在线用户节点 */
typedef struct client_node {
    int fd;                    /* 与客户端通信的套接字 */
    int session;               /* 会话号，防止节点复用导致的误操作 */
    int dead;                  /* 1：已判定失效/待下线，不再向其发送数据 */
    char name[NAME_LEN];       /* 昵称 */
    char ip[INET_ADDRSTRLEN];  /* 客户端 IP */
    int port;                  /* 客户端端口 */
    time_t last_active;        /* 最后一次收到数据的时间 */
    struct client_node *next;  /* 链表后继 */
} client_node_t;

typedef struct {
    client_node_t *head;
    client_node_t *tail;
    int count;
} client_list_t;

void list_init(client_list_t *list);

/* 追加节点到链表尾部，返回 0 成功、-1 失败 */
int list_add(client_list_t *list, client_node_t *node);

/* 按昵称查找（跳过 dead 节点） */
client_node_t *list_find_name(client_list_t *list, const char *name);

/* 按会话号查找（不过滤 dead，用于线程收尾） */
client_node_t *list_find_session(client_list_t *list, int session);

/*
 * 按会话号摘除节点，通过 removed 返回被摘除的节点指针（由调用者 free）。
 * 返回：1 摘除成功；0 未找到。
 */
int list_remove_session(client_list_t *list, int session, client_node_t **removed);

/* 释放链表中的所有节点 */
void list_clear(client_list_t *list);

#endif /* LIST_H */
