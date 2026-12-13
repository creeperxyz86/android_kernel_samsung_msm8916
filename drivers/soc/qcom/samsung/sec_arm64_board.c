#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/sec_class.h>
#ifdef CONFIG_SEC_THERMISTOR
#include <linux/sec_thermistor.h>
#include <linux/msm8916-thermistor.h>
#endif
#ifdef CONFIG_PROC_AVC
#include <linux/proc_avc.h>
#endif
#ifdef CONFIG_SEC_DEBUG
#include <linux/sec_debug.h>
#endif

struct class *sec_class;
EXPORT_SYMBOL(sec_class);

static int __init sec_arm64_board_init(void)
{
#ifdef CONFIG_SEC_DEBUG
	sec_debug_init();
#endif
#ifdef CONFIG_PROC_AVC
	sec_avc_log_init();
#endif
	sec_class = class_create(THIS_MODULE, "sec");
	if (IS_ERR(sec_class))
		pr_err("Failed to create class(sec)!\n");

#ifdef CONFIG_SEC_THERMISTOR
	platform_device_register(&sec_device_thermistor);
#endif
	return 0;
}
arch_initcall(sec_arm64_board_init);
