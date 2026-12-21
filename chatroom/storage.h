/*
 * storage.h —— 文件持久化与设备上报接口
 *
 * 本模块把“文件操作”从网络逻辑中拆出来，集中解决三件事：
 *   1. 账号持久化：data/users.txt 保存 用户名:盐值:口令散列
 *   2. 聊天记录：  logs/chat-YYYYMMDD.log 追加写，按天分文件
 *   3. 统计上报：  data/stats.txt，并向 /dev/chatstat 驱动写入在线人数等
 *
 * 所有文件写入都在本模块内部的互斥锁保护下完成，
 * 调用者（多个客户端线程）无需再加锁。
 */
#ifndef STORAGE_H
#define STORAGE_H

#include <stddef.h>

/* 初始化目录与内部状态，进程启动时调用一次；成功返回 0 */
int storage_init(void);

/*
 * 登录校验；账号不存在时自动注册。
 * 返回：0 成功（*is_new 表示是否本次新建账号）
 *      -1 参数或文件错误（err 中带原因）
 *      -2 口令错误
 */
int user_login(const char *name, const char *pass, int *is_new,
               char *err, size_t errlen);

/* 修改口令，返回 0 成功；-1 参数/文件错误；-2 旧口令错误 */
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
