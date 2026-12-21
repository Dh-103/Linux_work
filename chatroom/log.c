/*
 * log.c —— 线程安全日志实现
 */

#include "log.h"

#include <stdarg.h>

static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_log_fp = NULL;

int log_init(const char *path)
{
    pthread_mutex_lock(&g_log_mutex);
    if (g_log_fp != NULL) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    if (path != NULL && path[0] != '\0')
        g_log_fp = fopen(path, "a");
    pthread_mutex_unlock(&g_log_mutex);

    return g_log_fp != NULL ? 0 : -1;
}

void log_info(const char *fmt, ...)
{
    char text[1024];
    char ts[32];
    time_t now = time(NULL);
    struct tm tm_now;
    va_list ap;

    localtime_r(&now, &tm_now);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_log_mutex);
    printf("[%s] %s\n", ts, text);
    fflush(stdout);
    if (g_log_fp != NULL) {
        fprintf(g_log_fp, "[%s] %s\n", ts, text);
        fflush(g_log_fp);
    }
    pthread_mutex_unlock(&g_log_mutex);
}

void log_close(void)
{
    pthread_mutex_lock(&g_log_mutex);
    if (g_log_fp != NULL) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    pthread_mutex_unlock(&g_log_mutex);
}
