HOSTS := test web

UNAME_S := $(shell uname -s)

JOBS :=
ifeq ($(UNAME_S),Darwin)
JOBS := $(shell sysctl -n hw.ncpu)
else 
JOBS := $(shell nproc)
endif


.PHONY: check clean seeds test test-perf bench web $(HOSTS:%=check-%)
.DEFAULT_GOAL = check
MAKEFLAGS += --no-print-directory

check: $(HOSTS:%=check-%)
	@hosts/web/node_modules/.bin/tsc --noEmit -p hosts/web


$(HOSTS:%=check-%): check-%:
	@$(MAKE) -j$(JOBS) -f hosts/$*/$*.mk check

clean test test-perf bench:
	@$(MAKE) -j$(JOBS) -f hosts/test/test.mk $@ 

seeds:
	@$(MAKE) -j$(JOBS) -f hosts/test/test.mk $(if $(filter 3.%,$(MAKE_VERSION)),,-O) -k seeds

web:
	@$(MAKE) -j$(JOBS) -f hosts/web/web.mk web
	@hosts/web/node_modules/.bin/tsc -p hosts/web
