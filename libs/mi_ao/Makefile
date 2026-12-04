# libmi_ao.so: user-space MI audio output library over /dev/mi_ao.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -O2 -Wall -Wextra

# exports.map: only the library's own names leave it, not the compiler's runtime it carries
libmi_ao.so: mi_ao.c ../mi_sys/mi_dev.h exports.map
	$(CC) $(CFLAGS) -I../mi_sys -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -shared \
		-Wl,-soname,$@ -Wl,--gc-sections -Wl,--version-script=exports.map -s -o $@ mi_ao.c

clean:
	rm -f libmi_ao.so
