# 多人聊天室系统 Makefile
# make        : 编译生成 server 与 client
# make clean  : 清理中间文件与可执行文件

CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -pthread
TARGETS = server client
OBJS    = server.o client.o

all: $(TARGETS)

server: server.o
	$(CC) $(CFLAGS) -o $@ $^

client: client.o
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c chat.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGETS)

.PHONY: all clean
