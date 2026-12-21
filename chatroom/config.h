/*
 * config.h —— 服务器配置读取
 */

#ifndef CONFIG_H
#define CONFIG_H

#include "chat.h"

typedef struct {
    int port;              /* 监听端口 */
    int max_clients;       /* 最大同时在线人数 */
    int queue_capacity;    /* 消息队列容量 */
    int heartbeat_interval;/* 客户端心跳间隔（秒），仅用于说明/客户端默认值 */
    int client_timeout;    /* 服务器判定心跳超时的秒数 */
    int scan_interval;     /* 心跳线程扫描间隔（秒） */
    long max_file_size;    /* 允许上传的最大文件字节数 */
    char upload_dir[PATH_LEN]; /* 上传文件保存目录 */
    char log_file[PATH_LEN];   /* 服务器日志文件 */
} server_config_t;

/* 填入默认配置 */
void config_defaults(server_config_t *cfg);

/*
 * 从文件读取配置，格式为 key=value，# 开头为注释。
 * 返回：0 成功；-1 文件打不开（cfg 保持原值）。
 */
int config_load(const char *path, server_config_t *cfg);

#endif /* CONFIG_H */
