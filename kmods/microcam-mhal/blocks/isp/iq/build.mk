# Lay out the built-in IQ image from its text form.
targets += $(iq-dir)/fallback.inc

quiet_cmd_iq_fallback = IQ      $@
      cmd_iq_fallback = python3 "$(src)/$(iq-dir)/iq-image.py" "$(src)/$(iq-dir)/imx307.iq" > "$@.tmp" && mv "$@.tmp" "$@"

$(obj)/$(iq-dir)/fallback.inc: $(src)/$(iq-dir)/iq-image.py $(src)/$(iq-dir)/imx307.iq $(src)/$(iq-dir)/items.inc FORCE
	$(call if_changed,iq_fallback)

$(obj)/$(iq-dir)/config.o: $(obj)/$(iq-dir)/fallback.inc
