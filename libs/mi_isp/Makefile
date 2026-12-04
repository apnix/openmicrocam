# libmi_isp.so: ours in place of the vendor's, for the vendor's callers unchanged.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -Os -Wall

libmi_isp.so: mi_isp.c isp_api.def isp_all.def isp_bin.def ../mi_sys/mi_dev.h exports.map
	$(CC) $(CFLAGS) -I../mi_sys -fPIC -shared -Wl,-soname,$@ -Wl,--version-script=exports.map \
		-Wl,-Bsymbolic -Wl,--gc-sections -s -o $@ mi_isp.c

clean:
	rm -f libmi_isp.so
