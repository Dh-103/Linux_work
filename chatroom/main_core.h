/*
 * main_core.h —— 功能子进程主体入口（与课程框架 main_core.h 对应）
 */
#ifndef MAIN_CORE_H
#define MAIN_CORE_H

/* 功能子进程 ipc_core 的主体：初始化 -> 建线程 -> 等待退出 -> 回收 -> 释放 */
int main_core(void);

#endif /* MAIN_CORE_H */
