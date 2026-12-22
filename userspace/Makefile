CC ?= gcc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2 -Werror
CHECK_CFLAGS ?= -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2 -Werror
HARDENING_CFLAGS ?= -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fPIE
HARDENING_LDFLAGS ?= -Wl,-z,relro,-z,now -Wl,-z,noexecstack -pie
LDLIBS ?= -lm

TARGET := ../orchestra_paper_cpu_demo/orchestra_paper_cpu
RUNTIME := runtime
SOURCES := $(sort $(wildcard $(RUNTIME)/*.c))
HEADERS := $(wildcard $(RUNTIME)/*.h ../kernel/sched_ext/include/*.h)

all: $(TARGET)

$(TARGET): $(SOURCES) $(HEADERS) Makefile
	$(CC) $(CFLAGS) $(HARDENING_CFLAGS) $(HARDENING_LDFLAGS) \
		-o $@ $(SOURCES) $(LDLIBS)

# scripts/build.sh supplies a private temporary destination in a checked
# external directory. The ordinary target retains the historical demo path.
external:
	@test -n "$$ORCHESTRA_RUNTIME_OUTPUT"
	$(CC) $(CFLAGS) $(HARDENING_CFLAGS) $(HARDENING_LDFLAGS) \
		-o "$$ORCHESTRA_RUNTIME_OUTPUT" $(SOURCES) $(LDLIBS)

check:
	$(CC) $(CHECK_CFLAGS) -Wmissing-prototypes -fsyntax-only $(SOURCES)
	$(CC) $(CHECK_CFLAGS) -fsyntax-only $(TARGET).c
	@if command -v clang >/dev/null 2>&1; then \
		clang $(CHECK_CFLAGS) -Wmissing-prototypes -fsyntax-only $(SOURCES) && \
		clang $(CHECK_CFLAGS) -fsyntax-only $(TARGET).c; \
	fi

clean:
	rm -f $(TARGET)

.PHONY: all external check clean
