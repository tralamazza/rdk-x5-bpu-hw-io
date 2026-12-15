/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Test module for the hw-io extra_ops callbacks.
 *
 * Registers a struct bpu_extra_ops via bpu_extra_ops_register() and logs each
 * callback so the board test can verify init/post_init on enable/reset,
 * deinit on disable/reset, and report on the error path.
 *
 * Build out of tree against the stock header tree (the root Kbuild builds
 * only the driver):
 *   mkdir -p /tmp/extra_ops_test
 *   cp tests/extra_ops_test.c /tmp/extra_ops_test/
 *   printf 'obj-m := extra_ops_test.o\n' > /tmp/extra_ops_test/Kbuild
 *   make -C /path/to/linux-headers-6.1.83 M=/tmp/extra_ops_test ARCH=arm64 modules
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/atomic.h>
#include "bpu_framework_abi.h"

static atomic_t x5_extra_init;
static atomic_t x5_extra_post_init;
static atomic_t x5_extra_report;
static atomic_t x5_extra_deinit;

static int x5_test_init(const struct bpu_core *core)
{
	pr_info("x5_extra_test: init core=%px count=%d\n", core,
		atomic_inc_return(&x5_extra_init));
	return 0;
}

static int x5_test_post_init(const struct bpu_core *core)
{
	pr_info("x5_extra_test: post_init core=%px count=%d\n", core,
		atomic_inc_return(&x5_extra_post_init));
	return 0;
}

static int x5_test_report(const struct bpu_core *core, uint32_t info,
			  uint64_t data, uint32_t error)
{
	pr_info("x5_extra_test: report core=%px info=%u data=%llx error=%u count=%d\n",
		core, info, data, error,
		atomic_inc_return(&x5_extra_report));
	return 0;
}

static void x5_test_deinit(const struct bpu_core *core)
{
	pr_info("x5_extra_test: deinit core=%px count=%d\n", core,
		atomic_inc_return(&x5_extra_deinit));
}

static struct bpu_extra_ops x5_test_ops = {
	.init		= x5_test_init,
	.post_init	= x5_test_post_init,
	.report		= x5_test_report,
	.deinit		= x5_test_deinit,
};

static int __init x5_extra_test_mod_init(void)
{
	int ret = bpu_extra_ops_register(&x5_test_ops);

	pr_info("x5_extra_test: register ret=%d\n", ret);
	return ret;
}

static void __exit x5_extra_test_mod_exit(void)
{
	bpu_extra_ops_unregister(&x5_test_ops);
	pr_info("x5_extra_test: unregistered init=%d post=%d report=%d deinit=%d\n",
		atomic_read(&x5_extra_init), atomic_read(&x5_extra_post_init),
		atomic_read(&x5_extra_report), atomic_read(&x5_extra_deinit));
}

module_init(x5_extra_test_mod_init);
module_exit(x5_extra_test_mod_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RDK X5 BPU hw-io extra_ops test");
