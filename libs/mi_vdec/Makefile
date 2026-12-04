# libmi_vdec.so: ours in place of the vendor's, for the vendor's callers unchanged.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -O2 -Wall

libmi_vdec.so: mi_vdec.c exports.map ../mi_sys/mi_dev.h
	$(CC) $(CFLAGS) -I../mi_sys -fPIC -shared -Wl,-soname,$@ -Wl,--version-script=exports.map -Wl,--gc-sections -s -o $@ mi_vdec.c

clean:
	rm -f libmi_vdec.so
