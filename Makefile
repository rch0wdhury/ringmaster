# SPDX-License-Identifier: MIT
#
# make                         build the library, tests and examples
# make check                   run the tests (SCRATCH=dir for the test file)
# make LIBURING_DIR=/path      use a liburing source tree instead of pkg-config
# make STATIC=1                static binaries (for an initramfs or a container)
# make install PREFIX=/usr     the library, the header and a pkg-config file

CC      ?= cc
AR      ?= ar
BUILD   ?= build
SCRATCH ?= /var/tmp
PREFIX  ?= /usr/local
VERSION := $(shell awk '/define RM_VERSION_(MAJOR|MINOR|PATCH)/ {printf "%s%s", s, $$3; s = "."}' include/ringmaster.h)

CFLAGS  ?= -O2 -g
WARN    := -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes
ALL_CFLAGS := -std=gnu11 $(WARN) -Iinclude -Isrc $(CFLAGS)

ifdef LIBURING_DIR
URING_CFLAGS := -I$(LIBURING_DIR)/src/include
URING_LIBS   := $(LIBURING_DIR)/src/liburing.a
else
URING_CFLAGS := $(shell pkg-config --cflags liburing 2>/dev/null)
URING_LIBS   := $(shell pkg-config --libs liburing 2>/dev/null || echo -luring)
endif

ifdef STATIC
LDFLAGS += -static
endif

LIB   := $(BUILD)/libringmaster.a
OBJS  := $(BUILD)/ringmaster.o $(BUILD)/rm_policy.o
TESTS := $(BUILD)/test_policy $(BUILD)/test_lanes $(BUILD)/test_integrity
BINS  := $(BUILD)/rm_min $(BUILD)/rm_bench $(BUILD)/rm_bufmgr $(BUILD)/rm_thresh

all: $(LIB) $(TESTS) $(BINS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c include/ringmaster.h src/rm_policy.h | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(URING_CFLAGS) -c $< -o $@

$(LIB): $(OBJS)
	$(AR) rcs $@ $^

# the policy tests need no ring and no liburing at link time
$(BUILD)/test_policy: test/test_policy.c $(BUILD)/rm_policy.o test/test_util.h
	$(CC) $(ALL_CFLAGS) $(URING_CFLAGS) $< $(BUILD)/rm_policy.o $(LDFLAGS) -o $@

$(BUILD)/test_%: test/test_%.c $(LIB) test/test_util.h
	$(CC) $(ALL_CFLAGS) $(URING_CFLAGS) $< $(LIB) $(URING_LIBS) $(LDFLAGS) -o $@

$(BUILD)/rm_%: examples/rm_%.c examples/rm_common.h $(LIB)
	$(CC) $(ALL_CFLAGS) $(URING_CFLAGS) $< $(LIB) $(URING_LIBS) $(LDFLAGS) -lm -o $@

check: all
	sh scripts/run_tests.sh $(BUILD) $(SCRATCH)

install: $(LIB)
	install -D -m 644 $(LIB) $(DESTDIR)$(PREFIX)/lib/libringmaster.a
	install -D -m 644 include/ringmaster.h $(DESTDIR)$(PREFIX)/include/ringmaster.h
	mkdir -p $(DESTDIR)$(PREFIX)/lib/pkgconfig
	sed -e 's|@PREFIX@|$(PREFIX)|' -e 's|@VERSION@|$(VERSION)|' ringmaster.pc.in \
		> $(DESTDIR)$(PREFIX)/lib/pkgconfig/ringmaster.pc

clean:
	rm -rf $(BUILD)

.PHONY: all check install clean
