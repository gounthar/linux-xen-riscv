/*
 * The confidential and proprietary information contained in this file may
 * only be used by a person authorised under and to the extent permitted
 * by a subsisting licensing agreement from Arm Technology (China) Co., Ltd.
 *
 *            (C) COPYRIGHT 2021-2021 Arm Technology (China) Co., Ltd.
 *                ALL RIGHTS RESERVED
 *
 * This entire notice must be reproduced on all copies of this file
 * and copies of this file may only be made by a person if such person is
 * permitted to do so under the terms of a subsisting license agreement
 * from Arm Technology (China) Co., Ltd.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 */

/****************************************************************************
 * Includes
 ****************************************************************************/

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/of.h>
#include "mvx_dev.h"
#include "mvx_if.h"
#include "mvx_hwreg.h"
#include "mvx_lsid.h"
#include "mvx_log_group.h"
#include "mvx_session.h"

/****************************************************************************
 * Private functions
 ****************************************************************************/

static bool is_alloc(struct mvx_lsid *lsid)
{
	uint32_t alloc;

	alloc = mvx_hwreg_read_lsid(lsid->hwreg, lsid->lsid, MVX_HWREG_ALLOC);

	return alloc != MVE_ALLOC_FREE;
}

static uint32_t get_core_lsid(uint32_t reg, unsigned int core)
{
	return (reg >> (MVE_CORELSID_LSID_BITS * core)) & MVX_CORELSID_LSID_MASK;
}

static uint32_t get_jobqueue_job(uint32_t reg, unsigned int nr)
{
	return (reg >> (MVE_JOBQUEUE_JOB_BITS * nr)) & MVE_JOBQUEUE_JOB_MASK;
}

static uint32_t set_jobqueue_job(uint32_t reg, unsigned int nr, uint32_t job)
{
	reg &= ~(MVE_JOBQUEUE_JOB_MASK << (nr * MVE_JOBQUEUE_JOB_BITS));
	reg |= job << (MVE_JOBQUEUE_JOB_BITS * nr);
	return reg;
}

static uint32_t get_jobqueue_lsid(uint32_t reg, unsigned int nr)
{
	return (reg >> (MVE_JOBQUEUE_JOB_BITS * nr + MVE_JOBQUEUE_LSID_SHIFT)) & MVE_JOBQUEUE_LSID_MASK;
}

static uint32_t set_lsid_ncores(uint32_t reg, unsigned int nr, unsigned int lsid, unsigned int ncores)
{
	reg &= ~(MVE_JOBQUEUE_JOB_MASK << (nr * MVE_JOBQUEUE_JOB_BITS));
	reg |= ((lsid << MVE_JOBQUEUE_LSID_SHIFT) | ((ncores - 1) << MVE_JOBQUEUE_NCORES_SHIFT))
	       << (nr * MVE_JOBQUEUE_JOB_BITS);

	return reg;
}

/**
 * wait_reset() - Reset the codec and wait until no core has a job.
 *
 * Return: true if the codec is idle.
 */
static bool wait_reset(struct mvx_hwreg *hwreg, uint32_t idle)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(1000);

	mvx_hwreg_write(hwreg, MVX_HWREG_RESET, 1);
	while (mvx_hwreg_read(hwreg, MVX_HWREG_CORELSID) != idle) {
		if (time_after(jiffies, timeout))
			return false;
		usleep_range(10, 50);
	}

	return true;
}

/**
 * mvx_lsid_reset_codec() - Reset the codec, if needed with its reset line.
 * @ctx:	Device context.
 *
 * Return: true if the codec is idle.
 */
bool mvx_lsid_reset_codec(struct mvx_dev_ctx *ctx)
{
	uint32_t idle = 0;
	uint32_t i;

	/* Not read from the codec: it may not answer any more. */
	for (i = ctx->ncores; i > 0; i--)
		idle = (idle << MVE_CORELSID_LSID_BITS) | MVX_CORELSID_LSID_MASK;

	if (wait_reset(&ctx->hwreg, idle))
		return true;

	MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_WARNING, "The codec does not reset, use the reset line.");
	/* The interrupt handler reads registers of the codec. */
	disable_irq(ctx->irq);
	if (reset_control_assert(ctx->rst) != 0)
		MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_ERROR, "Cannot assert the reset line.");
	usleep_range(10, 50);
	reset_control_deassert(ctx->rst);
	usleep_range(10, 50);
	enable_irq(ctx->irq);
	if (wait_reset(&ctx->hwreg, idle))
		return true;

	MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_ERROR, "The codec stays busy after a reset.");
	return false;
}

/**
 * terminate() - Terminate the job of an LSID.
 *
 * The caller holds the mutex of the scheduler, so don't wait forever for a
 * codec that hangs. The memory of the session is freed next and the cores may
 * still write to it, so reset the codec, with its external reset line if it
 * doesn't answer. That ends the jobs of the other sessions too, their
 * watchdogs report it. It also clears the MMU setup of their LSIDs, so free
 * all LSIDs: they have to be mapped again before they get a job.
 *
 * Return: true if the codec had to be reset.
 */
static bool terminate(struct mvx_lsid *lsid)
{
	struct mvx_dev_ctx *ctx = dev_get_drvdata(lsid->dev);
	struct mvx_hwreg *hwreg = lsid->hwreg;
	unsigned long timeout = jiffies + msecs_to_jiffies(1000);
	uint32_t jobqueue = 0;
	uint32_t i;

	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_TERMINATE, 1);
	while (mvx_hwreg_read_lsid(hwreg, lsid->lsid, MVX_HWREG_TERMINATE) != 0) {
		if (time_after(jiffies, timeout))
			goto reset;
		usleep_range(10, 50);
	}

	return false;

reset:
	MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_WARNING, "LSID does not terminate, reset the codec. lsid=%u.", lsid->lsid);

	mvx_lsid_reset_codec(ctx);

	for (i = 0; i < MVE_JOBQUEUE_NJOBS; i++)
		jobqueue = set_lsid_ncores(jobqueue, i, MVE_JOBQUEUE_JOB_INVALID, ctx->ncores);
	mvx_hwreg_write(hwreg, MVX_HWREG_JOBQUEUE, jobqueue);
	for (i = 0; i < ctx->scheduler.nlsid; i++) {
		mvx_hwreg_write_lsid(hwreg, i, MVX_HWREG_SCHED, 0);
		mvx_hwreg_write_lsid(hwreg, i, MVX_HWREG_ALLOC, MVE_ALLOC_FREE);
	}
	mvx_hwreg_write(hwreg, MVX_HWREG_CLKFORCE, 0);

	return true;
}

/****************************************************************************
 * Exported functions
 ****************************************************************************/

bool mvx_lsid_is_alloc(struct mvx_lsid *lsid)
{
	return is_alloc(lsid);
}

int mvx_lsid_construct(struct mvx_lsid *lsid, struct device *dev, struct mvx_hwreg *hwreg, unsigned int id)
{
	lsid->dev = dev;
	lsid->hwreg = hwreg;
	lsid->session = NULL;
	lsid->lsid = id;

	return 0;
}

void mvx_lsid_destruct(struct mvx_lsid *lsid) {}

int mvx_lsid_map(struct mvx_lsid *lsid, struct mvx_lsid_pcb *pcb)
{
	struct mvx_hwreg *hwreg = lsid->hwreg;
	uint32_t alloc;
	uint32_t busattr[4];

	/* Check that the LSID is not already allocated. */
	if (is_alloc(lsid)) {
		MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_WARNING,
			      "Failed to map session to LSID. LSID already allocated. lsid=%u.", lsid->lsid);
		return -EFAULT;
	}

	/* Allocate LSID. */
	alloc = pcb->nprot == 0 ? MVE_ALLOC_PROTECTED : MVE_ALLOC_NON_PROTECTED;
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_ALLOC, alloc);

	/* A reset frees all LSIDs. */
	if (terminate(lsid))
		mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_ALLOC, alloc);

	/* Configure number of cores to use and which to cores to disable. */
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_CTRL, pcb->ctrl);

	/* Configure MMU L0 entry and flush MMU tables. */
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_MMU_CTRL, pcb->mmu_ctrl);
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_FLUSH_ALL, 0);

	if (of_property_read_u32_array(lsid->dev->of_node, "busattr", busattr, ARRAY_SIZE(busattr))) {
		MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_VERBOSE, "busattr in of_node is not available.");

		/* We apply default values in this case. */
		busattr[0] = 0;
		busattr[1] = 0;
		busattr[2] = 0x33;
		busattr[3] = 0x33;
	} else {
		int i;

		for (i = 0; i < ARRAY_SIZE(busattr); i++)
			MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_VERBOSE, "busattr[%d] = 0x%x.", i, busattr[i]);
	}

	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_BUSATTR_0, busattr[0]);
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_BUSATTR_1, busattr[1]);
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_BUSATTR_2, busattr[2]);
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_BUSATTR_3, busattr[3]);

	/* Restore interrupt registers. */
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_LIRQVE, 0);
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_IRQHOST, pcb->irqhost);

	/*
	 * Make sure all register writes have completed before scheduling is
	 * enabled.
	 */
	wmb();

	/* Enable scheduling. */
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_SCHED, 1);

	return 0;
}

void mvx_lsid_unmap(struct mvx_lsid *lsid, struct mvx_lsid_pcb *pcb)
{
	struct mvx_hwreg *hwreg = lsid->hwreg;

	if (!is_alloc(lsid)) {
		MVX_LOG_PRINT(&mvx_log_dev, MVX_LOG_WARNING, "LSID was not allocated. lsid=%u.", lsid->lsid);
		/* A reset may have lost an interrupt for the firmware. */
		pcb->irqhost = 1;
		return;
	}

	/* Disable scheduling. */
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_SCHED, 0);

	/* Store registers in process control block. */
	pcb->ctrl = mvx_hwreg_read_lsid(hwreg, lsid->lsid, MVX_HWREG_CTRL);
	pcb->mmu_ctrl = mvx_hwreg_read_lsid(hwreg, lsid->lsid, MVX_HWREG_MMU_CTRL);
	pcb->irqhost = mvx_hwreg_read_lsid(hwreg, lsid->lsid, MVX_HWREG_IRQHOST);
	pcb->nprot = mvx_hwreg_read_lsid(hwreg, lsid->lsid, MVX_HWREG_NPROT);

	/* Deallocate LSID. */
	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_ALLOC, MVE_ALLOC_FREE);
}

int mvx_lsid_jobqueue_add(struct mvx_lsid *lsid, unsigned int ncores)
{
	struct mvx_hwreg *hwreg = lsid->hwreg;
	uint32_t jobqueue;
	int i;

	/* Without an MMU setup, the cores must not run. */
	if (!is_alloc(lsid))
		return -EFAULT;

	/* Disable scheduling. */
	mvx_hwreg_write(hwreg, MVX_HWREG_ENABLE, 0);

	jobqueue = mvx_hwreg_read(hwreg, MVX_HWREG_JOBQUEUE);

	/* Search if the LSID is already in the job queue. */
	for (i = 0; i < MVE_JOBQUEUE_NJOBS; i++)
		if (get_jobqueue_lsid(jobqueue, i) == lsid->lsid)
			goto jobqueue_enable;

	/* Search for a free slot in the job queue. */
	for (i = 0; i < MVE_JOBQUEUE_NJOBS; i++)
		if (get_jobqueue_lsid(jobqueue, i) == MVE_JOBQUEUE_JOB_INVALID) {
			jobqueue = set_lsid_ncores(jobqueue, i, lsid->lsid, ncores);
			mvx_hwreg_write(hwreg, MVX_HWREG_JOBQUEUE, jobqueue);
			break;
		}

jobqueue_enable:
	/* Reenable scheduling. */
	mvx_hwreg_write(hwreg, MVX_HWREG_ENABLE, 1);

	return i < MVE_JOBQUEUE_NJOBS ? 0 : -EAGAIN;
}

void mvx_lsid_send_irq(struct mvx_lsid *lsid)
{
	struct mvx_hwreg *hwreg = lsid->hwreg;

	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_IRQHOST, 1);
}

void mvx_lsid_flush_mmu(struct mvx_lsid *lsid)
{
	struct mvx_hwreg *hwreg = lsid->hwreg;

	mvx_hwreg_write_lsid(hwreg, lsid->lsid, MVX_HWREG_FLUSH_ALL, 0);
}

void mvx_lsid_terminate(struct mvx_lsid *lsid)
{
	terminate(lsid);
}

void mvx_lsid_jobqueue_remove(struct mvx_lsid *lsid)
{
	struct mvx_hwreg *hwreg = lsid->hwreg;
	uint32_t jobqueue;
	int i;
	int j;
	uint32_t ncores = mvx_hwreg_read(hwreg, MVX_HWREG_NCORES);

	/* Disable scheduling. */
	mvx_hwreg_write(hwreg, MVX_HWREG_ENABLE, 0);

	jobqueue = mvx_hwreg_read(hwreg, MVX_HWREG_JOBQUEUE);

	/* Copy job entries that do not match the LSID to be removed. */
	for (i = 0, j = 0; i < MVE_JOBQUEUE_NJOBS; i++)
		if (get_jobqueue_lsid(jobqueue, i) != lsid->lsid)
			jobqueue = set_jobqueue_job(jobqueue, j++, get_jobqueue_job(jobqueue, i));

	/* Blank out remaining job entries. */
	for (; j < MVE_JOBQUEUE_NJOBS; j++)
		jobqueue = set_lsid_ncores(jobqueue, j, MVE_JOBQUEUE_JOB_INVALID, ncores);

	mvx_hwreg_write(hwreg, MVX_HWREG_JOBQUEUE, jobqueue);

	/* Reenable scheduling. */
	mvx_hwreg_write(hwreg, MVX_HWREG_ENABLE, 1);
}

bool mvx_lsid_idle(struct mvx_lsid *lsid)
{
	struct mvx_hwreg *hwreg = lsid->hwreg;
	uint32_t jobqueue;
	uint32_t corelsid;
	uint32_t ncores;
	uint32_t i;

	jobqueue = mvx_hwreg_read(hwreg, MVX_HWREG_JOBQUEUE);
	corelsid = mvx_hwreg_read(hwreg, MVX_HWREG_CORELSID);
	ncores = mvx_hwreg_read(hwreg, MVX_HWREG_NCORES);

	/* Check if LSID is found in job queue. */
	for (i = 0; i < MVE_JOBQUEUE_NJOBS; i++)
		if (get_jobqueue_lsid(jobqueue, i) == lsid->lsid)
			return false;

	/* Check if LSID is found in core lsid. */
	for (i = 0; i < ncores; i++)
		if (get_core_lsid(corelsid, i) == lsid->lsid)
			return false;

	return true;
}
