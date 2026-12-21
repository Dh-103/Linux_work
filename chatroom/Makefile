# 多人聊天室系统 Makefile
#   make        : 编译生成最终可执行文件 chatroom
#   make test   : 编译并运行自动化测试脚本
#   make pack   : 编译并把源码与可执行文件打包
#   make clean  : 清理中间文件与可执行文件

CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -pthread
TARGET  = chatroom
OBJS    = main.o server.o client.o config.o log.o list.o queue.o
HEADERS = chat.h config.h log.h list.h queue.h

all: $(TARGET)
	@chmod +x scripts/*.sh 2>/dev/null || true

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<

test: all
	bash scripts/test_chatroom.sh

pack: all
	bash scripts/package.sh

clean:
	rm -f $(OBJS) $(TARGET) server log.txt
	rm -rf test_tmp

.PHONY: all test pack clean
