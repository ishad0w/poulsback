# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

PYTHON ?= python3
BUILD_DIR ?= build
# Explicitly provision the pinned archives and tools with fetch-check-inputs.
INPUTS ?= build/inputs
CHECK_INPUTS = --inputs "$(abspath $(INPUTS))" --build-dir "$(abspath $(BUILD_DIR))"
export PATH := $(abspath $(BUILD_DIR))/check-tools/bin:$(PATH)
JOBS ?= 5
# The host CPU suites' time limits (600 s for a suite, 120-300 s for one command) multiply by
# CPU_TIME_SCALE, a whole number, on a slow host such as a CI runner.
CPU_TIME_SCALE ?= 1
export POULSBACK_CPU_TIME_SCALE := $(CPU_TIME_SCALE)
# The kernel step of check-quality. KERNEL=auto (the default): tools/kernel_paths.py decides from
# the changes against the merge base with main (staged, unstaged and untracked included; yes when
# it cannot tell); the pre-commit hook passes its staged verdict. yes runs the module gate (the
# module against the locked Linux tree after modules_prepare, cached in BUILD_DIR), no skips it.
# Only check-kernel and the kernel packaging build build the full kernel.
KERNEL ?= auto
# The kernel series of check-series: every one with an input directory.
SERIES ?= $(notdir $(patsubst %/sources.lock.json,%,$(wildcard kernel/linux/*/sources.lock.json)))
# Git exports its repository to what it runs (a hook, `rebase --exec`, `bisect run`). The gates
# read the checkout by path (`git -C`), which GIT_DIR would override.
unexport $(filter GIT_%,$(.VARIABLES))

.PHONY: all build-va vc1-vlc check test fetch-check-inputs check-format-tools check-all test-all check-format check-shell check-actions check-ubsan check-fs-backend-asan check-project check-project-tests check-tool-tests check-userspace check-gallium check-quality check-kernel check-mk check-msvdx-fw check-reach check-series fetch-series check-display-modeset check-display-gtt check-gem-policy reconcile coverage lint format format-check help

all: check

# RASTER_LIB: the same tree's Mesa libpoulsback.a (packaging/tools/build-graphics.sh builds both).
build-va:
	$(PYTHON) -I -B tools/build-va.py --output $(BUILD_DIR)/va --raster-lib "$(RASTER_LIB)"

# Regenerates src/video/msvdx_vlc_vc1_codes.{c,h} from src/video/vc1-vlc/.
vc1-vlc:
	$(PYTHON) -I -B tools/vc1-vlc-gen.py

lint: check-format-tools
	$(PYTHON) -I -B tools/style.py lint $(FILES)

format: check-format-tools
	$(PYTHON) -I -B tools/style.py format $(FILES)

format-check: check-format-tools
	$(PYTHON) -I -B tools/style.py format-check $(FILES)

# One check or test per build directory at a time. Independent callers can pass
# build directories of their own.
define run-suites
	@mkdir -p "$(BUILD_DIR)" && flock "$(BUILD_DIR)/.check.lock" \
		$(MAKE) --no-print-directory -j$(JOBS) --output-sync=target $(1)
endef

check:
	$(call run-suites,check-all)

test:
	$(call run-suites,test-all)

fetch-check-inputs:
	$(PYTHON) -I -B tools/check-inputs.py fetch $(CHECK_INPUTS)

check-format-tools:
	@$(PYTHON) -I -B tools/check-inputs.py tools $(CHECK_INPUTS)

# Keep the timed CPU suites separate from the linked product builds.
check-all: test-all check-format check-shell check-actions check-project
	$(MAKE) --no-print-directory check-quality

test-all: check-project-tests check-tool-tests check-userspace check-mk check-msvdx-fw check-gallium

check-mk:
	$(PYTHON) -I -B tools/check-mk.py

check-msvdx-fw:
	$(PYTHON) -I -B tools/check-msvdx-fw.py

# Every C, C++ and Python source of ours; tools/style.py lists the vendored ones it leaves alone.
check-format: check-format-tools
	$(PYTHON) -I -B tools/style.py format-check --all

# Every shell script of ours, fragments without a shebang included.
check-shell: check-format-tools
	$(PYTHON) -I -B tools/style.py shellcheck --all

# The GitHub workflows, with ShellCheck on their run: blocks.
check-actions: check-format-tools
	$(PYTHON) -I -B tools/style.py actionlint

check-userspace:
	@libva=$$($(PYTHON) -I -B tools/check-inputs.py libva-headers $(CHECK_INPUTS)) && \
		timeout --kill-after=10s $$((600 * $(CPU_TIME_SCALE)))s $(PYTHON) -I -B tools/check-userspace.py \
		$(BUILD_DIR)/userspace "$$libva"

# The Gallium driver's host fixtures, built in the locked Mesa with its build-tests option, and the
# price of a plain draw (tools/quality.py gallium); check-quality reuses that Mesa tree.
check-gallium: check-format-tools
	$(PYTHON) -I -B tools/quality.py gallium $(CHECK_INPUTS) --jobs $(JOBS)

check-quality: check-format-tools
	@kernel='$(KERNEL)'; case "$$kernel" in \
		auto) kernel=$$($(PYTHON) -I -B tools/kernel_paths.py changed) || kernel=yes ;; \
		yes|no) ;; \
		*) echo "KERNEL=$$kernel: use auto, yes or no" >&2; exit 2 ;; \
	esac; \
	echo "check-quality: module gate $$kernel (KERNEL=$(KERNEL))"; \
	$(PYTHON) -I -B tools/quality.py check $(CHECK_INPUTS) --jobs $(JOBS) --kernel $$kernel

# The quality gates with the full kernel (bzImage and modules) built, whatever KERNEL says.
check-kernel: check-format-tools
	$(PYTHON) -I -B tools/quality.py check $(CHECK_INPUTS) --jobs $(JOBS) --kernel full

# On each kernel series of SERIES (all by default), whose sources fetch-series downloads: the
# module built as the module gate builds it, and the patch and display checks. make check covers
# the packaged series only.
fetch-series: $(addprefix fetch-series-,$(SERIES))
check-series: $(addprefix check-series-,$(SERIES))

fetch-series-%:
	$(PYTHON) -I -B tools/check-inputs.py fetch --series $* $(CHECK_INPUTS)

check-series-%:
	$(PYTHON) -I -B tools/quality.py series --series $* $(CHECK_INPUTS) --jobs $(JOBS)
	@source=$$($(PYTHON) -I -B tools/check-inputs.py linux-source --series $* $(CHECK_INPUTS)) && \
		POULSBACK_CHECK_LINUX_SOURCE="$$source" \
		$(PYTHON) -I -B tests/project/test_kernel_patch.py

# Slow reachability gates use the module gate's build and the Mesa and DDX links.
check-reach: check-format-tools
	$(PYTHON) -I -B tools/quality.py reach $(CHECK_INPUTS) --jobs $(JOBS)

# The display path's register log against tests/kernel/display-modeset.golden
# (docs/development/tests.md); the project tests also run it when the locked source is prepared.
# LINUX_SOURCE: the locked Linux source; OUTPUT: a new directory.
check-display-modeset:
	$(PYTHON) -I -B tools/check-display-modeset.py --linux-source $(LINUX_SOURCE) --output $(OUTPUT)

# The patched display GTT and resume bodies on RAM edges (tests/kernel/test_display_gtt.c);
# LINUX_SOURCE: the locked Linux source; OUTPUT: a new directory; I386=--i386 for the 32-bit build.
check-display-gtt:
	$(PYTHON) -I -B tools/check-display-gtt.py --linux-source $(LINUX_SOURCE) --output $(OUTPUT) $(I386)

# The compiled GEM entrypoint bodies under CPU policy models (tests/kernel/test_legacy_gem.c), in
# a native i386 environment; KERNEL_BUILD: a fresh tools/build-kernel.py output; OUTPUT: a new directory.
check-gem-policy:
	$(PYTHON) -I -B tools/check-gem-policy.py --kernel-build $(KERNEL_BUILD) --output $(OUTPUT)

# Reconcile merged quality debt entries: deletes and lowers only.
reconcile: check-format-tools
	$(PYTHON) -I -B tools/quality.py reconcile $(CHECK_INPUTS) --jobs $(JOBS)

check-ubsan:
	timeout --kill-after=10s $$((600 * $(CPU_TIME_SCALE)))s $(PYTHON) -I -B tools/build-userspace.py --build-target host --output $(BUILD_DIR)/ubsan --flavor ubsan

# The fragment compiler's suite under AddressSanitizer: minutes, so not part of `make check`.
check-fs-backend-asan:
	$(PYTHON) -I -B tools/build-userspace.py --build-target host --output $(BUILD_DIR)/asan --flavor asan --component fs-backend

check-project:
	$(PYTHON) -I -B tools/check-project.py check

check-project-tests: check-format-tools
	@source=$$($(PYTHON) -I -B tools/check-inputs.py linux-source $(CHECK_INPUTS)) && \
		POULSBACK_CHECK_LINUX_SOURCE="$$source" $(PYTHON) -I -B -m unittest discover -s tests/project -p 'test_*.py'

check-tool-tests: check-format-tools
	$(PYTHON) -I -B -m unittest discover -s tests/unit -p 'test_*.py'

# The host suites and the Gallium fixtures under gcov and, with LINUX_SOURCE, the display
# fixtures; the reach gates run in the same build.
coverage: check-format-tools
	$(PYTHON) -I -B tools/coverage.py check $(CHECK_INPUTS) --jobs $(JOBS) $(if $(LINUX_SOURCE),--linux-source $(LINUX_SOURCE))

help:
	@echo 'make lint / format / format-check: FILES="path ..." or staged sources; developer tools only'
	@echo 'make check: host tests, documentation, source formatting, ShellCheck and product quality gates;'
	@echo '  KERNEL=auto (default) adds the module gate when the change touches a kernel path (tools/kernel_paths.py); KERNEL=yes|no overrides'
	@echo 'make test: Python, locked Linux display fixtures, strict/UBSAN host CPU suites, microkernel and MSVDX firmware image checks and the Gallium fixtures'
	@echo 'make fetch-check-inputs: download locked archives and tooling wheels to INPUTS (default build/inputs)'
	@echo 'make check-kernel: the quality gates with the full kernel built; make check, the pre-commit hook and check-reach build only the module'
	@echo 'make check-fs-backend-asan: the fragment compiler suite under AddressSanitizer, which make check leaves out'
	@echo 'make check-reach: product-link reachability and LTO gates; make coverage: those plus per-function coverage'
	@echo 'make fetch-series / check-series [SERIES="6.6 6.12"]: the kernel series (all by default) downloaded; the module and the display checks on each'
	@echo 'make check-display-modeset LINUX_SOURCE=<locked Linux source> OUTPUT=<new dir>: the display register log against its golden file'
	@echo 'make check-display-gtt LINUX_SOURCE=<locked Linux source> OUTPUT=<new dir> [I386=--i386]: the patched display GTT on RAM edges'
	@echo 'make check-gem-policy KERNEL_BUILD=<build-kernel output> OUTPUT=<new dir>: the compiled GEM bodies, native i386 only'
	@echo 'Kernel, Mesa and DDX build routes are described in docs/development/building.md'
