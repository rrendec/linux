#ifndef _IRQC_TEST_INTERNAL_H
#define _IRQC_TEST_INTERNAL_H

/* Number of IRQs in the root IRQ domain */
#define NUM_TOTAL_IRQS_ROOT	4

/* Number of IRQs in the hierarchical IRQ domain */
#define NUM_MAPPED_IRQS_HIER	2
#define NUM_TOTAL_IRQS_HIER	8

/* Number of IRQs in the multiplexer IRQ domain */
#define NUM_MAPPED_IRQS_IMUX	2
#define NUM_TOTAL_IRQS_IMUX	8

/* Total number of mapped IRQs */
#define NUM_MAPPED_IRQS (NUM_MAPPED_IRQS_HIER + NUM_MAPPED_IRQS_IMUX)

#define ROOT_FWNODE_NAME "testirq-root"
#define HIER_FWNODE_NAME "testirq-hier"
#define IMUX_FWNODE_NAME "testirq-imux"

struct fwnode_handle *fwnode_map_get(const char *name);
void fwnode_map_set(const char *name, struct fwnode_handle *fwnode);

typedef void (*trigger_notify_cb_t)(unsigned int *);
void set_trigger_notify_cb(trigger_notify_cb_t cb);

#endif
