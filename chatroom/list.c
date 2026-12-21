/*
 * list.c —— 在线用户链表实现
 */

#include "list.h"

void list_init(client_list_t *list)
{
    list->head = NULL;
    list->tail = NULL;
    list->count = 0;
}

int list_add(client_list_t *list, client_node_t *node)
{
    node->next = NULL;

    if (list->tail == NULL) {
        list->head = node;
        list->tail = node;
    } else {
        list->tail->next = node;
        list->tail = node;
    }
    list->count++;
    return 0;
}

client_node_t *list_find_name(client_list_t *list, const char *name)
{
    client_node_t *p;

    for (p = list->head; p != NULL; p = p->next) {
        if (p->dead)
            continue;
        if (strcmp(p->name, name) == 0)
            return p;
    }
    return NULL;
}

client_node_t *list_find_session(client_list_t *list, int session)
{
    client_node_t *p;

    for (p = list->head; p != NULL; p = p->next) {
        if (p->session == session)
            return p;
    }
    return NULL;
}

int list_remove_session(client_list_t *list, int session, client_node_t **removed)
{
    client_node_t *p = list->head;
    client_node_t *prev = NULL;

    while (p != NULL) {
        if (p->session == session) {
            if (prev == NULL)
                list->head = p->next;
            else
                prev->next = p->next;

            if (list->tail == p)
                list->tail = prev;

            list->count--;
            p->next = NULL;
            if (removed != NULL)
                *removed = p;
            else
                free(p);
            return 1;
        }
        prev = p;
        p = p->next;
    }
    return 0;
}

void list_clear(client_list_t *list)
{
    client_node_t *p = list->head;

    while (p != NULL) {
        client_node_t *next = p->next;
        free(p);
        p = next;
    }
    list->head = NULL;
    list->tail = NULL;
    list->count = 0;
}
