# scx_tachi: the scheduling code (BPF, built with clang) and its loader (C).
CLANG ?= clang
BPFTOOL ?= bpftool
CC ?= cc
B := build
# Tachi's kernel uses 16 KiB pages; the loader refuses to run on any other.
PAGE_SIZE ?= 16384

# BPFLand's code needs clang 22 or later (as sched-ext/scx requires for
# -disable-gotox).
CLANG_MAJOR := $(shell $(CLANG) -dumpversion 2>/dev/null | cut -d. -f1)
ifeq ($(shell [ "$(CLANG_MAJOR)" -ge 22 ] 2>/dev/null && echo ok),)
$(error clang 22 or later is needed, found "$(CLANG_MAJOR)")
endif

# As sched-ext/scx's scx_cargo builds BPF for arm64.
SYS_INCLUDES := $(shell $(CLANG) -v -E - </dev/null 2>&1 | sed -n '/<...> search starts/,/End of search/p' | grep '^ ' | sed 's/^ */-idirafter /')
BPF_CFLAGS := -g -O2 -Wall -Wno-compare-distinct-pointer-types \
	-D__TARGET_ARCH_arm64 -D__SCX_TARGET_ARCH_arm64 -DPAGE_SIZE=$(PAGE_SIZE) -mcpu=v4 \
	-mllvm -disable-ldsx -mllvm -disable-gotox -mlittle-endian -target bpf \
	-Iinclude/vmlinux -Iinclude -Iinclude/bpf-compat -Isched $(SYS_INCLUDES) -MMD -MP
BPF_OBJS := $(B)/scx_tachi.bpf.o $(B)/edq.bpf.o $(B)/common.bpf.o $(B)/sdt_alloc.bpf.o

all: $(B)/scx_tachi

$(B):
	mkdir -p $@

$(B)/scx_tachi.bpf.o: sched/scx_tachi.bpf.c | $(B)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@
$(B)/%.bpf.o: sched/lib/%.bpf.c | $(B)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

$(B)/linked.bpf.o: $(BPF_OBJS)
	$(BPFTOOL) gen object $@ $^
$(B)/scx_tachi.skel.h: $(B)/linked.bpf.o
	$(BPFTOOL) gen skeleton $< name scx_tachi > $@.tmp && mv $@.tmp $@

$(B)/scx_tachi: sched/scx_tachi.c $(B)/scx_tachi.skel.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -std=gnu17 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
		-DPAGE_SIZE=$(PAGE_SIZE) -MMD -MP -Iinclude -I$(B) -Isched $< -o $@ $(LDFLAGS) -lbpf -lelf -lz -lm -ludev

clean:
	rm -rf $(B)

-include $(wildcard $(B)/*.d)

.PHONY: all clean
