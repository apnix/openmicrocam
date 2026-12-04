# libcus3a.so: ours in place of the vendor's, for the vendor's callers unchanged.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -O2 -Wall -Wextra
SRC = cus3a.c builtin.c helpers.c

libcus3a.so: $(SRC) cus3a.h ../ispalgo/ispalgo.h exports.map
	$(CC) $(CFLAGS) -I../ispalgo -fPIC -shared -Wl,-soname,$@ -Wl,--version-script=exports.map -Wl,--gc-sections -s \
	  -o $@ $(SRC) -lpthread

clean:
	rm -f libcus3a.so
