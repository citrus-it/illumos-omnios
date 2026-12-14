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

#ifndef	_SYS_IO_ZEN_PSP_H
#define	_SYS_IO_ZEN_PSP_H

/*
 * Routines for communicating with the PSP during boot. These poll, have no
 * locking and therefore may only be used while the system is single threaded.
 * The psp driver provides access to the PSP after that.
 *
 * Each of these routines takes an IO die, which must be the primary IO die as
 * that is the one through which the PSP is reached. zen_psp_c2p_wait() can be
 * passed NULL instead in which case it will access the mailbox with I/O
 * port-based PCI configuration space access. This is necessary to use it
 * before the fabric is initialised and the IO dies have been discovered.
 */

#include <sys/types.h>
#include <sys/stdbool.h>
#include <sys/amdzen/psp.h>

#include <sys/io/zen/fabric.h>

#ifdef	__cplusplus
extern "C" {
#endif

/*
 * Wait for the PSP to be ready to accept a command through the CPU-to-PSP
 * mailbox. The last value read from the mailbox register is returned via the
 * final argument. This returns 0 if the PSP is ready, EIO if it has indicated
 * that firmware recovery is required and ETIMEDOUT if it didn't become ready.
 */
extern int zen_psp_c2p_wait(zen_iodie_t *, uint32_t *);

/*
 * Send a command to the PSP through the CPU-to-PSP mailbox and wait for it to
 * complete. This returns 0 if the PSP processed the command, in which case the
 * status in the buffer header is that of the command itself, or otherwise one
 * of the errors from zen_psp_c2p_wait().
 */
extern int zen_psp_c2p_cmd(zen_iodie_t *, cpu2psp_mbox_cmd_t,
    c2p_mbox_buffer_hdr_t *);

/*
 * The following each send a single type of command and return whether it
 * succeeded. A warning is logged if it did not.
 */
extern bool zen_psp_df_reg_write(zen_iodie_t *, const psp_df_reg_write_t *,
    uint_t);
extern bool zen_psp_df_mmio_config(zen_iodie_t *, uint32_t,
    const psp_df_mmio_rule_t *, uint_t);
extern bool zen_psp_df_lock(zen_iodie_t *);

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_IO_ZEN_PSP_H */
