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

struct imux_priv_data {
	struct irq_domain *domain;
	int parent_irq;
	unsigned long pending_hwirq;
};

static bool hierarchy;
module_param(hierarchy, bool, 0444);
MODULE_PARM_DESC(hierarchy, "Enable domain hierarchy mode");

static void imux_mask(struct irq_data *data)
{
	pr_info("%s virq=%u hwirq=%lu\n", __func__, data->irq, data->hwirq);
}

static void imux_unmask(struct irq_data *data)
{
	pr_info("%s virq=%u hwirq=%lu\n", __func__, data->irq, data->hwirq);
}

static void imux_ack(struct irq_data *data)
{
	pr_info("%s virq=%u hwirq=%lu\n", __func__, data->irq, data->hwirq);
}

/*
 * This function is needed in case another IRQ handler is chained below this
 * irq_chip. See the note above for root_eoi().
 */
static void imux_eoi(struct irq_data *data)
{
	pr_info("%s virq=%u hwirq=%lu\n", __func__, data->irq, data->hwirq);
}

static struct irq_chip imux_chip = {
	.name = "TEST-IMUX-IC",
	.irq_mask = imux_mask,
	.irq_unmask = imux_unmask,
	.irq_ack = imux_ack,
	.irq_eoi = imux_eoi,
#if IS_ENABLED(CONFIG_SAMPLE_IRQCHIP_REDIR)
	.irq_set_affinity = irq_chip_redirect_set_affinity,
#endif
};

static int imux_map(struct irq_domain *irqd, unsigned int virq, irq_hw_number_t hwirq)
{
	pr_info("[%s] virq = %u, hwirq = %lu\n", irqd->name, virq, hwirq);
	irq_set_chip_and_handler(virq, &imux_chip, handle_level_irq);
	irq_set_chip_data(virq, irqd->host_data);

	return 0;
}

static const struct irq_domain_ops imux_ops_legacy = {
	.map = imux_map,
	.xlate = irq_domain_xlate_onecell,
};

static int imux_alloc(struct irq_domain *irqd, unsigned int virq,
		      unsigned int nr_irqs, void *data)
{
	struct irq_fwspec *fwspec = data;
	irq_hw_number_t hwirq;
	unsigned int type;
	int ret, i;

	pr_info("[%s] irq = %u, nr_irqs = %u\n", irqd->name, virq, nr_irqs);

	ret = irq_domain_translate_onecell(irqd, fwspec, &hwirq, &type);
	if (ret)
		return ret;

	for (i = 0; i < nr_irqs; i++) {
		pr_info("\tvirq = %u, hwirq = %lu\n", virq + i, hwirq + i);
		irq_domain_set_info(irqd, virq, hwirq, &imux_chip, irqd->host_data,
				    handle_level_irq, NULL, NULL);
	}

	return 0;
}

static const struct irq_domain_ops imux_ops_hierarchy = {
	.alloc = imux_alloc,
	.free = irq_domain_free_irqs_common,
	.translate = irq_domain_translate_onecell,
};

static irqreturn_t imux_irq_hdlr(int irq, void *data)
{
	struct imux_priv_data *priv = data;
	unsigned int hwirq;

	if (!priv->pending_hwirq) {
		pr_err("imux spurious interrupt\n");
		return IRQ_NONE;
	}

	for_each_set_bit(hwirq, &priv->pending_hwirq, NUM_MAPPED_IRQS_IMUX) {
#if IS_ENABLED(CONFIG_SAMPLE_IRQCHIP_REDIR)
		generic_handle_demux_domain_irq(priv->domain, hwirq);
#else
		generic_handle_domain_irq(priv->domain, hwirq);
#endif
		clear_bit(hwirq, &priv->pending_hwirq);
	}

	return IRQ_HANDLED;
}

static void trigger_notify_cb(unsigned int *virq)
{
	struct fwnode_handle *fwnode;
	struct irq_domain *domain;
	struct irq_data *data;

	fwnode = fwnode_map_get(IMUX_FWNODE_NAME);
	if (!fwnode)
		return;

	domain = irq_find_matching_fwnode(fwnode, DOMAIN_BUS_ANY);
	data = irq_domain_get_irq_data(domain, *virq);
	if (data) {
		struct imux_priv_data *priv = domain->host_data;

		set_bit(data->hwirq, &priv->pending_hwirq);
		*virq = priv->parent_irq;
	}
}

static int imux_probe(struct platform_device *pdev)
{
	const struct irq_domain_ops *ops = hierarchy ? &imux_ops_hierarchy : &imux_ops_legacy;
	struct irq_fwspec fwspec = {.param_count = 1};
	struct imux_priv_data *priv;
	struct fwnode_handle *imux_fwnode;
	int ret = -EINVAL;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	/*
	 * Create an IRQ mapping in the parent (root) domain. Hierarchy domain
	 * IRQs are mapped 1:1 in each domain along the chain. For that reason,
	 * the first NUM_MAPPED_IRQS_HIER hwirqs in the root domain are used by
	 * hierarchy IRQs, and the first available is NUM_MAPPED_IRQS_HIER.
	 */
	fwspec.fwnode = fwnode_map_get(ROOT_FWNODE_NAME);
	fwspec.param[0] = NUM_MAPPED_IRQS_HIER;
	priv->parent_irq = irq_create_fwspec_mapping(&fwspec);
	if (!priv->parent_irq) {
		dev_err(&pdev->dev, "irq_create_mapping(root) failed\n");
		return ret;
	}

	imux_fwnode = irq_domain_alloc_named_fwnode("testirq-imux");
	if (!imux_fwnode) {
		dev_err(&pdev->dev, "irq_domain_alloc_named_fwnode() failed\n");
		goto out_dispose_mapping;
	}

	priv->domain = irq_domain_create_linear(imux_fwnode, NUM_TOTAL_IRQS_IMUX, ops, NULL);
	if (!priv->domain) {
		dev_err(&pdev->dev, "irq_domain_create_hierarchy() failed\n");
		goto out_free_fwnode;
	}

	priv->domain->host_data = priv;

	ret = request_irq(priv->parent_irq, imux_irq_hdlr, IRQF_NO_THREAD, "imux", priv);
	if (ret) {
		dev_err(&pdev->dev, "request_irq() failed: %d\n", ret);
		goto out_domain_remove;
	}

	platform_set_drvdata(pdev, priv);
	fwnode_map_set(IMUX_FWNODE_NAME, imux_fwnode);
	dev_info(&pdev->dev, "successfully probed (%s)\n", hierarchy ? "hierarchy" : "legacy");

	return 0;

out_domain_remove:
	irq_domain_remove(priv->domain);
out_free_fwnode:
	irq_domain_free_fwnode(imux_fwnode);
out_dispose_mapping:
	irq_dispose_mapping(priv->parent_irq);

	return ret;
}

static void imux_remove(struct platform_device *pdev)
{
	struct imux_priv_data *priv = platform_get_drvdata(pdev);
	struct fwnode_handle *imux_fwnode = priv->domain->fwnode;

	fwnode_map_set(IMUX_FWNODE_NAME, NULL);
	free_irq(priv->parent_irq, priv);
	irq_domain_remove(priv->domain);
	irq_domain_free_fwnode(imux_fwnode);
	irq_dispose_mapping(priv->parent_irq);
	dev_info(&pdev->dev, "removed\n");
}

static struct platform_driver imux_pdrv = {
	.probe = imux_probe,
	.remove = imux_remove,
	.driver = {
		.name = MODULE_NAME,
	},
};

static struct platform_device *imux_pdev;

static int __init imux_init(void)
{
	int ret;

	ret = platform_driver_register(&imux_pdrv);
	if (ret)
		return ret;

	imux_pdev = platform_device_register_simple(MODULE_NAME, -1, NULL, 0);
	if (IS_ERR(imux_pdev)) {
		platform_driver_unregister(&imux_pdrv);
		return PTR_ERR(imux_pdev);
	}

	set_trigger_notify_cb(trigger_notify_cb);

	return 0;
}

static void __exit imux_exit(void)
{
	set_trigger_notify_cb(NULL);
	platform_device_unregister(imux_pdev);
	platform_driver_unregister(&imux_pdrv);
}

module_init(imux_init);
module_exit(imux_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Radu Rendec <radu@rendec.net>");
MODULE_DESCRIPTION("Sample multiplexing IRQ chip");
