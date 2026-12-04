/* The values a laptop tester reads from the kernel tree a module was built against (klayout.py). */
#include <linux/module.h>
#include <linux/stddef.h>

#define KL(name, value)	const long klayout_##name __used = (value)

MODULE_LICENSE("GPL");
