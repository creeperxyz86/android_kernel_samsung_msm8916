#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>

unsigned int system_rev;
EXPORT_SYMBOL(system_rev);

static int __init msm_hw_rev_setup(char *p)
{
	system_rev = memparse(p, NULL);
	return 0;
}
early_param("androidboot.revision", msm_hw_rev_setup);

static int __init sec_hw_rev_setup(char *p)
{
	system_rev = memparse(p, NULL);
	return 0;
}
early_param("samsung.board_rev", sec_hw_rev_setup);
