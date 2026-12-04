# Included automatically by ../../Kbuild for the full mhal.ko build: every part's .c under blocks/disp/<part>/,
# so a part's author adds or deletes files without editing a shared file.
mhal-blocks-y += $(patsubst $(src)/%.c,%.o,$(wildcard $(src)/blocks/disp/*/*.c))
