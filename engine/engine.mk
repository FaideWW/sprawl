ENGINE_DIR := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))

ENGINE_SRC := $(wildcard $(ENGINE_DIR)/store/*.c) $(wildcard $(ENGINE_DIR)/doc/*.c)
ENGINE_HDR := $(wildcard $(ENGINE_DIR)/store/*.h) $(wildcard $(ENGINE_DIR)/doc/*.h)
ENGINE_INC := -I$(ENGINE_DIR)/store -I$(ENGINE_DIR)/doc -I$(ENGINE_DIR)/include

ENGINE_CFLAGS := -fno-math-errno

ENGINE_TEST_SRC := $(wildcard $(ENGINE_DIR)/test/*.c)
ENGINE_TEST_HDR := $(wildcard $(ENGINE_DIR)/test/*.h)
ENGINE_TEST_INC := -I$(ENGINE_DIR)/test
