include backends/posix_file_io/posix_file_io.mk
include engine/engine.mk

UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

ifndef SEED_BASE 
SEED_BASE := $(shell date +%s)
endif
SEEDS := $(shell seq -f '%.0f' $(SEED_BASE) $$(($(SEED_BASE) + 11)))
SEED_RUNS := $(SEEDS:%=seed-%)

ifndef SEED
	SEED := $(shell date +%s)
endif

CFLAGS := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wwrite-strings \
		  -Wconversion -Wsign-conversion -Wstrict-prototypes \
		  -Wmissing-prototypes -Wvla -Werror \
		  -g -fno-omit-frame-pointer \
		  $(ENGINE_CFLAGS) \
		  $(ENGINE_INC) $(ENGINE_TEST_INC) $(POSIX_FILE_IO_INC) $(POSIX_FILE_IO_TEST_INC)

ifeq ($(UNAME_M),x86_64)
CFLAGS += -msse4.2
endif

CRC ?= hw

ifeq ($(CRC),sw) 
CFLAGS += -DSPRAWL_CRC_SOFTWARE
endif

CFLAGS_DEBUG := -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined
CFLAGS_PERF := -O2
CFLAGS_GDB := -O0

HDR := $(ENGINE_HDR) $(ENGINE_TEST_HDR) $(POSIX_FILE_IO_HDR) $(POSIX_FILE_IO_TEST_HDR) 

CORE_SRC := $(ENGINE_SRC) $(ENGINE_TEST_SRC) hosts/test/test_main.c
BENCH_SRC := $(ENGINE_SRC) hosts/test/bench_main.c
POSIX_FILE_IO_BIN_SRC := $(ENGINE_SRC) $(POSIX_FILE_IO_SRC) $(POSIX_FILE_IO_TEST_SRC) hosts/test/test_posix_file_io_main.c

DEBUG := build/native/debug_$(CRC)
PERF := build/native/perf_$(CRC)
GDB := build/native/gdb_$(CRC)
BENCH := build/native/bench_$(CRC)

ENGINE_OBJ := $(ENGINE_SRC:%.c=$(DEBUG)/%.o)
ALLOWED_SYMS := ^(__asan_.*|__ubsan_.*|memcpy|memmove|memset|memcmp|sprawl_panic)$$

ifeq ($(UNAME_S),Darwin)
NM_SYMS = nm -u -j $< | sed 's/^_//'
define DEBUG_CMD
lldb ./$(GDB)/$$b --batch --no-lldbinit \
	-o "settings set target.max-children-count 3" \
	-o "b sprawl_panic" \
	-o "process launch -o /dev/null -- $(SEED)" \
	-o "bt 5" -o "up" -o "source list" -o "frame variable -D 1" \
	$(if $(P),-o "p $(P)") \
	-o "kill"
endef
else 
NM_SYMS = nm -u -f just-symbols $<
define DEBUG_CMD
gdb ./$(GDB)/$$b -q --batch -nh \
	-ex "set debuginfod enabled off" \
	-ex "set confirm off" \
	-ex "set print address off" \
	-ex "set print pretty off" \
	-ex "set print max-depth 1" \
	-ex "set print elements 3" \
	-ex "set style enabled on" \
	-ex "b sprawl_panic" \
	-ex "run $(SEED) > /dev/null" \
	-ex "bt 5" -ex "up" -ex "list" -ex "info args" -ex "info locals" \
	$(if $(P),-ex "set print max-depth unlimited" -ex "set print pretty on" -ex "p $(P)") \
	-ex "kill"
endef
endif

BINS := test_core test_posix_file_io

$(DEBUG)/test_core: $(CORE_SRC:%.c=$(DEBUG)/%.o)
$(DEBUG)/test_posix_file_io: $(POSIX_FILE_IO_BIN_SRC:%.c=$(DEBUG)/%.o)
$(PERF)/test_core: $(CORE_SRC:%.c=$(PERF)/%.o)
$(PERF)/test_posix_file_io: $(POSIX_FILE_IO_BIN_SRC:%.c=$(PERF)/%.o)
$(GDB)/test_core: $(CORE_SRC:%.c=$(GDB)/%.o)
$(GDB)/test_posix_file_io: $(POSIX_FILE_IO_BIN_SRC:%.c=$(GDB)/%.o)

$(DEBUG)/engine_all.o: $(ENGINE_OBJ)
	ld -r $^ -o $@



check-syms: $(DEBUG)/engine_all.o 
	@! $(NM_SYMS) | grep -Ev '$(ALLOWED_SYMS)'

$(DEBUG)/%.o: %.c $(HDR)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(CFLAGS_DEBUG) -DSPRAWL_PROFILE_TEST -c $< -o $@

$(DEBUG)/test_%:
	$(CC) $(CFLAGS) $(CFLAGS_DEBUG) $^ -o $@ 

$(PERF)/%.o: %.c $(HDR)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(CFLAGS_PERF) -DSPRAWL_PROFILE_TEST -c $< -o $@

$(PERF)/test_%:
	$(CC) $(CFLAGS) $(CFLAGS_PERF) $^ -o $@ 

$(GDB)/%.o: %.c $(HDR)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(CFLAGS_GDB) -DSPRAWL_PROFILE_TEST -c $< -o $@

$(GDB)/test_%:
	$(CC) $(CFLAGS) $(CFLAGS_GDB) $^ -o $@ 

$(BENCH)/%.o: %.c $(HDR)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(CFLAGS_PERF) -DSPRAWL_PROFILE_BROWSER -c $< -o $@

$(BENCH)/bench: $(BENCH_SRC:%.c=$(BENCH)/%.o)
	$(CC) $(CFLAGS) $(CFLAGS_PERF) $^ -lm -o $@ 

test: $(BINS:%=$(DEBUG)/%) 
	for b in $(BINS); do \
		ASAN_OPTIONS=handle_abort=1 ./$(DEBUG)/$$b $(SEED) || { \
			$(MAKE) -f hosts/test/test.mk $(GDB)/$$b && $(DEBUG_CMD); \
			exit 1; \
		}; \
	done

# test: $(BINS:%=$(DEBUG)/%) 
# 	for b in $^; do ASAN_OPTIONS=handle_abort=1	./$$b $(SEED) || exit 1; done

test-perf: $(BINS:%=$(PERF)/%)
	for b in $^; do ./$$b $(SEED) || exit 1; done

# test-gdb: $(BINS:%=$(GDB)/%)
# 	for b in $^; do gdb ./$$b -q --batch -nh -return-child-result -ex "set debuginfod enabled off" -ex "b sprawl_panic" -ex "run $(SEED) > /dev/null" -ex "bt full 5" -ex "kill" || exit 1; done

bench: $(BENCH)/bench
	./$(BENCH)/bench $(ARGS)

check: $(BINS:%=$(DEBUG)/%) check-syms $(BENCH)/bench

seeds: $(SEED_RUNS)
	@echo "$(words $(SEEDS)) seeds passed"

$(SEED_RUNS): seed-%: $(BINS:%=$(DEBUG)/%)
	@for b in $^; do ASAN_OPTIONS=handle_abort=1 ./$$b $* > /dev/null || exit 1; done; echo "seed $* ok"

clean:
	rm -rf build/

.PHONY: check clean seeds test test-perf bench check-syms
