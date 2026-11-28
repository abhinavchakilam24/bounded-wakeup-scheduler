CC ?= cc
CFLAGS ?= -O2
C_WARNINGS = -std=c11 -Wall -Wextra -Werror -Wconversion -Wshadow

.PHONY: check-policy check-environment
check-policy: build/check_policy
	./build/check_policy

build/check_policy: tests/check_policy.c include/bwb_policy.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Iinclude $< -o $@

check-environment:
	sh scripts/check-environment.sh

# Reference headers are pinned in PROJECT_SPEC.md.
SCX_HEADERS ?= /opt/srpt-support/reference/scx-c-examples/scheds/include
BPF_CLANG ?= clang
BPFTOOL ?= bpftool
KERNEL_BTF ?= /sys/kernel/btf/vmlinux

.PHONY: scheduler check-scheduler-build
scheduler: check-scheduler-build build/bwb build/enroll

check-scheduler-build:
	@test "`uname -s`" = Linux && test "`uname -m`" = aarch64 || \
		{ echo 'Build the scheduler in the ARM64 Linux guest.' >&2; exit 1; }
	@test -n "$(SCX_HEADERS)" && test -r "$(SCX_HEADERS)/scx/common.bpf.h" || \
		{ echo 'Set SCX_HEADERS to the pinned scx-c-examples scheds/include.' >&2; exit 1; }
	@test -r "$(KERNEL_BTF)"

build/vmlinux.h: $(KERNEL_BTF)
	mkdir -p build
	$(BPFTOOL) btf dump file "$<" format c > "$@.tmp"
	mv "$@.tmp" "$@"

build/bwb.bpf.o: src/bwb.bpf.c include/bwb_trace.h include/bwb_policy.h build/vmlinux.h Makefile | check-scheduler-build
	$(BPF_CLANG) -g -O2 -target bpfel -D__BPF__ -D__TARGET_ARCH_arm64 \
		-isystem build -Iinclude -I"$(SCX_HEADERS)" `pkg-config --cflags libbpf` -c $< -o $@

build/bwb.skel.h: build/bwb.bpf.o
	$(BPFTOOL) gen skeleton "$<" name bwb > "$@.tmp"
	mv "$@.tmp" "$@"

build/bwb: src/bwb.c build/bwb.skel.h include/bwb_trace.h include/bwb_policy.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Iinclude -isystem build -isystem "$(SCX_HEADERS)" \
		`pkg-config --cflags libbpf` $< -o $@ `pkg-config --libs libbpf`

build/enroll: src/enroll.c | check-scheduler-build
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

CPU ?= 0
.PHONY: check-fair
check-fair: scheduler
	sh scripts/check-fair.sh "$(CPU)"

.PHONY: workloads
workloads: build/fibo build/synthetic

build/fibo: workloads/fibo.c workloads/fibo.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/synthetic: workloads/synthetic.c workloads/fibo.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -pthread $< -o $@

build/summarize-synthetic: analysis/summarize-synthetic.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/summarize-database: analysis/summarize-database.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/check-trace: analysis/check-trace.c include/bwb_trace.h include/bwb_policy.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Iinclude $< -o $@

build/exercise-scheduler: tests/exercise-scheduler.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

.PHONY: check-scheduler
check-scheduler: scheduler workloads build/check-trace build/exercise-scheduler
	sh scripts/check-scheduler.sh "$(RESULT_DIR)"
