obj-m := udma_pa_bridge.o

KDIR ?= /lib/modules/$(shell uname -r)/build

# udma.ko 构建目录下的 Module.symvers，用来解析 udma_register_gpu_p2p_ops。
# 不给的话只告警，符号在 insmod 时按名字解析（udma.ko 必须先加载）。
UDMA_SYMVERS ?=
ifneq ($(UDMA_SYMVERS),)
EXTRA := KBUILD_EXTRA_SYMBOLS=$(UDMA_SYMVERS)
else
EXTRA := KBUILD_MODPOST_WARN=1
endif

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(EXTRA) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
