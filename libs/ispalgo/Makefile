# libispalgo.so: ours in place of the vendor's, for the vendor's callers unchanged.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -O2 -Wall -Wextra
SRC = iqcfg.c iqitems.c algo_util.c ae.c ae_flicker.c ae_api.c awb.c af.c api.c
HDR = ispalgo.h iqcfg.h algo_util.h ae.h awb.h af.h

libispalgo.so: $(SRC) $(HDR) exports.map
	$(CC) $(CFLAGS) -fPIC -shared -Wl,-soname,$@ -Wl,--version-script=exports.map -Wl,--gc-sections -s -o $@ $(SRC) -lm

clean:
	rm -f libispalgo.so
