// SPDX-License-Identifier: GPL-2.0
/* Start A133P USB1 host controllers (ehci1, ohci1) held back as status="late".
 *
 * Uses exported standard Linux OF and platform-bus calls only. Restores the
 * original status property and returns an error if device creation fails.
 * Safe no-op on stock device trees where status is already "okay".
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

static const char *const controllers[] = {
	"allwinner,sunxi-ehci1",
	"allwinner,sunxi-ohci1",
};

static int __init a133_late_usb_init(void)
{
	unsigned int i, started = 0, bound = 0, failed = 0;

	for (i = 0; i < ARRAY_SIZE(controllers); i++) {
		struct device_node *node, *bus;
		struct platform_device *existing, *bus_device, *created;
		struct property *status;
		void *old_val;
		int old_len, length;
		char *available;

		node = of_find_compatible_node(NULL, NULL, controllers[i]);
		if (!node)
			continue;

		status = of_find_property(node, "status", &length);
		if (!status || length != sizeof(HELD_BACK) ||
		    memcmp(status->value, HELD_BACK, sizeof(HELD_BACK))) {
			of_node_put(node);
			continue;
		}

		existing = of_find_device_by_node(node);
		if (existing) {
			put_device(&existing->dev);
			of_node_put(node);
			continue;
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
			started++;
			if (created->dev.driver)
				bound++;
		} else {
			status->value = old_val;
			status->length = old_len;
			smp_wmb();
			kfree(available);
			failed++;
			pr_err("a133_late_usb: failed to create %s\n", controllers[i]);
		}
		if (bus_device)
			put_device(&bus_device->dev);
		of_node_put(bus);
		of_node_put(node);
	}
	pr_info("a133_late_usb: started %u (bound %u), failed %u\n",
		started, bound, failed);
	return failed ? -ENODEV : 0;
}
module_init(a133_late_usb_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Start A133P USB1 host controllers held back by boot FDT");
