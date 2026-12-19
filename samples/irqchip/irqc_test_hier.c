// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>

#include "irqc_test.h"

#define MODULE_NAME __stringify(KBUILD_MODNAME)

/*
 * Since hierarchical interrupts are mapped 1:1 in all domains along the path,
 * CPU affinity is not shared with other interrupts. Use the parent handlers to
 * set the affinity in the root domain.
 */
static const struct irq_chip hier_chip = {
	.name = "TEST-HIER-IC",
	.irq_ack = irq_chip_ack_parent,
	.irq_set_affinity = irq_chip_set_affinity_parent,
};

static char *parent_fwnode_name = ROOT_FWNODE_NAME;
module_param(parent_fwnode_name, charp, 0444);
MODULE_PARM_DESC(parent_fwnode_name, "Name of the parent domain fwnode");

/*
 * For a GPIO IRQ chip, this is gpiochip_hierarchy_irq_domain_alloc(), and the
 * ops pointer is set in gpiochip_hierarchy_setup_domain_ops(), called from
 * gpiochip_hierarchy_add_domain(). See full stack sample below in testirq_init().
 *
 * This function is called indirectly by irq_create_fwspec_mapping() through
 * irq_domain_alloc_irqs_locked().
 *
 * How to search for other examples:
 *   grep -rn '\.alloc\>' drivers/gpio/
 *   grep -rn '\<irq_domain_alloc_irqs_parent\>' drivers/irqchip/
 */
static int hier_alloc(struct irq_domain *irqd, unsigned int virq,
		      unsigned int nr_irqs, void *data)
{
	struct irq_fwspec *fwspec = data;
	struct irq_fwspec parent_fwspec = {
		.fwnode = irqd->parent->fwnode,
		.param_count = 1,
	};
	irq_hw_number_t hwirq;
	unsigned int type;
	int ret, i;

	pr_info("[%s] virq = %u, nr_irqs = %u\n", irqd->name, virq, nr_irqs);

	ret = irq_domain_translate_onecell(irqd, fwspec, &hwirq, &type);
	if (ret)
		return ret;

	for (i = 0; i < nr_irqs; i++) {
		struct irq_data *d = irq_get_irq_data(virq + i);

		pr_info("\tvirq = %u, data = %pS, parent = %pS\n", virq + i, d, d->parent_data);
		irq_domain_set_hwirq_and_chip(irqd, virq + i, hwirq + i, &hier_chip, NULL);
	}

	/*
	 * We're not done yet, we still need to allocate interrupts in the
	 * parent domain. If we just "return 0" at this point, the upstream
	 * call to irq_create_fwspec_mapping() fails with -EINVAL.
	 *
	 * By now, the framework has already allocated a struct irq_data for
	 * each virq, for both our domain (hier) and the parent domain (root).
	 * So, irq_get_irq_data(virq) and irq_get_irq_data(virq)->parent_data
	 * are both non-null. The problem is that parent_data->chip is NULL,
	 * and this fails the sanity checks in irq_domain_trim_hierarchy()
	 * (called from irq_domain_alloc_irqs_locked()).
	 */

	parent_fwspec.param[0] = hwirq;

	return irq_domain_alloc_irqs_parent(irqd, virq, nr_irqs, &parent_fwspec);
}

/*
 * For a GPIO IRQ chip, the .free and .translate methods may be overridden by
 * the driver and defaults are provided in gpiochip_hierarchy_setup_domain_ops(),
 * gpiochip_hierarchy_add_domain(). See full stack example below in testirq_init().
 *
 * In the drivers/pinctrl/qcom/pinctrl-spmi-gpio.c driver, the .translate method
 * is overridden in pmic_gpio_probe(), by setting child_irq_domain_ops.translate.
 */
static const struct irq_domain_ops hier_ops = {
	.alloc = hier_alloc,
	.free = irq_domain_free_irqs_common,
	.translate = irq_domain_translate_onecell,
};

static int hier_probe(struct platform_device *pdev)
{
	struct fwnode_handle *parent_fwnode, *hier_fwnode;
	struct irq_domain *parent_domain, *hier_domain;

	parent_fwnode = fwnode_map_get(parent_fwnode_name);
	if (!parent_fwnode)
		return -EPROBE_DEFER;

	parent_domain = irq_find_matching_fwnode(parent_fwnode, DOMAIN_BUS_ANY);
	if (!parent_domain)
		return -EPROBE_DEFER;

	hier_fwnode = irq_domain_alloc_named_fwnode(HIER_FWNODE_NAME);
	if (!hier_fwnode) {
		dev_err(&pdev->dev, "irq_domain_alloc_named_fwnode() failed\n");
		return -EINVAL;
	}

	/*
	 * For a GPIO IRQ chip, the domain hierarchy is created like so:
	 * pmic_gpio_probe			drivers/pinctrl/qcom/pinctrl-spmi-gpio.c
	 * gpiochip_add_data			include/linux/gpio/driver.h
	 * gpiochip_add_data_with_key		drivers/gpio/gpiolib.c
	 * gpiochip_add_irqchip			drivers/gpio/gpiolib.c
	 * gpiochip_hierarchy_add_domain	drivers/gpio/gpiolib.c
	 * irq_domain_create_hierarchy		kernel/irq/irqdomain.c
	 */
	hier_domain = irq_domain_create_hierarchy(parent_domain, 0, NUM_TOTAL_IRQS_HIER,
						  hier_fwnode, &hier_ops, NULL);
	if (!hier_domain) {
		dev_err(&pdev->dev, "irq_domain_create_hierarchy() failed\n");
		irq_domain_free_fwnode(hier_fwnode);
		return -EINVAL;
	}

	platform_set_drvdata(pdev, hier_domain);
	fwnode_map_set(HIER_FWNODE_NAME, hier_fwnode);
	dev_info(&pdev->dev, "successfully probed\n");

	return 0;
}

static void hier_remove(struct platform_device *pdev)
{
	struct irq_domain *hier_domain = platform_get_drvdata(pdev);
	struct fwnode_handle *hier_fwnode = hier_domain->fwnode;

	fwnode_map_set(HIER_FWNODE_NAME, NULL);
	irq_domain_remove(hier_domain);
	irq_domain_free_fwnode(hier_fwnode);
	dev_info(&pdev->dev, "removed\n");
}

static struct platform_driver hier_pdrv = {
	.probe = hier_probe,
	.remove = hier_remove,
	.driver = {
		.name = MODULE_NAME,
	},
};

static struct platform_device *hier_pdev;

static int __init hier_init(void)
{
	int ret;

	ret = platform_driver_register(&hier_pdrv);
	if (ret)
		return ret;

	hier_pdev = platform_device_register_simple(MODULE_NAME, -1, NULL, 0);
	if (IS_ERR(hier_pdev)) {
		platform_driver_unregister(&hier_pdrv);
		return PTR_ERR(hier_pdev);
	}

	return 0;
}

static void __exit hier_exit(void)
{
	platform_device_unregister(hier_pdev);
	platform_driver_unregister(&hier_pdrv);
}

module_init(hier_init);
module_exit(hier_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Radu Rendec <radu@rendec.net>");
MODULE_DESCRIPTION("Sample hierarchical IRQ chip");
