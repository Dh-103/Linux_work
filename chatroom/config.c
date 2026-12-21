/*
 * config.c —— 服务器配置读取实现
 */

#include "config.h"

#include <ctype.h>

static char *trim(char *s)
{
    char *end;

    while (*s != '\0' && isspace((unsigned char)*s))
        s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        end--;
    *end = '\0';
    return s;
}

void config_defaults(server_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = SERVER_PORT;
    cfg->max_clients = DEFAULT_MAX_CLIENTS;
    cfg->queue_capacity = DEFAULT_QUEUE_CAP;
    cfg->heartbeat_interval = 15;
    cfg->client_timeout = 60;
    cfg->scan_interval = 5;
    cfg->max_file_size = 10L * 1024L * 1024L; /* 10MB */
    snprintf(cfg->upload_dir, sizeof(cfg->upload_dir), "uploads");
    snprintf(cfg->log_file, sizeof(cfg->log_file), "server.log");
}

int config_load(const char *path, server_config_t *cfg)
{
    FILE *fp;
    char line[512];

    if (path == NULL || cfg == NULL)
        return -1;

    fp = fopen(path, "r");
    if (fp == NULL)
        return -1;

    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p = line;
        char *eq;
        char *key;
        char *val;

        p = trim(p);
        if (*p == '\0' || *p == '#')
            continue;

        eq = strchr(p, '=');
        if (eq == NULL)
            continue;
        *eq = '\0';
        key = trim(p);
        val = trim(eq + 1);

        if (strcmp(key, "port") == 0) {
            int v = atoi(val);
            if (v > 0 && v < 65536)
                cfg->port = v;
        } else if (strcmp(key, "max_clients") == 0) {
            int v = atoi(val);
            if (v > 0 && v <= 4096)
                cfg->max_clients = v;
        } else if (strcmp(key, "queue_capacity") == 0) {
            int v = atoi(val);
            if (v > 0 && v <= 65536)
                cfg->queue_capacity = v;
        } else if (strcmp(key, "heartbeat_interval") == 0) {
            int v = atoi(val);
            if (v > 0)
                cfg->heartbeat_interval = v;
        } else if (strcmp(key, "client_timeout") == 0) {
            int v = atoi(val);
            if (v > 0)
                cfg->client_timeout = v;
        } else if (strcmp(key, "scan_interval") == 0) {
            int v = atoi(val);
            if (v > 0)
                cfg->scan_interval = v;
        } else if (strcmp(key, "max_file_size") == 0) {
            long v = atol(val);
            if (v > 0)
                cfg->max_file_size = v;
        } else if (strcmp(key, "upload_dir") == 0) {
            if (val[0] != '\0')
                snprintf(cfg->upload_dir, sizeof(cfg->upload_dir), "%s", val);
        } else if (strcmp(key, "log_file") == 0) {
            snprintf(cfg->log_file, sizeof(cfg->log_file), "%s", val);
        }
    }

    fclose(fp);
    return 0;
}
