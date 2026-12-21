# 多人聊天室系统 Makefile
# make         : 编译生成 server 与 client
# make driver  : 编译字符设备驱动 chatstat.ko（需要内核头文件）
# make clean   : 清理中间文件与可执行文件

CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -pthread
LDLIBS  = -lsqlite3
TARGETS = server client
OBJS    = server.o client.o storage.o

all: check-sqlite $(TARGETS)

# 账号信息保存在 SQLite3 数据库中，缺少开发包时给出明确提示
check-sqlite:
	@echo '#include <sqlite3.h>' | $(CC) -E - > /dev/null 2>&1 || \
		{ echo "缺少 SQLite3 开发包，请执行: sudo apt install libsqlite3-dev"; exit 1; }

server: server.o storage.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

client: client.o
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c chat.h storage.h
	$(CC) $(CFLAGS) -c -o $@ $<

driver:
	$(MAKE) -C driver

clean:
	rm -f $(OBJS) $(TARGETS)
	-$(MAKE) -C driver clean 2>/dev/null

.PHONY: all clean driver check-sqlite
