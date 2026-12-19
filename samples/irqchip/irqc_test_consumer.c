// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>

#include "irqc_test.h"

#define MODULE_NAME __stringify(KBUILD_MODNAME)

struct consumer_priv_data {
	int mapped_virq[NUM_TOTAL_IRQS_HIER + NUM_TOTAL_IRQS_IMUX];
};

static unsigned int num_irqs_hier = NUM_MAPPED_IRQS_HIER;
module_param(num_irqs_hier, uint, 0444);
MODULE_PARM_DESC(num_irqs_hier, "Number of IRQs to map in the 'hier' domain");

static unsigned int num_irqs_imux = NUM_MAPPED_IRQS_IMUX;
module_param(num_irqs_imux, uint, 0444);
MODULE_PARM_DESC(num_irqs_imux, "Number of IRQs to map in the 'imux' domain");

static irqreturn_t consumer_irq_hdlr(int irq, void *data)
{
	struct irq_data *d = irq_get_irq_data(irq);

	pr_info("consumer IRQ handler: virq %u (hwirq %lu on chip %s) on cpu %u\n",
		d->irq, d->hwirq, d->chip->name, smp_processor_id());
	return IRQ_HANDLED;
}

static int consumer_probe(struct platform_device *pdev)
{
	struct consumer_priv_data *priv;
	struct irq_fwspec fwspec = {.param_count = 1};
	unsigned int i, j;
	int ret;

	if (num_irqs_hier > NUM_TOTAL_IRQS_HIER || num_irqs_imux > NUM_TOTAL_IRQS_IMUX)
		return -ERANGE;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	/*
	 * From this point on, this is what a consumer of the GPIO chip would do
	 * to set up an IRQ through the GPIO chip. If the GPIO chip doesn't
	 * provide irqchip support, a consumer can still call gpiod_to_irq(),
	 * which in turn calls (struct gpio_chip).to_irq(). By default, this is
	 * set to gpiochip_to_irq() (in gpiochip_add_irqchip()).
	 *
	 * In gpiochip_to_irq(), either irq_create_fwspec_mapping() is called if
	 * the IRQ domain is hierarchical, or irq_create_mapping() otherwise.
	 *
	 * When the GPIO chip provides irqchip support, the IRQ is mapped in the
	 * device tree, and the consumer can call irq_create_of_mapping().
	 * Internally, this still ends up calling irq_create_fwspec_mapping().
	 */
	for (i = 0; i < num_irqs_hier + num_irqs_imux; i++) {
		if (i < num_irqs_hier) {
			/* map this IRQ to the "hier" chip */
			fwspec.fwnode = fwnode_map_get(HIER_FWNODE_NAME);
			fwspec.param[0] = i; // HW IRQ# at the leaf level
		} else {
			/* map this IRQ to the "imux" chip */
			fwspec.fwnode = fwnode_map_get(IMUX_FWNODE_NAME);
			fwspec.param[0] = i - num_irqs_hier;
		};

		if (!fwspec.fwnode)
			continue;

		priv->mapped_virq[i] = irq_create_fwspec_mapping(&fwspec);
		if (!priv->mapped_virq[i]) {
			dev_err(&pdev->dev, "irq_create_mapping(hier, %u) failed\n", i);
			ret = -EINVAL;
			goto out_err;
		}

		pr_info("mapped consumer virq %d\n", priv->mapped_virq[i]);

		/*
		 * Don't use the IRQF_SHARED flag because it would trigger a
		 * dummy call of the IRQ handler when the module is unloaded
		 * in case CONFIG_DEBUG_SHIRQ is enabled, via free_irq() ->
		 * __free_irq() -> action->handler().
		 */
		ret = request_irq(priv->mapped_virq[i], consumer_irq_hdlr, 0, "test", priv);
		if (ret < 0) {
			dev_err(&pdev->dev, "request_irq(%d) failed\n", priv->mapped_virq[i]);
			irq_dispose_mapping(priv->mapped_virq[i]);
			goto out_err;
		}

		dev_info(&pdev->dev, "registered consumer virq %d\n", priv->mapped_virq[i]);
	}

	platform_set_drvdata(pdev, priv);
	dev_info(&pdev->dev, "successfully probed\n");

	return 0;

out_err:
	/*
	 * The IRQ mapping must be removed explicitly. This is NOT done by
	 * irq_domain_remove() automatically and that's documented in the
	 * function comment block.
	 */
	for (j = 0; j < i; j++) {
		free_irq(priv->mapped_virq[j], priv);
		irq_dispose_mapping(priv->mapped_virq[j]);
	}

	return ret;
}

static void consumer_remove(struct platform_device *pdev)
{
	struct consumer_priv_data *priv = platform_get_drvdata(pdev);
	unsigned int i;

	for (i = 0; i < num_irqs_hier + num_irqs_imux; i++) {
		free_irq(priv->mapped_virq[i], priv);
		irq_dispose_mapping(priv->mapped_virq[i]);
	}

	dev_info(&pdev->dev, "removed\n");
}

static struct platform_driver consumer_pdrv = {
	.probe = consumer_probe,
	.remove = consumer_remove,
	.driver = {
		.name = MODULE_NAME,
	},
};

static struct platform_device *consumer_pdev;

static int __init consumer_init(void)
{
	int ret;

	ret = platform_driver_register(&consumer_pdrv);
	if (ret)
		return ret;

	consumer_pdev = platform_device_register_simple(MODULE_NAME, -1, NULL, 0);
	if (IS_ERR(consumer_pdev)) {
		platform_driver_unregister(&consumer_pdrv);
		return PTR_ERR(consumer_pdev);
	}

	return 0;
}

static void __exit consumer_exit(void)
{
	platform_device_unregister(consumer_pdev);
	platform_driver_unregister(&consumer_pdrv);
}

module_init(consumer_init);
module_exit(consumer_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Radu Rendec <radu@rendec.net>");
MODULE_DESCRIPTION("Sample IRQ consumer driver");
