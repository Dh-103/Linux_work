/*
 * storage.h —— 账号数据库、文件持久化与设备上报接口
 *
 * 1. 账号：SQLite3 数据库 data/chat.db，表 users(name, salt, hash, created_at)
 * 2. 聊天记录：logs/chat-YYYYMMDD.log 追加写，按天分文件
 * 3. 统计上报：data/stats.txt，并向 /dev/chatstat 驱动写入在线人数等
 */
#ifndef STORAGE_H
#define STORAGE_H

#include <stddef.h>

/* 初始化目录与数据库，进程启动时调用一次；成功返回 0 */
int storage_init(void);

/* 注册新账号：成功 0；账号已存在 -2；参数/数据库错误 -1 */
int user_register(const char *name, const char *pass, char *err, size_t errlen);

/* 登录校验：成功 0；账号不存在 -3；口令错误 -2；其它错误 -1 */
int user_login(const char *name, const char *pass, char *err, size_t errlen);

/* 修改口令：成功 0；旧口令错误 -2；其它错误 -1 */
int user_change_pass(const char *name, const char *oldp, const char *newp,
                     char *err, size_t errlen);

/* 写一条聊天记录（带时间戳，自动按天切分文件） */
void chat_log(const char *fmt, ...);

/* 计数器：登录、消息 */
void stats_note_login(void);
void stats_note_msg(void);

/* 把当前统计写入 data/stats.txt */
void stats_write(int online);

/* 字符设备 /dev/chatstat 的可选上报（打不开设备时自动降级为空操作） */
void driver_init(void);
void driver_report(int online);
void driver_close(void);

#endif /* STORAGE_H */
