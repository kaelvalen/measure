CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -Werror -std=c11 -fPIC -Inative/include
ASFLAGS ?= -fPIC
LDFLAGS ?= -lm -ldl

UNAME_M := $(shell uname -m)
ifeq ($(UNAME_M),x86_64)
    ARCH_SRC := native/src/arch_x86_64.S
else ifeq ($(UNAME_M),aarch64)
    ARCH_SRC := native/src/arch_arm64.S
else ifeq ($(UNAME_M),arm64)
    ARCH_SRC := native/src/arch_arm64.S
else
    $(error Unsupported architecture: $(UNAME_M))
endif

CORE_SRCS := \
    native/src/pmu.c \
    native/src/stats.c \
    native/src/probe.c \
    native/src/runner.c \
    native/src/micro.c

CORE_OBJS := $(CORE_SRCS:.c=.o) $(ARCH_SRC:.S=.o)
MAIN_OBJ  := native/src/main.o

BIN       := native/measure-core
SHLIB     := native/libmeasure_core.so
TEST_LIB  := native/tests/test_kernels.so
TEST_BIN  := native/tests/test_native

.PHONY: all native test test-native test-python clean

all: native

native: $(BIN) $(SHLIB)

native/src/%.o: native/src/%.c native/include/measure_core.h
	$(CC) $(CFLAGS) -c $< -o $@

native/src/%.o: native/src/%.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BIN): $(CORE_OBJS) $(MAIN_OBJ)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(SHLIB): $(CORE_OBJS)
	$(CC) -shared $^ -o $@ $(LDFLAGS)

$(TEST_LIB): native/tests/test_kernels.c
	$(CC) -O2 -Wall -Wextra -std=c11 -fPIC -shared $< -o $@

$(TEST_BIN): native/tests/test_native.c $(CORE_OBJS) native/include/measure_core.h
	$(CC) $(CFLAGS) native/tests/test_native.c $(CORE_OBJS) -o $@ $(LDFLAGS)

test-native: $(BIN) $(SHLIB) $(TEST_LIB) $(TEST_BIN)
	./$(TEST_BIN)

test-python: $(BIN) $(SHLIB) $(TEST_LIB)
	python3 -m unittest discover -s tests -v

test: test-native test-python

clean:
	rm -f $(CORE_OBJS) $(MAIN_OBJ) $(BIN) $(SHLIB) $(TEST_LIB) $(TEST_BIN)
