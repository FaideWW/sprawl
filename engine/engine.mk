ENGINE_DIR := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))

ENGINE_SRC := $(wildcard $(ENGINE_DIR)/store/*.c) $(wildcard $(ENGINE_DIR)/doc/*.c) $(wildcard $(ENGINE_DIR)/board/*.c)
ENGINE_HDR := $(wildcard $(ENGINE_DIR)/include/*.h) $(wildcard $(ENGINE_DIR)/store/*.h) $(wildcard $(ENGINE_DIR)/doc/*.h) $(wildcard $(ENGINE_DIR)/board/*.h)
ENGINE_INC := -I$(ENGINE_DIR)/store -I$(ENGINE_DIR)/doc -I$(ENGINE_DIR)/board -I$(ENGINE_DIR)/include

ENGINE_CFLAGS := -fno-math-errno -ffp-contract=off -fno-stack-protector

ENGINE_TEST_SRC := $(wildcard $(ENGINE_DIR)/test/*.c)
ENGINE_TEST_HDR := $(wildcard $(ENGINE_DIR)/test/*.h)
ENGINE_TEST_INC := -I$(ENGINE_DIR)/test
