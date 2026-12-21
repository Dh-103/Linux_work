/*
 * log.h —— 线程安全日志
 */

#ifndef LOG_H
#define LOG_H

#include "chat.h"

/*
 * 初始化日志：同时输出到终端和文件（追加写）。
 * 返回：0 成功；-1 文件打开失败（此时只输出到终端）。
 */
int log_init(const char *path);

/* 写入一条带时间戳的日志，可由多个线程并发调用 */
void log_info(const char *fmt, ...);

/* 关闭日志文件 */
void log_close(void);

#endif /* LOG_H */
