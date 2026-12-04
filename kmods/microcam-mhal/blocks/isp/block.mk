# ISP sources, split by part.
mhal-blocks-y += $(patsubst $(src)/%.c,%.o,$(wildcard $(src)/blocks/isp/*/*.c))

iq-dir := blocks/isp/iq
include $(src)/$(iq-dir)/build.mk
