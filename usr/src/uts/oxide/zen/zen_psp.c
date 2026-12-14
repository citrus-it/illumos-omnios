/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright 2026 Oxide Computer Company
 */

/*
 * Access to the AMD Platform Security Processor (PSP) during boot, before
 * the psp driver is available.
 */

#include <sys/types.h>
#include <sys/stdbool.h>
#include <sys/errno.h>
#include <sys/cmn_err.h>
#include <sys/debug.h>
#include <sys/ddi.h>
#include <sys/sunddi.h>
#include <sys/ddi_subrdefs.h>
#include <sys/machparam.h>
#include <sys/machsystm.h>
#include <sys/sysmacros.h>
#include <sys/clock.h>
#include <sys/platform_detect.h>
#include <sys/x86_archext.h>
#include <sys/amdzen/psp.h>
#include <vm/as.h>
#include <vm/hat.h>

#include <sys/io/zen/fabric_impl.h>
#include <sys/io/zen/psp.h>
#include <sys/io/zen/smn.h>

/*
 * The mailbox is first polled a number of times without any delay and then
 * once every millisecond until we give up on the PSP. The limit was chosen
 * based on the delay observed when waiting for the PSP at the start of boot,
 * with a fair bit of margin:
 * - Gimlet + Milan (EPYC 7713P 64c) ~91000 ticks
 * - Cosmo  + Turin (EPYC 9655P 96c) ~2800000000 ticks
 * (Note at that point we're still running at the boot frequency)
 */
#define	ZEN_PSP_C2P_POLL_SPINS	25
#define	ZEN_PSP_C2P_POLL_MAX	5000

/*
 * The PSP requires the buffers given to it to be physically contiguous and the
 * mailbox buffer to have 32 byte alignment. Using a fresh page meets both
 * requirements.
 */
static void *
zen_psp_page_alloc(paddr_t *pap)
{
	ddi_dma_attr_t attr;
	void *page;

	zen_fabric_dma_attr(&attr);
	page = contig_alloc(MMU_PAGESIZE, &attr, MMU_PAGESIZE, 1);
	VERIFY3P(page, !=, NULL);
	memset(page, 0, MMU_PAGESIZE);
	*pap = mmu_ptob((paddr_t)hat_getpfnum(kas.a_hat, page));

	return (page);
}

int
zen_psp_c2p_wait(zen_iodie_t *iodie, uint32_t *valp)
{
	const smn_reg_t reg = PSP_C2PMBOX(oxide_zen_family());

	for (uint_t i = 0; i < ZEN_PSP_C2P_POLL_MAX; i++) {
		*valp = (iodie != NULL) ? zen_smn_read(iodie, reg) :
		    zen_smn_mech1_read(reg);

		if (PSP_C2PMBOX_GET_RECOVERY(*valp) != 0)
			return (EIO);

		if (PSP_C2PMBOX_GET_READY(*valp) != 0)
			return (0);

		if (i >= ZEN_PSP_C2P_POLL_SPINS)
			eb_pausems(1);
	}

	return (ETIMEDOUT);
}

int
zen_psp_c2p_cmd(zen_iodie_t *iodie, cpu2psp_mbox_cmd_t cmd,
    c2p_mbox_buffer_hdr_t *buf)
{
	const x86_processor_family_t fam = oxide_zen_family();
	const size_t len = buf->c2pmb_size;
	c2p_mbox_buffer_hdr_t *mbox;
	paddr_t pa;
	uint32_t val;
	int ret;

	VERIFY3P(iodie, !=, NULL);
	VERIFY3U(len, >=, sizeof (*buf));
	VERIFY3U(len, <=, MMU_PAGESIZE);

	if ((ret = zen_psp_c2p_wait(iodie, &val)) != 0)
		return (ret);

	mbox = zen_psp_page_alloc(&pa);
	memcpy(mbox, buf, len);

	zen_smn_write(iodie, PSP_C2PMBOX_BUF_ADDR_HI(fam),
	    (uint32_t)(pa >> 32));
	zen_smn_write(iodie, PSP_C2PMBOX_BUF_ADDR_LO(fam), (uint32_t)pa);
	zen_smn_write(iodie, PSP_C2PMBOX(fam), PSP_C2PMBOX_SET_CMD_ID(0, cmd));

	/*
	 * If the command does not complete the PSP may still write to the
	 * buffer, so we can't free it.
	 */
	if ((ret = zen_psp_c2p_wait(iodie, &val)) != 0)
		return (ret);

	memcpy(buf, mbox, len);
	buf->c2pmb_status = PSP_C2PMBOX_GET_STATUS(val);
	contig_free(mbox, MMU_PAGESIZE);

	return (0);
}

static bool
zen_psp_c2p_cmd_ok(zen_iodie_t *iodie, cpu2psp_mbox_cmd_t cmd,
    c2p_mbox_buffer_hdr_t *buf, const char *desc)
{
	const int ret = zen_psp_c2p_cmd(iodie, cmd, buf);

	if (ret != 0) {
		cmn_err(CE_WARN,
		    "PSP %s (command 0x%x) did not complete: error %d",
		    desc, cmd, ret);
		return (false);
	}

	if (buf->c2pmb_status != 0) {
		cmn_err(CE_WARN, "PSP %s (command 0x%x) failed: status 0x%x",
		    desc, cmd, buf->c2pmb_status);
		return (false);
	}

	return (true);
}

bool
zen_psp_df_reg_write(zen_iodie_t *iodie, const psp_df_reg_write_t *writes,
    uint_t nwrites)
{
	while (nwrites > 0) {
		const uint_t count = MIN(nwrites, PSP_DF_REG_WRITE_MAX);
		c2p_mbox_df_reg_buffer_t buf = { 0 };

		buf.c2pmdrb_hdr.c2pmb_size =
		    offsetof(c2p_mbox_df_reg_buffer_t, c2pmdrb_writes) +
		    count * sizeof (*writes);
		buf.c2pmdrb_count = count;
		memcpy(buf.c2pmdrb_writes, writes, count * sizeof (*writes));

		if (!zen_psp_c2p_cmd_ok(iodie, C2P_MBOX_CMD_DF_REG_WRITE,
		    &buf.c2pmdrb_hdr, "DF register write")) {
			return (false);
		}

		writes += count;
		nwrites -= count;
	}

	return (true);
}

bool
zen_psp_df_mmio_config(zen_iodie_t *iodie, uint32_t first,
    const psp_df_mmio_rule_t *rules, uint_t nrules)
{
	const uint32_t size = nrules * sizeof (*rules);
	c2p_mbox_config_buffer_t buf = { 0 };
	psp_df_mmio_config_t *config;
	paddr_t pa;
	bool ret;

	VERIFY3U(nrules, >, 0);
	VERIFY3U(first + nrules, <=, PSP_DF_MMIO_MAX_RULES);

	config = zen_psp_page_alloc(&pa);
	config->pdmc_first = first;
	config->pdmc_size = size;
	memcpy(config->pdmc_rules, rules, size);

	buf.c2pmcb_hdr.c2pmb_size = sizeof (buf);
	buf.c2pmcb_id = PSP_CONFIG_ID_DF_MMIO;
	buf.c2pmcb_args[0] = offsetof(psp_df_mmio_config_t, pdmc_rules) + size;
	buf.c2pmcb_args[1] = (uint32_t)(pa >> 32);
	buf.c2pmcb_args[2] = (uint32_t)pa;

	ret = zen_psp_c2p_cmd_ok(iodie, C2P_MBOX_CMD_SET_CONFIG,
	    &buf.c2pmcb_hdr, "DF MMIO configuration");
	contig_free(config, MMU_PAGESIZE);

	return (ret);
}

bool
zen_psp_df_lock(zen_iodie_t *iodie)
{
	c2p_mbox_buffer_hdr_t buf = { .c2pmb_size = sizeof (buf) };

	return (zen_psp_c2p_cmd_ok(iodie, C2P_MBOX_CMD_DF_LOCK, &buf,
	    "DF lock"));
}
