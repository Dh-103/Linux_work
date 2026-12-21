# 字符设备驱动 chatstat.ko 的独立编译规则
# 用法：make            （在 driver 目录内编译）
#       make -C driver  （在项目根目录编译）

obj-m := chatstat.o
KDIR  ?= /lib/modules/$(shell uname -r)/build
PWD   := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all clean
