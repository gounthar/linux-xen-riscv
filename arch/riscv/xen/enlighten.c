// SPDX-License-Identifier: GPL-2.0-only
#include <xen/xen.h>
#include <xen/events.h>
#include <xen/grant_table.h>
#include <xen/hvm.h>
#include <xen/interface/vcpu.h>
#include <xen/interface/xen.h>
#include <xen/interface/memory.h>
#include <xen/interface/hvm/params.h>
#include <xen/features.h>
#include <xen/platform_pci.h>
#include <xen/xenbus.h>
#include <xen/page.h>
#include <xen/interface/sched.h>
#include <xen/xen-ops.h>
#include <asm/xen/hypervisor.h>
#include <asm/xen/hypercall.h>
#include <asm/csr.h>
#include <asm/timex.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqreturn.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_fdt.h>
#include <linux/of_irq.h>
#include <linux/of_address.h>
#include <linux/cpuidle.h>
#include <linux/delay.h>
#include <linux/cpufreq.h>
#include <linux/cpu.h>
#include <linux/console.h>
#include <linux/pvclock_gtod.h>
#include <linux/reboot.h>
#include <linux/tick.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>
#include <linux/timekeeper_internal.h>
#include <linux/virtio_anchor.h>

#include <linux/math64.h>
#include <linux/mm.h>

static struct start_info _xen_start_info;
struct start_info *xen_start_info = &_xen_start_info;
EXPORT_SYMBOL(xen_start_info);

enum xen_domain_type xen_domain_type = XEN_NATIVE;
EXPORT_SYMBOL(xen_domain_type);

struct shared_info xen_dummy_shared_info;
struct shared_info *HYPERVISOR_shared_info = (void *)&xen_dummy_shared_info;

DEFINE_PER_CPU(struct vcpu_info *, xen_vcpu);
static struct vcpu_info __percpu *xen_vcpu_info;

/* Linux <-> Xen vCPU id mapping */
DEFINE_PER_CPU(uint32_t, xen_vcpu_id);
EXPORT_PER_CPU_SYMBOL(xen_vcpu_id);

/* These are unused until we support booting "pre-ballooned" */
unsigned long xen_released_pages;
struct xen_memory_region xen_extra_mem[XEN_EXTRA_MEM_MAX_REGIONS] __initdata;

static __read_mostly unsigned int xen_events_irq;
/* The event interrupt's bit in sip, from its hwirq in the DT */
static __read_mostly unsigned long xen_events_ip_bit;
static __read_mostly phys_addr_t xen_grant_frames;

#define GRANT_TABLE_INDEX   0
#define EXT_REGION_INDEX    1

uint32_t xen_start_flags;
EXPORT_SYMBOL(xen_start_flags);

struct device_node *xen_node;

int xen_unmap_domain_gfn_range(struct vm_area_struct *vma,
					int nr, struct page **pages)
{
	return xen_xlate_unmap_gfn_range(vma, nr, pages);
}
EXPORT_SYMBOL_GPL(xen_unmap_domain_gfn_range);

/* What the time CSR was when CLOCK_MONOTONIC was zero */
static u64 xen_start_cycles;

static void xen_read_wallclock(struct timespec64 *ts)
{
	u32 version;
	struct timespec64 now;
	struct shared_info *s = HYPERVISOR_shared_info;
	struct pvclock_wall_clock *wall_clock = &(s->wc);

	/* get wallclock at system boot */
	do {
		version = wall_clock->version;
		rmb();		/* fetch version before time */
		now.tv_sec  = ((uint64_t)wall_clock->sec_hi << 32) | wall_clock->sec;
		now.tv_nsec = wall_clock->nsec;
		rmb();		/* fetch time before checking version */
	} while ((wall_clock->version & 1) || (version != wall_clock->version));

	/*
	 * Time since system boot, as Xen counts it. CLOCK_MONOTONIC stands still
	 * while the guest is suspended, and can't be read then.
	 */
	*ts = timespec64_add(now, ns_to_timespec64(
		mul_u64_u64_div_u64(get_cycles64() - xen_start_cycles,
				    NSEC_PER_SEC, riscv_timebase)));
}

/* Whether read_persistent_clock64() knew the date when it was last called */
static bool xen_date_known;
/* The date wasn't known when the guest suspended */
static bool xen_suspend_no_date;

/*
 * For the timekeeping core, which reads this when the guest suspends and when
 * it resumes, and moves the date on by the difference. So if there was no date
 * the first time, don't return one the second time.
 */
void read_persistent_clock64(struct timespec64 *ts)
{
	*ts = (struct timespec64){ };
	xen_date_known = false;

	if (!xen_domain() || xen_initial_domain() || xen_suspend_no_date ||
	    HYPERVISOR_shared_info == &xen_dummy_shared_info)
		return;

	xen_read_wallclock(ts);

	/*
	 * Until dom0 has told Xen the time, this is zero or the time between
	 * the start of Xen and of this guest.
	 */
	if (ts->tv_sec < mktime64(2000, 1, 1, 0, 0, 0))
		*ts = (struct timespec64){ };
	else
		xen_date_known = true;
}

static int xen_pvclock_gtod_notify(struct notifier_block *nb,
				   unsigned long was_set, void *priv)
{
	/* Protected by the calling core code serialization */
	static struct timespec64 next_sync;

	struct xen_platform_op op;
	struct timespec64 now, system_time;
	struct timekeeper *tk = priv;

	now.tv_sec = tk->xtime_sec;
	now.tv_nsec = (long)(tk->tkr_mono.xtime_nsec >> tk->tkr_mono.shift);
	system_time = timespec64_add(now, tk->wall_to_monotonic);

	/*
	 * We only take the expensive HV call when the clock was set
	 * or when the 11 minutes RTC synchronization time elapsed.
	 */
	if (!was_set && timespec64_compare(&now, &next_sync) < 0)
		return NOTIFY_OK;

	op.cmd = XENPF_settime64;
	op.u.settime64.mbz = 0;
	op.u.settime64.secs = now.tv_sec;
	op.u.settime64.nsecs = now.tv_nsec;
	op.u.settime64.system_time = timespec64_to_ns(&system_time);
	(void)HYPERVISOR_platform_op(&op);

	/*
	 * Move the next drift compensation time 11 minutes
	 * ahead. That's emulating the sync_cmos_clock() update for
	 * the hardware RTC.
	 */
	next_sync = now;
	next_sync.tv_sec += 11 * 60;

	return NOTIFY_OK;
}

static struct notifier_block xen_pvclock_gtod_notifier = {
	.notifier_call = xen_pvclock_gtod_notify,
};

static void xen_register_vcpu_info(unsigned int cpu)
{
	struct vcpu_register_vcpu_info info;
	struct vcpu_info *vcpup = per_cpu_ptr(xen_vcpu_info, cpu);

	info.mfn = percpu_to_gfn(vcpup);
	info.offset = xen_offset_in_page(vcpup);

	BUG_ON(HYPERVISOR_vcpu_op(VCPUOP_register_vcpu_info, xen_vcpu_nr(cpu),
				  &info));
	per_cpu(xen_vcpu, cpu) = vcpup;
}

static int xen_starting_cpu(unsigned int cpu)
{

	/*
	 * VCPUOP_register_vcpu_info cannot be called twice for the same
	 * vcpu, so if vcpu_info is already registered, just get out. This
	 * can happen with cpu-hotplug.
	 */
	if (per_cpu(xen_vcpu, cpu) != NULL)
		goto after_register_vcpu_info;

	pr_info("Xen: initializing cpu%d\n", cpu);
	xen_register_vcpu_info(cpu);

after_register_vcpu_info:
	enable_percpu_irq(xen_events_irq, IRQ_TYPE_NONE);
	return 0;
}

static int xen_dying_cpu(unsigned int cpu)
{
	disable_percpu_irq(xen_events_irq);
	return 0;
}

void xen_reboot(int reason)
{
}

static int xen_restart(struct notifier_block *nb, unsigned long action,
					void *data)
{
	return 0;
}

static struct notifier_block xen_restart_nb = {
	.notifier_call = xen_restart,
	.priority = 192,
};

static void xen_power_off(void)
{
}

static irqreturn_t xen_riscv_callback(int irq, void *arg)
{
	/*
	 * Xen raises the event upcall in hvip and, left alone, only drops it
	 * when this vCPU next traps into Xen, so the interrupt keeps firing
	 * with nothing pending. Xen does not delegate it (hideleg) but sets it
	 * in hvien, so sip has a writable alias of that hvip bit (AIA,
	 * "Interrupt filtering and virtual interrupts for VS level"): clear it
	 * here, without a trap. Clear it before the scan: an event that
	 * arrives during the scan is either picked up by it or raises the bit
	 * again. Read and write rather than csr_clear(): on the SpacemiT K3 a
	 * csrrc on sip also clears a pending SSIP, which loses an IPI.
	 *
	 * SSIP is written as 1, whatever was read. An IPI that arrives between the
	 * read and the write would be lost otherwise: nothing raises it again, and
	 * ipi_mux doesn't send one that it still has as pending. The cost is an IPI
	 * with nothing to do after an upcall.
	 */
	csr_write(CSR_IP, (csr_read(CSR_IP) & ~xen_events_ip_bit) | IE_SIE);
	xen_evtchn_do_upcall();
	return IRQ_HANDLED;
}

static __initdata struct {
	const char *compat;
	const char *prefix;
	const char *version;
	bool found;
} hyper_node = {"xen,xen", "xen,xen-", NULL, false};

static int __init fdt_find_hyper_node(unsigned long node, const char *uname,
					int depth, void *data)
{
	const void *s = NULL;
	int len;

	if (depth != 1 || strcmp(uname, "hypervisor") != 0)
		return 0;

	if (of_flat_dt_is_compatible(node, hyper_node.compat))
		hyper_node.found = true;

	s = of_get_flat_dt_prop(node, "compatible", &len);
	if (s && strlen(hyper_node.prefix) + 3 < len &&
	    !strncmp(hyper_node.prefix, s, strlen(hyper_node.prefix)))
		hyper_node.version = s + strlen(hyper_node.prefix);

	return 0;
}

/*
 * See Documentation/devicetree/bindings/arm/xen.txt for the documentation
 * of the Xen device tree format, which RISC-V reuses unchanged.
 */
void __init xen_early_init(void)
{
	of_scan_flat_dt(fdt_find_hyper_node, NULL);
	if (!hyper_node.found) {
		pr_debug("No Xen support\n");
		return;
	}

	if (hyper_node.version == NULL) {
		pr_debug("Xen version not found\n");
		return;
	}

	pr_info("Xen %s support found\n", hyper_node.version);

	xen_domain_type = XEN_HVM_DOMAIN;

	xen_setup_features();

	if (xen_feature(XENFEAT_dom0))
		xen_start_flags |= SIF_INITDOMAIN|SIF_PRIVILEGED;

	if (!console_set_on_cmdline && !xen_initial_domain())
		add_preferred_console("hvc", 0, NULL);
}

static void __init xen_dt_guest_init(void)
{
	struct resource res;

	xen_node = of_find_compatible_node(NULL, NULL, "xen,xen");
	if (!xen_node) {
		pr_err("Xen support was detected before, but it has disappeared\n");
		goto out;
	}

	xen_events_irq = irq_of_parse_and_map(xen_node, 0);
	if (!xen_events_irq){
		pr_err("Xen events irq not found\n");
		goto out;

	}
	xen_events_ip_bit = BIT(irqd_to_hwirq(irq_get_irq_data(xen_events_irq)));
	if (of_address_to_resource(xen_node, GRANT_TABLE_INDEX, &res)) {
		pr_err("Xen grant table region is not found\n");
		goto out;
	}
	xen_grant_frames = res.start;
out:
	of_node_put(xen_node);
	xen_node = NULL;
}

static void xen_map_shared_info(struct shared_info *page)
{
	struct xen_add_to_physmap xatp = {
		.domid = DOMID_SELF,
		.idx = 0,
		.space = XENMAPSPACE_shared_info,
		.gpfn = virt_to_gfn(page),
	};

	if (HYPERVISOR_memory_op(XENMEM_add_to_physmap, &xatp))
		BUG();
}

static int __init xen_guest_init(void)
{
	struct shared_info *shared_info_page = NULL;
	int rc, cpu;

	if (!xen_domain())
		return 0;

	if (IS_ENABLED(CONFIG_XEN_VIRTIO))
		virtio_set_mem_acc_cb(xen_virtio_restricted_mem_acc);

	xen_dt_guest_init();

	shared_info_page = (struct shared_info *)get_zeroed_page(GFP_KERNEL);

	if (!shared_info_page) {
		pr_err("not enough memory\n");
		return -ENOMEM;
	}
	xen_map_shared_info(shared_info_page);

	xen_start_cycles = get_cycles64() -
		mul_u64_u64_div_u64(ktime_get_ns(), riscv_timebase,
				    NSEC_PER_SEC);

	HYPERVISOR_shared_info = (struct shared_info *)shared_info_page;

	/* xen_vcpu is a pointer to the vcpu_info struct in the shared_info
	 * page, we use it in the event channel upcall and in some pvclock
	 * related functions.
	 * The shared info contains exactly 1 CPU (the boot CPU). The guest
	 * is required to use VCPUOP_register_vcpu_info to place vcpu info
	 * for secondary CPUs as they are brought up.
	 * For uniformity we use VCPUOP_register_vcpu_info even on cpu0.
	 */
	xen_vcpu_info = __alloc_percpu(sizeof(struct vcpu_info),
				       1 << fls(sizeof(struct vcpu_info) - 1));
	if (xen_vcpu_info == NULL)
		return -ENOMEM;

	/* Direct vCPU id mapping for RISC-V guests. */
	for_each_possible_cpu(cpu)
		per_cpu(xen_vcpu_id, cpu) = cpu;

	if (!xen_grant_frames) {
		xen_auto_xlat_grant_frames.count = gnttab_max_grant_frames();
		rc = xen_xlate_map_ballooned_pages(&xen_auto_xlat_grant_frames.pfn,
										   &xen_auto_xlat_grant_frames.vaddr,
										   xen_auto_xlat_grant_frames.count);
	} else
		rc = gnttab_setup_auto_xlat_frames(xen_grant_frames);
	if (rc) {
		free_percpu(xen_vcpu_info);
		return rc;
	}
	gnttab_init();

	/*
	 * Making sure board specific code will not set up ops for
	 * cpu idle and cpu freq.
	 */
	disable_cpuidle();
	disable_cpufreq();

	xen_init_IRQ();

	if (request_percpu_irq(xen_events_irq, xen_riscv_callback,
			       "events", &xen_vcpu)) {
		pr_err("Error request IRQ %d\n", xen_events_irq);
		return -EINVAL;
	}

	if (xen_initial_domain())
		pvclock_gtod_register_notifier(&xen_pvclock_gtod_notifier);

	return cpuhp_setup_state(CPUHP_AP_RISCV_XEN_STARTING,
				 "riscv/xen:starting", xen_starting_cpu,
				 xen_dying_cpu);
}
early_initcall(xen_guest_init);

static int xen_starting_runstate_cpu(unsigned int cpu)
{
	return 0;
}

static int __init xen_late_init(void)
{
	if (!xen_domain())
		return -ENODEV;

	if (!xen_initial_domain()) {
		struct timespec64 ts;

		/* Keep the date we have rather than going back to 1970. */
		read_persistent_clock64(&ts);
		if (ts.tv_sec)
			do_settimeofday64(&ts);
	}

	return 0;
}
late_initcall(xen_late_init);


/* The guest was restored: this is another domain than the one it suspended in */
static bool xen_restored;

/* Runs right after timekeeping_suspend(), with the other CPUs stopped */
void xen_arch_pre_suspend(void)
{
	xen_suspend_no_date = !xen_date_known;
}

/*
 * Runs on CPU 0 with interrupts off, and the other CPUs held in stop_machine().
 * A new domain has nothing at the place of the shared info, and doesn't know
 * where the vcpu_info are. The callers need both to set up the event channels.
 */
void xen_arch_post_suspend(int suspend_cancelled)
{
	unsigned int cpu;

	xen_restored = !suspend_cancelled;
	if (!xen_restored)
		return;

	/* Have xen_starting_cpu() register these when they come up. */
	for_each_possible_cpu(cpu)
		if (!cpu_online(cpu))
			per_cpu(xen_vcpu, cpu) = NULL;

	xen_map_shared_info(HYPERVISOR_shared_info);
	xen_register_vcpu_info(smp_processor_id());
}

static void xen_suspend_cpu(void *unused)
{
	/*
	 * syscore_suspend() does CPU 0. If it fails, nothing would resume the
	 * tick we had suspended here.
	 */
	if (smp_processor_id())
		tick_suspend_local();
}

void xen_arch_suspend(void)
{
	on_each_cpu(xen_suspend_cpu, NULL, 1);
}

static void xen_resume_cpu(void *unused)
{
	/* syscore_resume() and xen_arch_post_suspend() have done CPU 0. */
	if (!smp_processor_id())
		return;

	/*
	 * A vCPU can only register its own vcpu_info while it runs, so this
	 * couldn't be done before. An event which came earlier is not lost: Xen
	 * marks everything as pending when it takes a vcpu_info.
	 */
	if (xen_restored)
		xen_register_vcpu_info(smp_processor_id());

	/* The date has moved on, and with it the timers which are due. */
	tick_resume_local();
}

void xen_arch_resume(void)
{
	xen_suspend_no_date = false;

	on_each_cpu(xen_resume_cpu, NULL, 1);

	xen_restored = false;
}

/* empty stubs */
void xen_timer_resume(void) { }
