#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (C) 2015 Intel Corporation.
#  All rights reserved.
#

SPDK_ROOT_DIR := $(abspath $(CURDIR)/../..)
include $(SPDK_ROOT_DIR)/mk/spdk.common.mk
include $(SPDK_ROOT_DIR)/mk/spdk.modules.mk
include $(SPDK_ROOT_DIR)/mk/spdk.app_vars.mk

SHLIB = libzvfs.so
TEST = zv_test

C_SRCS := zv_fs.c zv_hook.c

SPDK_LIB_LIST = $(ALL_MODULES_LIST) event event_bdev

LIBS += $(SPDK_LIB_LINKER_ARGS)

CLEAN_FILES = $(SHLIB) $(TEST)

all : $(SHLIB) $(TEST)
	@:

# SPDK/DPDK 静态链接进 so, zvfs.map 限定只导出本库的接口
$(SHLIB) : $(OBJS) $(SPDK_LIB_FILES) $(ENV_LIBS) zvfs.map
	$(Q)echo "  LINK $@"; \
	$(CC) -shared -o $@ $(LDFLAGS) -Wl,--version-script=zvfs.map \
		$(OBJS) $(LIBS) $(ENV_LDFLAGS) $(SYS_LIBS) -ldl

# 测试程序只用标准 POSIX 接口, 不链接 SPDK; 关闭 fortify 以免调用到未 hook 的 __*_chk
$(TEST) : zv_test.c
	$(Q)echo "  CC $@"; \
	$(CC) -g -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -U_FORTIFY_SOURCE -o $@ $< -pthread

clean :
	$(CLEAN_C) $(CLEAN_FILES)

include $(SPDK_ROOT_DIR)/mk/spdk.deps.mk
