# Include every VIF part in the full mhal module.
mhal-blocks-y += $(patsubst $(src)/%.c,%.o,$(wildcard $(src)/blocks/vif/*/*.c))
