# 多人聊天室系统 Makefile
#   make        : 编译生成最终可执行文件 chatroom（依赖 SQLite3）
#   make test   : 编译并运行自动化测试脚本
#   make pack   : 编译并把源码与可执行文件打包
#   make driver : 编译字符设备驱动 chatstat.ko（需要内核头文件）
#   make clean  : 清理中间文件与可执行文件

CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -pthread
LDLIBS  = -lsqlite3
TARGET  = chatroom
OBJS    = main.o main_core.o server.o client.o config.o log.o list.o queue.o \
          storage.o thread_map.o
HEADERS = chat.h config.h log.h list.h queue.h storage.h main_core.h thread_map.h

all: check-sqlite $(TARGET)
	@chmod +x scripts/*.sh 2>/dev/null || true

# 账号信息保存在 SQLite3 数据库中，缺少开发包时给出明确提示
check-sqlite:
	@echo '#include <sqlite3.h>' | $(CC) -E - > /dev/null 2>&1 || \
		{ echo "缺少 SQLite3 开发包，请执行: sudo apt install libsqlite3-dev"; exit 1; }

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<

test: all
	bash scripts/test_chatroom.sh

pack: all
	bash scripts/package.sh

driver:
	$(MAKE) -C driver

clean:
	rm -f $(OBJS) $(TARGET) server log.txt
	rm -rf test_tmp
	-$(MAKE) -C driver clean 2>/dev/null

.PHONY: all clean test pack driver check-sqlite
