/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host-requested sync. The host sets WASM_IRQ_SYNC in wasm_host_irqs when it
 * may lose the session soon (a browser tab being hidden or closed), and then
 * waits for the device flush that follows. The handler runs in interrupt
 * context, so it only queues the work, which does what sync(2) does: write
 * back every filesystem, commit the journals and flush the devices.
 * Requests that arrive before the work runs coalesce into one sync; one that
 * arrives while it runs queues it once more.
 */

#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/syscalls.h>
#include <linux/workqueue.h>
#include <asm/irq.h>

static void wasm_sync_work_fn(struct work_struct *work)
{
	ksys_sync();
}

static DECLARE_WORK(wasm_sync_work, wasm_sync_work_fn);

static irqreturn_t wasm_sync_irq(int irq, void *dev_id)
{
	queue_work(system_dfl_wq, &wasm_sync_work);
	return IRQ_HANDLED;
}

static int __init wasm_sync_init(void)
{
	return request_irq(WASM_IRQ_SYNC, wasm_sync_irq, 0, "sync", NULL);
}
device_initcall(wasm_sync_init);
