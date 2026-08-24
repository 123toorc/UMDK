# GeForce / 4090D GDRCopy userspace hook
# isolate_umdk_gpu.sh 会 make -C 本目录。也可在 4090D 上单独:
#   make
# 只要 gcc。不需要 CUDA toolkit headers。

CC      ?= gcc
CFLAGS  ?= -O2 -fPIC -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?= -shared -ldl -pthread

all: libgdr_geforce_hook.so

libgdr_geforce_hook.so: gdr_geforce_hook.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f libgdr_geforce_hook.so

.PHONY: all clean
