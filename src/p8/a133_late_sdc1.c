// SPDX-License-Identifier: GPL-2.0
/* Start A133P SDIO controller (sdc1 @ 04021000) held back as status="late".
 *
 * Matches both compatible "allwinner,sunxi-mmc-v5p3x" and device_type "sdc1"
 * so sdc0 (SD card) is never touched. Restores the original status property
 * and returns -ENODEV if device creation fails. Safe no-op on stock FDTs.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <asm/barrier.h>

#define HELD_BACK "late"

static int __init a133_late_sdc1_init(void)
{
	struct device_node *node;

	for (node = of_find_compatible_node(NULL, NULL, "allwinner,sunxi-mmc-v5p3x");
	     node;
	     node = of_find_compatible_node(node, NULL, "allwinner,sunxi-mmc-v5p3x")) {
		struct device_node *bus;
		struct platform_device *existing, *bus_device, *created;
		struct property *dtype, *status;
		void *old_val;
		int old_len, length, rc = 0;
		char *available;

		dtype = of_find_property(node, "device_type", &length);
		if (!dtype || length != sizeof("sdc1") ||
		    memcmp(dtype->value, "sdc1", sizeof("sdc1")))
			continue;

		status = of_find_property(node, "status", &length);
		if (!status || length != sizeof(HELD_BACK) ||
		    memcmp(status->value, HELD_BACK, sizeof(HELD_BACK))) {
			of_node_put(node);
			return 0;
		}

		existing = of_find_device_by_node(node);
		if (existing) {
			put_device(&existing->dev);
			of_node_put(node);
			return 0;
		}

		available = kstrdup("okay", GFP_KERNEL);
		if (!available) {
			of_node_put(node);
			return -ENOMEM;
		}

		old_val = status->value;
		old_len = status->length;
		status->value = available;
		status->length = sizeof("okay");
		smp_wmb();

		bus = of_get_parent(node);
		bus_device = bus ? of_find_device_by_node(bus) : NULL;
		created = of_platform_device_create(node, NULL,
						    bus_device ? &bus_device->dev : NULL);
		if (created) {
			pr_info("a133_late_sdc1: started sdc1 (bound=%d)\n",
				created->dev.driver != NULL);
		} else {
			status->value = old_val;
			status->length = old_len;
			smp_wmb();
			kfree(available);
			pr_err("a133_late_sdc1: failed to create sdc1\n");
			rc = -ENODEV;
		}

		if (bus_device)
			put_device(&bus_device->dev);
		of_node_put(bus);
		of_node_put(node);
		return rc;
	}
	return 0;
}
module_init(a133_late_sdc1_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Start A133P sdc1 SDIO controller held back by boot FDT");
