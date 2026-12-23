CC ?= gcc
ORCHESTRA_BUILD_DIR ?= /var/tmp/orchestra-os-build-$(shell id -u)
ORCHESTRA_INCLUDE_DIR := kernel/sched_ext/include
ORCHESTRA_BRIDGE_DIR := kernel/sched_ext/bridge
LIBBPF_CFLAGS ?= $(shell pkg-config --cflags libbpf 2>/dev/null)
LIBBPF_LIBS ?= $(shell pkg-config --libs libbpf 2>/dev/null || echo '-lbpf -lelf -lz')
ORCHESTRA_HARDENING_CFLAGS ?= -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fPIE
ORCHESTRA_HARDENING_LDFLAGS ?= -Wl,-z,relro,-z,now -Wl,-z,noexecstack -pie

.PHONY: all userspace bridge product kernel-bpf check test test-unit \
	test-integration security-test package clean clean-product

all: userspace

userspace:
	$(MAKE) -C userspace

bridge:
	@case "$(ORCHESTRA_BUILD_DIR)" in ""|/) echo "refusing to use the filesystem root as a build directory" >&2; exit 2 ;; /*) ;; *) echo "ORCHESTRA_BUILD_DIR must be absolute" >&2; exit 2 ;; esac
	@case "$(ORCHESTRA_BUILD_DIR)" in $(CURDIR)|$(CURDIR)/*) echo "refusing build output inside repository" >&2; exit 2 ;; esac
	@bash -c '. "$(CURDIR)/scripts/path_safety.sh" && orchestra_ensure_private_dir "$$1"' -- "$(ORCHESTRA_BUILD_DIR)"
	@[ ! -L "$(ORCHESTRA_BUILD_DIR)/orchestra_bridge" ] && [ ! -L "$(ORCHESTRA_BUILD_DIR)/orchestra_loader" ]
	$(CC) -O2 -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow \
		-Wformat=2 -Werror $(ORCHESTRA_HARDENING_CFLAGS) \
		-I"$(ORCHESTRA_INCLUDE_DIR)" \
		"$(ORCHESTRA_BRIDGE_DIR)"/src/*.c \
		-o "$(ORCHESTRA_BUILD_DIR)/orchestra_bridge" \
		$(ORCHESTRA_HARDENING_LDFLAGS)
	@if printf '#include <bpf/libbpf.h>\n' | $(CC) $(LIBBPF_CFLAGS) -E - >/dev/null 2>&1; then \
		$(CC) -O2 -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow \
			-Wformat=2 -Werror $(ORCHESTRA_HARDENING_CFLAGS) \
			$(LIBBPF_CFLAGS) -I"$(ORCHESTRA_INCLUDE_DIR)" \
			"kernel/sched_ext/loader/orchestra_loader.c" \
			-o "$(ORCHESTRA_BUILD_DIR)/orchestra_loader" \
			$(ORCHESTRA_HARDENING_LDFLAGS) $(LIBBPF_LIBS); \
	else \
		echo "BLOCKED_MISSING_LIBBPF_HEADERS: bridge built; loader deferred"; \
	fi
	@chmod 0755 "$(ORCHESTRA_BUILD_DIR)/orchestra_bridge"
	@if [ -e "$(ORCHESTRA_BUILD_DIR)/orchestra_loader" ]; then chmod 0755 "$(ORCHESTRA_BUILD_DIR)/orchestra_loader"; fi

product:
	+ORCHESTRA_BUILD_DIR="$(ORCHESTRA_BUILD_DIR)" bash scripts/build.sh --userspace --bridge

package:
	@bash packaging/build-package.sh \
		--format "$${FORMAT:-deb}" \
		--distro "$${DISTRO:-local}" \
		--output "$${OUTPUT:-/tmp/orchestra-os-packages}" \
		--build-dir "$${ORCHESTRA_BUILD_DIR:-/var/tmp/orchestra-os-build-$$(id -u)}"

.PHONY: kernel-fair kernel-fair-adaptive test-fair fair-report
kernel-bpf: SERVICE_MODE=baseline
kernel-fair: SERVICE_MODE=fair
kernel-fair-adaptive: SERVICE_MODE=adaptive
kernel-bpf kernel-fair kernel-fair-adaptive:
	ORCHESTRA_SERVICE_MODE="$(SERVICE_MODE)" ORCHESTRA_BUILD_DIR="$(ORCHESTRA_BUILD_DIR)" \
		bash kernel/sched_ext/scripts/build_scheduler.sh

CHECK_FLAGS := -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2 -Werror
CHECK_SHELL := scripts/orchestra scripts/*.sh packaging/*.sh packaging/openrc/orchestra \
	examples/*/*.sh benchmarks/*/*.sh kernel/sched_ext/scripts/*.sh tests/*/*.sh

.PHONY: check-c check-scripts check-contracts
check: check-c check-scripts check-contracts

check-c:
	$(MAKE) -C userspace check
	@set -e; for compiler in "$(CC)" $$(command -v clang || true); do \
		"$$compiler" $(CHECK_FLAGS) -Wmissing-prototypes -fsyntax-only \
			-I"$(ORCHESTRA_INCLUDE_DIR)" "$(ORCHESTRA_BRIDGE_DIR)"/src/*.c; \
		"$$compiler" $(CHECK_FLAGS) -fsyntax-only \
			kernel/sched_ext/scripts/fixed_work.c kernel/sched_ext/orchestra_scx.c \
			tests/integration/test_signal_publication_integration.c; \
		for mode in 0 1; do \
			"$$compiler" $(CHECK_FLAGS) -fsyntax-only -pthread \
				-DORCHESTRA_SIGNAL_PUBLICATION_LEGACY=$$mode \
				tools/benchmark/signal_publication_microbenchmark.c; \
		done; \
	done
	@if printf '#include <bpf/libbpf.h>\n' | $(CC) $(LIBBPF_CFLAGS) -E - >/dev/null 2>&1; then \
		set -e; for mode in 0 1 2; do \
			$(CC) $(CHECK_FLAGS) $(LIBBPF_CFLAGS) -I"$(ORCHESTRA_INCLUDE_DIR)" \
				-DORCHESTRA_FAIR=$$mode -fsyntax-only kernel/sched_ext/loader/orchestra_loader.c; \
		done; \
	fi

check-scripts:
	@set -e; for script in $(CHECK_SHELL); do bash -n "$$script"; done
	@PYTHONPYCACHEPREFIX=/tmp/orchestra-os-check-pyc \
		python3 -m py_compile scripts/*.py tools/*/*.py tests/*/*.py benchmarks/*/*.py
	@if command -v shellcheck >/dev/null 2>&1; then \
		shellcheck tests/unit/run.sh tests/integration/run.sh; \
	fi

check-contracts:
	@python3 live/test_checks.py
	@set -e; for file in experiments/manifests/*.json experiments/schemas/*.json \
		config/examples/*.json; do python3 -m json.tool "$$file" >/dev/null; done
	@python3 tests/unit/test_module_boundaries.py
	@python3 scripts/check-doc-links.py
	@scripts/security-scan.sh

fair-report:
	@bash tests/unit/run_fair.sh --report

test-fair:
	@bash tests/unit/run_fair.sh

test-unit:
	./tests/unit/run.sh

test-integration:
	./tests/integration/run.sh

security-test:
	./tests/security/run.sh

test: check test-unit test-integration security-test

clean:
	$(MAKE) -C userspace clean

clean-product:
	@case "$(ORCHESTRA_BUILD_DIR)" in \
		/var/tmp/orchestra-os-build-*|/tmp/orchestra-os-build-*) ;; \
		*) echo "refusing to remove non-product build path: $(ORCHESTRA_BUILD_DIR)" >&2; exit 2 ;; \
	esac
	@if [ -e "$(ORCHESTRA_BUILD_DIR)" ] || [ -L "$(ORCHESTRA_BUILD_DIR)" ]; then \
		bash -c '. "$(CURDIR)/scripts/path_safety.sh" && orchestra_safe_existing_dir "$$1"' -- "$(ORCHESTRA_BUILD_DIR)"; \
		rm -rf -- "$(ORCHESTRA_BUILD_DIR)"; \
	fi
