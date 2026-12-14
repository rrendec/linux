// SPDX-License-Identifier: GPL-2.0
/*
 * IRQ chip driver sandbox
 *
 * This driver implements three different IRQ chips, each with its own IRQ
 * domain. The following chips/domains are implemented:
 *   - "root" - simulation of direct IRQ lines to the CPU. This is similar to
 *     the APIC on x86 systems or GIC on ARM systems.
 *   - "hier" - a hierarchical domain sitting on top of "root". This is similar
 *     to a GPIO driver that implements the hierarchical IRQ API and where each
 *     GPIO pin has a (distinct) parent IRQ.
 *   - "imux" - an interrupt multiplexing domain sitting on top of "root". This
 *     domain has a single parent interrupt and multiple downstream interrupts.
 *     It uses the legacy IRQ API and chained interrupts.
 *
 * +------------+                  +------------+
 * |            |  hwirq 0         |            |  hwirq 0
 * |            +<-----------------+            +<----------------- virq #2
 * |            |  hwirq 1         |    hier    |  hwirq 1
 * |            +<-----------------+            +<----------------- virq #3
 * |            |                  |            |
 * |            |                  +------------+
 * |    root    |
 * |            |                  +------------+
 * |            |                  |            |  hwirq 0
 * |            |  hwirq 2         |            +<----------------- virq #4
 * |            +<-----------------+    imux    |  hwirq 1
 * |            |         virq #1  |            +<----------------- virq #5
 * |            |                  |            |
 * +------------+                  +------------+
 *
 * The arrows indicate how interrupt signals are routed from a (virtual)
 * hardware perspective. In software, interrupt handlers are called in the
 * opposite direction. With real hardware, each interrupt in "root" would
 * have a CPU interrupt vector.
 *
 * The important thing to note is that virqs #2 and #3 are mapped end to end
 * (the same virq is mapped in both "hier" and "root"), while virqs #4 and #5
 * are terminated in "imux" and share a common chained interrupt (virq #1).
 * Chained interrupts are still assigned a virq but do not show up in
 * /proc/interrupts.
 *
 * The driver also supports simulating the interrupt handling path. Fake
 * interrupts can be triggered by writing the corresponding virq number to a
 * sysfs file. That simulates the corresponding hwirq occurring in the "root"
 * domain. CPU affinity is simulated by running the interrupt handlers in a
 * (CPU targeted) work item context, with local interrupts disabled. When
 * the affinity mask contains multiple CPUs, the interrupt always runs on the
 * first CPU in the mask.
 */

#include <linux/module.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/cpuhplock.h>

#include "irqc_test.h"

static struct irq_domain *root_domain;
static LIST_HEAD(fwnode_map_head);
static DEFINE_MUTEX(fwnode_map_lock);
static trigger_notify_cb_t trigger_notify_cb;
static DEFINE_MUTEX(trigger_notify_lock);

struct fwnode_map_entry {
	struct list_head lh;
	char name[16];
	struct fwnode_handle *fwnode;
};

struct fwnode_handle *fwnode_map_get(const char *name)
{
	struct fwnode_map_entry *entry;

	guard(mutex)(&fwnode_map_lock);

	list_for_each_entry(entry, &fwnode_map_head, lh)
		if (strcmp(entry->name, name) == 0)
			return entry->fwnode;

	return NULL;
}
EXPORT_SYMBOL_FOR_MODULES(fwnode_map_get, "irqc_test_*");

void fwnode_map_set(const char *name, struct fwnode_handle *fwnode)
{
	struct fwnode_map_entry *entry;

	guard(mutex)(&fwnode_map_lock);

	list_for_each_entry(entry, &fwnode_map_head, lh)
		if (strcmp(entry->name, name) == 0) {
			if (fwnode)
				entry->fwnode = fwnode;
			else {
				list_del(&entry->lh);
				kfree(entry);
			}
			return;
		}

	if (!fwnode)
		return;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (entry) {
		strscpy(entry->name, name, sizeof(entry->name));
		entry->fwnode = fwnode;
		list_add(&entry->lh, &fwnode_map_head);
	}
}
EXPORT_SYMBOL_FOR_MODULES(fwnode_map_set, "irqc_test_*");

/*
 * In case CONFIG_GENERIC_PENDING_IRQ is enabled, we rely on this callback to
 * effectively set the affinity when the next IRQ occurs. This handler is
 * called automatically by the IRQ subsystem. The irq_move_irq() function checks
 * if the affinity move is pending and eventually calls our .irq_set_affinity
 * handler.
 *
 * Note: CONFIG_GENERIC_PENDING_IRQ is not configurable directly by the user
 *       and is enabled automatically on x86. It is NOT enabled on arm64.
 *
 * When CONFIG_GENERIC_PENDING_IRQ is not enabled, irq_can_move_pcntxt() is
 * a stub that always returns true, and then irq_set_affinity_locked() calls
 * the .irq_set_affinity handler directly.
 */
static void root_ack(struct irq_data *data)
{
	irq_move_irq(data);
}

/*
 * This function exists for the sole purpose of keeping chained IRQ handlers
 * happy. A chained IRQ handler typically calls chained_irq_enter() and
 * chained_irq_exit(), and so does our imux_irq_dispatch() handler. These
 * functions assume either .irq_eoi or .irq_mask/.irq_unmask are implemented.
 * If none of those is implemented, there will be a NULL pointer dereference
 * attempting to call .irq_mask/.irq_unmask.
 *
 * Keep in mind that the handler is called for the *parent* interrupt. In our
 * case, `desc` describes the root domain virq, and irq_desc_get_chip(desc) is
 * `root_chip`.
 */
static void root_eoi(struct irq_data *data)
{
}

/*
 * The effective affinity is not set automatically by the IRQ subsystem because
 * only the irqchip driver knows when the affinity has been configured in the
 * underlying hardware.
 *
 * The .irq_set_affinity handler is called automatically by the IRQ subsystem
 * when a new IRQ is set up (and the affinity is set by default to all CPUs).
 * If we don't update the effective affinity here, we may raise the pr_warn in
 * irq_validate_effective_affinity() (called through irq_do_set_affinity())
 * during that initial call to the .irq_set_affinity handler.
 */
static int root_set_affinity(struct irq_data *data, const struct cpumask *dest, bool force)
{
	pr_info("%s: set virq %u (irq %lu) affinity to 0x%*pb\n",
		data->chip->name, data->irq, data->hwirq,
		cpumask_pr_args(dest));
	irq_data_update_effective_affinity(data, dest);
	return IRQ_SET_MASK_OK;
}

static const struct irq_chip root_chip = {
	.name = "TEST-ROOT-IC",
	.irq_ack = root_ack,
	.irq_set_affinity = root_set_affinity,
	.irq_eoi = root_eoi,
};

static int root_alloc(struct irq_domain *irqd, unsigned int virq,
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
		irq_domain_set_info(irqd, virq, hwirq, &root_chip, NULL,
				    handle_level_irq, NULL, NULL);
	}

	return 0;
}

/*
 * Parent IRQ domains *must* use the new API (i.e. alloc/free vs. map) to
 * support hierarchy, for the following reasons:
 *   - The child .alloc() function calls irq_domain_alloc_irqs_parent().
 *   - The irq_domain_alloc_irqs_hierarchy() is just a thin wrapper around
 *     irq_domain_alloc_irqs_hierarchy().
 *   - Finally, irq_domain_alloc_irqs_hierarchy() explicitly checks that
 *     the (parent) domain implements the alloc() function and returns an
 *     error otherwise.
 *
 * Furthermore, Documentation/core-api/irq/irq-domain.rst clearly states that
 * the new API must be used for all domains to support hierarchy.
 *
 * Note: The .free() function is also part of the new API and is mandatory but
 *       there is a default implementation that we can use. If we do not
 *       implement this function and .alloc() fails for whatever reason, we get
 *       an oops as the IRQ framework tries to rollback whatever has been done.
 */
static const struct irq_domain_ops root_ops = {
	.alloc = root_alloc,
	.free = irq_domain_free_irqs_common,
	.translate = irq_domain_translate_onecell,
};

void set_trigger_notify_cb(trigger_notify_cb_t cb)
{
	guard(mutex)(&trigger_notify_lock);
	trigger_notify_cb = cb;
}
EXPORT_SYMBOL_FOR_MODULES(set_trigger_notify_cb, "irqc_test_*");

static long trigger_irq(void *arg)
{
	unsigned long hwirq = (unsigned long)arg;

	pr_info("trigger hwirq %lu on cpu %u\n", hwirq, smp_processor_id());
	generic_handle_domain_irq_safe(root_domain, hwirq);

	return 0;
}

static int trigger_set(const char *val, const struct kernel_param *kp)
{
	unsigned int virq, cpu;
	struct irq_data *data;
	const struct cpumask *mask;
	int ret;

	ret = kstrtouint(val, 0, &virq);
	if (ret)
		return ret;

	scoped_guard(mutex, &trigger_notify_lock) {
		if (trigger_notify_cb)
			trigger_notify_cb(&virq);
	}

	data = irq_domain_get_irq_data(root_domain, virq);
	if (!data)
		return -ENOENT;

	mask = irq_get_effective_affinity_mask(virq);

	/*
	 * For hierarchical IRQs, the affinity is not configured implicitly
	 * when the IRQ is set up. In that case, use the first online CPU.
	 *
	 * Note: The affinity is configured implicitly only via request_irq()
	 *       when the IRQ is mapped in the root domain directly or via
	 *       irq_set_chained_handler_and_data() for chained IRQs.
	 */
	if (cpumask_empty(mask)) {
		pr_warn("effective affinity not set for virq %u\n", virq);
		mask = cpu_online_mask;
	}

	cpus_read_lock();
	cpu = cpumask_first_and(mask, cpu_online_mask);
	if (cpu >= nr_cpu_ids)
		pr_warn("no target CPU available for virq %u\n", virq);
	else
		work_on_cpu(cpu, trigger_irq, (void *)data->hwirq);
	cpus_read_unlock();

	return 0;
}

static const struct kernel_param_ops trigger_ops = { .set = trigger_set };

static int __init testirq_init(void)
{
	/*
	 * We need the handle for irq_create_fwspec_mapping(), because otherwise
	 * it can't look up the IRQ domain.
	 *
	 * The function that looks up the IRQ domain by the fwspec is
	 * irq_find_matching_fwspec(). As a last resort, it compares the pointers
	 * to struct fwnode_handle.
	 */
	struct fwnode_handle *fwnode;

	fwnode = irq_domain_alloc_named_fwnode("testirq-root");
	if (!fwnode) {
		pr_err("irq_domain_alloc_named_fwnode(root) failed\n");
		return -EINVAL;
	}

	root_domain = irq_domain_create_linear(fwnode, NUM_TOTAL_IRQS_ROOT, &root_ops, NULL);
	if (!root_domain) {
		pr_err("irq_domain_add_simple(root) failed\n");
		irq_domain_free_fwnode(fwnode);
		return -EINVAL;
	}

	fwnode_map_set(ROOT_FWNODE_NAME, fwnode);

	return 0;
}

module_param_cb(trigger, &trigger_ops, NULL, 0220);
MODULE_PARM_DESC(trigger, "Manually trigger the corresponding virq");

module_init(testirq_init);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Radu Rendec <radu@rendec.net>");
MODULE_DESCRIPTION("IRQ chip driver sandbox");
