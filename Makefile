obj-m += sbpipe.o

ifdef BUGGY_NO_LOCK
ccflags-y += -DSBPIPE_BUGGY_NO_LOCK
endif

KDIR ?= /home/thanhtai/linux-7.0.0
PWD  := $(shell pwd)

# Bien dich tinh chuong trinh test de chay doc lap trong may ao
TEST_CC      := gcc
TEST_CFLAGS  := -O2 -Wall -Wextra -pthread -static

QEMU_HOST ?= student@localhost
QEMU_PORT ?= 2222
QEMU_DIR  ?= ~/sbpipe_project

.PHONY: all module test buggy clean deploy

all: module test

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

buggy:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	$(MAKE) -C $(KDIR) M=$(PWD) BUGGY_NO_LOCK=1 modules
	mv sbpipe.ko /tmp/sbpipe_buggy.ko
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	mv /tmp/sbpipe_buggy.ko sbpipe_buggy.ko
	$(MAKE) -C $(KDIR) M=$(PWD) modules

test: test_sbpipe.c
	$(TEST_CC) $(TEST_CFLAGS) -o test_sbpipe test_sbpipe.c

deploy: all
	ssh -p $(QEMU_PORT) $(QEMU_HOST) "mkdir -p $(QEMU_DIR)"
	scp -P $(QEMU_PORT) sbpipe.ko test_sbpipe run_tests.sh $(QEMU_HOST):$(QEMU_DIR)/
	@if [ -f sbpipe_buggy.ko ]; then \
		scp -P $(QEMU_PORT) sbpipe_buggy.ko $(QEMU_HOST):$(QEMU_DIR)/; \
	fi

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f test_sbpipe sbpipe_buggy.ko
