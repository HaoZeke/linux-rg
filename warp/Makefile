CC := musl-gcc
CFLAGS := -std=c11 -Wall -Wextra -Werror -O2 -static -D_GNU_SOURCE
CFLAGS += -Iinclude -Isrc -idirafter /usr/include/x86_64-linux-gnu -idirafter /usr/include

WARPCTL_OBJS = \
	src/util.o \
	src/x25519.o \
	src/netlink.o \
	src/wg.o \
	src/profile.o \
	src/portal.o \
	src/warpctl.o

PORTAL_OBJS = \
	src/util.o \
	src/netlink.o \
	src/profile.o \
	src/portal.o \
	src/warp-portal.o

.PHONY: all clean
all: warpctl warp-portal

warpctl: $(WARPCTL_OBJS)
	$(CC) $(CFLAGS) -o $@ $(WARPCTL_OBJS)

warp-portal: $(PORTAL_OBJS)
	$(CC) $(CFLAGS) -o $@ $(PORTAL_OBJS)

src/%.o: src/%.c src/warp.h include/warp_uapi.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(WARPCTL_OBJS) $(PORTAL_OBJS) warpctl warp-portal
