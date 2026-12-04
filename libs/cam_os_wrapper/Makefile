# libcam_os_wrapper.so: ours in place of the vendor's, for the vendor's callers unchanged.
# usage: make [CC="<a C compiler for ARM hard-float glibc>"]; the default builds for the camera (glibc 2.30, Cortex-A7)
ifeq ($(origin CC),default)
CC = zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7
endif
CFLAGS ?= -O2 -Wall

# exports.map: only the library's own names leave it, not the compiler's runtime it carries
libcam_os_wrapper.so: cam_os_wrapper.c exports.map
	$(CC) $(CFLAGS) -fPIC -shared -Wl,-soname,$@ -Wl,--version-script=exports.map -Wl,--gc-sections -s -o $@ cam_os_wrapper.c -ldl -lpthread

clean:
	rm -f libcam_os_wrapper.so
