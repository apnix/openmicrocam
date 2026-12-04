# libmi_hdmi.so: ours in place of the vendor's, for the vendor's callers unchanged.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -O2 -Wall -Wextra

libmi_hdmi.so: mi_hdmi.c edid.c edid.h exports.map ../mi_sys/mi_dev.h
	$(CC) $(CFLAGS) -I../mi_sys -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -shared \
		-Wl,-soname,$@ -Wl,--gc-sections -Wl,--version-script=exports.map -s -o $@ mi_hdmi.c edid.c -lpthread

clean:
	rm -f libmi_hdmi.so
