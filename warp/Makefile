src := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
OUT ?= $(src)

CC ?= gcc
override CPPFLAGS += -D_GNU_SOURCE -I$(src)/include -I$(src)/src
override CFLAGS += -std=c11 -Wall -Wextra -Werror

WARPCTL_OBJS = \
	$(OUT)/util.o \
	$(OUT)/x25519.o \
	$(OUT)/netlink.o \
	$(OUT)/wg.o \
	$(OUT)/profile.o \
	$(OUT)/portal.o \
	$(OUT)/warpctl.o

PORTAL_OBJS = \
	$(OUT)/util.o \
	$(OUT)/netlink.o \
	$(OUT)/profile.o \
	$(OUT)/portal.o \
	$(OUT)/warp-portal.o

.PHONY: all clean
all: $(OUT)/warpctl $(OUT)/warp-portal

$(OUT)/warpctl: $(WARPCTL_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(WARPCTL_OBJS)

$(OUT)/warp-portal: $(PORTAL_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(PORTAL_OBJS)

$(OUT)/%.o: $(src)/src/%.c $(src)/src/warp.h $(src)/include/warp_uapi.h $(src)/../sandbox/mseal.h
	@mkdir -p $(OUT)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(WARPCTL_OBJS) $(PORTAL_OBJS) $(OUT)/warpctl $(OUT)/warp-portal
