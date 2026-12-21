# 多人聊天室系统 Makefile
# make         : 编译生成 server 与 client
# make driver  : 编译字符设备驱动 chatstat.ko（需要内核头文件）
# make clean   : 清理中间文件与可执行文件

CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -pthread
TARGETS = server client
OBJS    = server.o client.o storage.o

all: $(TARGETS)

server: server.o storage.o
	$(CC) $(CFLAGS) -o $@ $^

client: client.o
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c chat.h storage.h
	$(CC) $(CFLAGS) -c -o $@ $<

driver:
	$(MAKE) -C driver

clean:
	rm -f $(OBJS) $(TARGETS)
	-$(MAKE) -C driver clean 2>/dev/null

.PHONY: all clean driver
