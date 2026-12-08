# C core for the CS370 term project. Python lives in sensors/ and tests/*.py.
CC      ?= cc
OPT     ?= -O2 -g
CFLAGS  := $(OPT) -std=c17 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -Isrc/common
LDLIBS  :=
BUILD   := build

COMMON  := src/common/crc32.c src/common/ipc.c
HEADERS := $(wildcard src/common/*.h)
BINS    := $(BUILD)/sensord $(BUILD)/hub $(BUILD)/store $(BUILD)/supervisor $(BUILD)/rollup
TESTS   := $(BUILD)/test_crc32 $(BUILD)/test_record $(BUILD)/test_ipc \
           $(BUILD)/test_hub_queue $(BUILD)/test_hub $(BUILD)/test_seglog \
           $(BUILD)/test_store $(BUILD)/test_sensord $(BUILD)/test_dht_iio \
           $(BUILD)/test_light_i2c $(BUILD)/test_rollup $(BUILD)/test_rollup_daemon

.PHONY: all test asan clean

# Profile library (src/profile/): plain C with no IPC, so profilecheck is built
# without the common sources (it also builds on a dev Mac, where the Python
# tests need it). BINS/TESTS are extended here because `all` reads BINS below.
PROFILE_SRCS := src/profile/profile.c
PROFILE_HDRS := src/profile/profile.h
BINS  += $(BUILD)/profilecheck
TESTS += $(BUILD)/test_profile
$(BUILD)/profilecheck: src/profile/main.c $(PROFILE_SRCS) $(PROFILE_HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/profile -o $@ $(filter %.c,$^) $(LDLIBS)
$(BUILD)/test_profile: $(PROFILE_SRCS) $(PROFILE_HDRS)
$(BUILD)/test_profile: CFLAGS += -Isrc/profile
# Analysis binary and test (rules further down, after ROLLUP_SRCS).
BINS  += $(BUILD)/analysis
TESTS += $(BUILD)/test_analysis $(BUILD)/test_analysis_daemon

all: $(BINS)

# Per-binary extra sources; the pattern rules below compile every .c prerequisite.
# Hub sources besides main.c, shared by the hub and every test that links them.
# A new hub binary or test lists $(HUB_SRCS) $(HUB_HDRS) here instead of
# repeating file names (issue #45).
HUB_SRCS := src/hub/queue.c
HUB_HDRS := src/hub/queue.h
$(BUILD)/hub $(BUILD)/test_hub_queue: $(HUB_SRCS) $(HUB_HDRS)
$(BUILD)/test_hub_queue: CFLAGS += -Isrc/hub
# test_hub runs the real hub binary.
$(BUILD)/test_hub: $(BUILD)/hub
$(BUILD)/test_hub: CFLAGS += -DHUB_BIN='"$(BUILD)/hub"'
$(BUILD)/store: src/store/seglog.c src/store/seglog.h
$(BUILD)/test_seglog: src/store/seglog.c src/store/seglog.h
$(BUILD)/test_seglog: CFLAGS += -Isrc/store
# Rollup sources besides main.c, shared by the daemon and its tests. It only
# includes the store's seglog.h (segment header layout); it never links seglog.c.
ROLLUP_SRCS := src/rollup/rollup.c
ROLLUP_HDRS := src/rollup/rollup.h src/store/seglog.h
$(BUILD)/rollup: $(ROLLUP_SRCS) $(ROLLUP_HDRS)
$(BUILD)/rollup: CFLAGS += -Isrc/rollup -Isrc/store
$(BUILD)/test_rollup: $(ROLLUP_SRCS) $(ROLLUP_HDRS)
$(BUILD)/test_rollup: CFLAGS += -Isrc/rollup -Isrc/store
$(BUILD)/test_rollup: LDLIBS += -lm
# test_rollup_daemon runs the real rollup binary and decodes its rows with the library.
$(BUILD)/test_rollup_daemon: $(ROLLUP_SRCS) $(ROLLUP_HDRS) $(BUILD)/rollup
$(BUILD)/test_rollup_daemon: CFLAGS += -Isrc/rollup -Isrc/store -DROLLUP_BIN='"$(BUILD)/rollup"'
# Analysis (docs/design/10-analysis.md): reads rollup rows and the active
# profile, so it links both libraries; the tests link only analysis.c.
ANALYSIS_SRCS := src/analysis/analysis.c
ANALYSIS_HDRS := src/analysis/analysis.h
$(BUILD)/analysis: $(ANALYSIS_SRCS) $(ANALYSIS_HDRS) $(ROLLUP_SRCS) $(ROLLUP_HDRS) \
                   $(PROFILE_SRCS) $(PROFILE_HDRS)
$(BUILD)/analysis: CFLAGS += -Isrc/analysis -Isrc/rollup -Isrc/store -Isrc/profile
$(BUILD)/analysis: LDLIBS += -lm
$(BUILD)/test_analysis: $(ANALYSIS_SRCS) $(ANALYSIS_HDRS)
$(BUILD)/test_analysis: CFLAGS += -Isrc/analysis
$(BUILD)/test_analysis: LDLIBS += -lm
# test_analysis_daemon runs the real analysis binary on rows written with the rollup library.
$(BUILD)/test_analysis_daemon: $(ROLLUP_SRCS) $(ROLLUP_HDRS) $(BUILD)/analysis
$(BUILD)/test_analysis_daemon: CFLAGS += -Isrc/rollup -Isrc/store -DANALYSIS_BIN='"$(BUILD)/analysis"'
$(BUILD)/test_analysis_daemon: LDLIBS += -lm
# test_store runs the real store binary.
$(BUILD)/test_store: src/store/seglog.h $(BUILD)/store
$(BUILD)/test_store: CFLAGS += -Isrc/store -DSTORE_BIN='"$(BUILD)/store"'
# sensord's fake generator needs libm (sin, lround).
$(BUILD)/sensord: src/sensord/dht_iio.c src/sensord/dht_iio.h \
                  src/sensord/light_i2c.c src/sensord/light_i2c.h
$(BUILD)/sensord: LDLIBS += -lm
$(BUILD)/test_sensord: LDLIBS += -lm
# test_sensord runs the real sensord binary.
$(BUILD)/test_sensord: $(BUILD)/sensord
$(BUILD)/test_sensord: CFLAGS += -DSENSORD_BIN='"$(BUILD)/sensord"'
$(BUILD)/test_dht_iio: src/sensord/dht_iio.c src/sensord/dht_iio.h
$(BUILD)/test_dht_iio: CFLAGS += -Isrc/sensord
$(BUILD)/test_light_i2c: src/sensord/light_i2c.c src/sensord/light_i2c.h
$(BUILD)/test_light_i2c: CFLAGS += -Isrc/sensord
$(BUILD)/test_light_i2c: LDLIBS += -lm

$(BUILD)/%: src/%/main.c $(COMMON) $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(BUILD)/test_%: tests/c/test_%.c $(COMMON) $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(BUILD):
	mkdir -p $@

test: $(TESTS)
	@for t in $(TESTS); do $$t || exit 1; done

# Same tests under AddressSanitizer + UBSan, in a separate build dir.
asan:
	$(MAKE) clean
	$(MAKE) test BUILD=build-asan OPT="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer"

clean:
	rm -rf build build-asan
