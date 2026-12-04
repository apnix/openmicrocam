# libmi_rgn.so: ours in place of the vendor's, for the vendor's callers unchanged.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -O2 -Wall

# exports.map: only the library's own names leave it, not the compiler's runtime it carries
libmi_rgn.so: mi_rgn.c ../mi_sys/mi_dev.h exports.map
	$(CC) $(CFLAGS) -fPIC -shared -Wl,-soname,$@ -Wl,--version-script=exports.map -Wl,--gc-sections -s -o $@ mi_rgn.c

clean:
	rm -f libmi_rgn.so
