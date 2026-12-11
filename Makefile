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

# Reference headers are pinned in README.md.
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

# Baseline sched_ext ports (baselines/). Same toolchain flags as BWB.
MODEL_COMMON = baselines/common/model_common.bpf.h baselines/common/model_counters.h
MODEL_BPF_OBJS = build/floor.bpf.o build/cfs.bpf.o build/ule.bpf.o
MODEL_SKELS = $(MODEL_BPF_OBJS:.bpf.o=.skel.h)

build/floor.bpf.o: baselines/floor/floor.bpf.c
build/cfs.bpf.o: baselines/cfs/cfs.bpf.c baselines/cfs/cfs_policy.h
build/ule.bpf.o: baselines/ule/ule.bpf.c baselines/ule/ule_policy.h

$(MODEL_BPF_OBJS): $(MODEL_COMMON) build/vmlinux.h Makefile | check-scheduler-build
	$(BPF_CLANG) -g -O2 -target bpfel -D__BPF__ -D__TARGET_ARCH_arm64 \
		-isystem build -Ibaselines/common -Ibaselines/cfs -Ibaselines/ule -Iinclude \
		-I"$(SCX_HEADERS)" \
		`pkg-config --cflags libbpf` -c $(filter %.bpf.c,$^) -o $@

$(MODEL_SKELS): build/%.skel.h: build/%.bpf.o
	$(BPFTOOL) gen skeleton "$<" name $* > "$@.tmp"
	mv "$@.tmp" "$@"

build/sched-model: baselines/common/loader.c $(MODEL_SKELS) baselines/common/model_counters.h \
		baselines/cfs/cfs_policy.h baselines/ule/ule_policy.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Ibaselines/common -Ibaselines/cfs -Ibaselines/ule \
		-isystem build \
		-isystem "$(SCX_HEADERS)" `pkg-config --cflags libbpf` $< -o $@ \
		`pkg-config --libs libbpf`

.PHONY: models
models: check-scheduler-build build/sched-model

build/enroll: src/enroll.c | check-scheduler-build
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

CPU ?= 0
.PHONY: check-fair
check-fair: scheduler
	sh scripts/check-fair.sh "$(CPU)"

.PHONY: workloads
workloads: build/fibo build/synthetic build/suite build/pingpong build/threadtime build/childtime build/clocks

build/fibo: workloads/fibo.c workloads/fibo.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/synthetic: workloads/synthetic.c workloads/fibo.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -pthread $< -o $@

build/suite: workloads/suite.c workloads/harness.h workloads/fibo.h include/suite_math.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Iinclude -pthread $< -o $@ -lm

build/pingpong: workloads/pingpong.c workloads/harness.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -pthread $< -o $@

build/summarize-suite: analysis/summarize-suite.c include/suite_math.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Iinclude $< -o $@ -lm

build/summarize-apps: analysis/summarize-apps.c include/suite_math.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Iinclude $< -o $@ -lm

build/threadtime: analysis/threadtime.c workloads/harness.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/childtime: analysis/childtime.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/clocks: analysis/clocks.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/check_suite_math: tests/check_suite_math.c include/suite_math.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Iinclude $< -o $@ -lm

# Host checks for the baseline ports and the workload suite's arithmetic.
build/check_cfs: baselines/cfs/check_cfs.c baselines/cfs/cfs_policy.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Ibaselines/cfs $< -o $@

build/check_ule: baselines/ule/check_ule.c baselines/ule/ule_policy.h baselines/ule/ule_reference.c \
		include/suite_math.h
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) -Ibaselines/ule -Iinclude $< -o $@ -lm

.PHONY: check-models
check-models: build/check_suite_math build/check_cfs build/check_ule
	./build/check_suite_math
	./build/check_cfs
	./build/check_ule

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

build/summarize-calibration: analysis/summarize-calibration.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

build/aggregate: analysis/aggregate.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@ -lm

build/wake-latency: analysis/wake-latency.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARNINGS) $< -o $@

.PHONY: analysis check-analysis
analysis: build/summarize-synthetic build/summarize-database build/summarize-calibration \
	build/aggregate build/wake-latency build/check-trace build/summarize-suite build/summarize-apps

# Recompute saved fixtures and compare with frozen expected output. Runs on any host.
check-analysis: analysis
	sh tests/check-analysis.sh
