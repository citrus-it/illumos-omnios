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
 * Utility functions for accessing the Zen fabric in a
 * microarchitecture-independent manner.
 */

#include <sys/types.h>
#include <sys/stdbool.h>
#include <sys/sysmacros.h>
#include <sys/bitext.h>
#include <sys/cmn_err.h>
#include <sys/mutex.h>
#include <sys/pci_cfgspace.h>
#include <sys/pci_impl.h>
#include <io/amdzen/amdzen.h>
#include <sys/amdzen/df.h>
#include <sys/io/zen/fabric.h>
#include <sys/io/zen/fabric_impl.h>
#include <sys/io/zen/platform_impl.h>

#include <sys/io/zen/df_utils.h>


static void
zen_df_mech1_write32(const uint8_t dfno, const df_reg_def_t reg,
    const uint32_t val)
{
	VERIFY(!zen_fabric_io_pci_cfg_disabled);
	VERIFY(df_reg_valid(oxide_zen_platform_consts()->zpc_df_rev, reg));
	VERIFY3U(reg.drd_reg, <, 0x100);
	outl(PCI_CONFADD, PCI_CADDR1(AMDZEN_DF_BUSNO,
	    (AMDZEN_DF_FIRST_DEVICE + dfno), reg.drd_func, reg.drd_reg));
	outl(PCI_CONFDATA, val);
}

static uint32_t
zen_df_mech1_read32(const uint8_t dfno, const df_reg_def_t reg)
{
	VERIFY(!zen_fabric_io_pci_cfg_disabled);
	VERIFY(df_reg_valid(oxide_zen_platform_consts()->zpc_df_rev, reg));
	VERIFY3U(reg.drd_reg, <, 0x100);
	outl(PCI_CONFADD, PCI_CADDR1(AMDZEN_DF_BUSNO,
	    (AMDZEN_DF_FIRST_DEVICE + dfno), reg.drd_func, reg.drd_reg));
	return (inl(PCI_CONFDATA));
}

uint32_t
zen_df_mech1_indirect_bcast_read32(const uint8_t dfno, const df_reg_def_t reg)
{
	const df_rev_t df_rev = oxide_zen_platform_consts()->zpc_df_rev;
	df_reg_def_t ficaa, ficad;
	uint32_t fval = 0;

	VERIFY(df_reg_valid(df_rev, reg));
	switch (df_rev) {
	case DF_REV_3:
		ficaa = DF_FICAA_V2;
		ficad = DF_FICAD_LO_V2;
		fval = DF_FICAA_V2_SET_REG(fval, reg.drd_reg >>
		    DF_FICAA_REG_SHIFT);
		break;
	case DF_REV_4:
	case DF_REV_4D2:
		ficaa = DF_FICAA_V4;
		ficad = DF_FICAD_LO_V4;
		fval = DF_FICAA_V4_SET_REG(fval, reg.drd_reg >>
		    DF_FICAA_REG_SHIFT);
		break;
	default:
		panic("Unsupported DF revision %d", df_rev);
	}

	fval = DF_FICAA_V2_SET_TARG_INST(fval, 0);
	fval = DF_FICAA_V2_SET_FUNC(fval, reg.drd_func);
	fval = DF_FICAA_V2_SET_INST(fval, 0);
	fval = DF_FICAA_V2_SET_64B(fval, 0);

	zen_df_mech1_write32(dfno, ficaa, fval);

	return (zen_df_mech1_read32(dfno, ficad));
}

uint32_t
zen_df_early_read32(const df_reg_def_t def)
{
	VERIFY(df_reg_valid(oxide_zen_platform_consts()->zpc_df_rev, def));
	return (pci_getl_func(AMDZEN_DF_BUSNO, AMDZEN_DF_FIRST_DEVICE,
	    def.drd_func, def.drd_reg));
}

uint32_t
zen_df_bcast_read32(const zen_iodie_t *iodie, const df_reg_def_t def)
{
	VERIFY(df_reg_valid(iodie->zi_df_rev, def));
	return (pci_getl_func(AMDZEN_DF_BUSNO, iodie->zi_devno, def.drd_func,
	    def.drd_reg));
}

void
zen_df_bcast_write32(const zen_iodie_t *iodie, const df_reg_def_t def,
    const uint32_t val)
{
	VERIFY(df_reg_valid(iodie->zi_df_rev, def));
	pci_putl_func(AMDZEN_DF_BUSNO, iodie->zi_devno, def.drd_func,
	    def.drd_reg, val);
}

typedef struct zen_df_sec_range {
	uint16_t	zdsr_base;
	uint16_t	zdsr_limit;
	uint8_t		zdsr_lvls;
	bool		zdsr_tae;
} zen_df_sec_range_t;

/*
 * The register security settings of a DF. The slice locks are stored as a
 * 32-bit set for each function.
 */
typedef struct zen_df_sec {
	uint32_t		zds_locks[AMDZEN_MAX_DF_FUNCS];
	uint8_t			zds_lvls;
	zen_df_sec_range_t	zds_ranges[DF_SEC_NRANGES];
} zen_df_sec_t;

static void
zen_df_sec_read(const zen_iodie_t *iodie, zen_df_sec_t *sec)
{
	uint64_t locks;
	uint32_t val;

	switch (iodie->zi_df_rev) {
	case DF_REV_3:
		locks = zen_df_bcast_read32(iodie, DF_CFG_DEF_SEC_HI_V3);
		locks <<= 32;
		locks |= zen_df_bcast_read32(iodie, DF_CFG_DEF_SEC_LO_V3);
		for (uint_t i = 0; i < ARRAY_SIZE(sec->zds_locks); i++) {
			const uint_t low = i * DF_CFG_DEF_SEC_V3_FUNC_SLICES;

			sec->zds_locks[i] = bitx64(locks,
			    low + DF_CFG_DEF_SEC_V3_FUNC_SLICES - 1, low);
		}

		val = zen_df_bcast_read32(iodie, DF_CFG_DEF_SEC_MASK_V3);
		sec->zds_lvls = DF_CFG_DEF_SEC_MASK_GET_LVLS(val);

		for (uint_t i = 0; i < DF_SEC_NRANGES; i++) {
			zen_df_sec_range_t *range = &sec->zds_ranges[i];

			val = zen_df_bcast_read32(iodie, DF_SEC_RANGE_V3(i));
			range->zdsr_base = DF_SEC_RANGE_V3_GET_BASE(val);
			range->zdsr_limit = DF_SEC_RANGE_V3_GET_LIMIT(val);
			range->zdsr_lvls = DF_SEC_RANGE_V3_GET_LVLS(val);
			range->zdsr_tae = DF_SEC_RANGE_V3_GET_TAE(val) != 0;
		}
		break;
	case DF_REV_4:
	case DF_REV_4D2:
		for (uint_t i = 0; i < ARRAY_SIZE(sec->zds_locks); i++) {
			sec->zds_locks[i] = zen_df_bcast_read32(iodie,
			    DF_CFG_DEF_SEC_V4(i));
		}

		val = zen_df_bcast_read32(iodie, DF_CFG_DEF_SEC_MASK_V4);
		sec->zds_lvls = DF_CFG_DEF_SEC_MASK_GET_LVLS(val);

		for (uint_t i = 0; i < DF_SEC_NRANGES; i++) {
			zen_df_sec_range_t *range = &sec->zds_ranges[i];

			val = zen_df_bcast_read32(iodie, DF_SEC_RANGE_LO_V4(i));
			range->zdsr_base = DF_SEC_RANGE_LO_V4_GET_BASE(val);
			range->zdsr_lvls = DF_SEC_RANGE_LO_V4_GET_LVLS(val);
			range->zdsr_tae = DF_SEC_RANGE_LO_V4_GET_TAE(val) != 0;

			val = zen_df_bcast_read32(iodie, DF_SEC_RANGE_HI_V4(i));
			range->zdsr_limit = DF_SEC_RANGE_HI_V4_GET_LIMIT(val);
		}
		break;
	default:
		panic("Unsupported DF revision %d", iodie->zi_df_rev);
	}
}

/*
 * Determine whether the DF will discard a write from a core to a register. If
 * a range covers the register then only the range's trust levels are
 * considered. Otherwise the write is accepted if the register's slice is not
 * locked and the default mask includes our trust level.
 */
static bool
zen_df_sec_locked(const df_rev_t df_rev, const zen_df_sec_t *sec,
    const df_reg_def_t def)
{
	const uint_t shift = (df_rev == DF_REV_3) ?
	    DF_SEC_RANGE_V3_FUNC_SHIFT : DF_SEC_RANGE_V4_FUNC_SHIFT;
	const uint16_t addr = (def.drd_func << shift) |
	    (def.drd_reg >> DF_SEC_RANGE_REG_SHIFT);
	const uint_t slice = def.drd_reg >> DF_CFG_DEF_SEC_SLICE_SHIFT;
	const uint8_t core = 1 << DF_SEC_TRUST_LVL_CORE;

	for (uint_t i = 0; i < DF_SEC_NRANGES; i++) {
		const zen_df_sec_range_t *range = &sec->zds_ranges[i];

		if (addr < range->zdsr_base || addr > range->zdsr_limit)
			continue;

		return (!range->zdsr_tae || (range->zdsr_lvls & core) == 0);
	}

	if (bitx32(sec->zds_locks[def.drd_func], slice, slice) != 0)
		return (true);

	return ((sec->zds_lvls & core) == 0);
}

bool
zen_df_write_locked(const zen_iodie_t *iodie, const df_reg_def_t def)
{
	const df_rev_t df_rev = iodie->zi_df_rev;
	zen_df_sec_t sec;

	VERIFY(df_reg_valid(df_rev, def));
	zen_df_sec_read(iodie, &sec);

	return (zen_df_sec_locked(df_rev, &sec, def));
}

uint32_t
zen_df_read32(zen_iodie_t *iodie, const uint8_t inst, const df_reg_def_t def)
{
	const df_rev_t df_rev = iodie->zi_df_rev;
	df_reg_def_t ficaa, ficad;
	uint32_t val = 0;

	VERIFY(df_reg_valid(df_rev, def));
	switch (df_rev) {
	case DF_REV_3:
		ficaa = DF_FICAA_V2;
		ficad = DF_FICAD_LO_V2;
		val = DF_FICAA_V2_SET_REG(val, def.drd_reg >>
		    DF_FICAA_REG_SHIFT);
		break;
	case DF_REV_4:
	case DF_REV_4D2:
		ficaa = DF_FICAA_V4;
		ficad = DF_FICAD_LO_V4;
		val = DF_FICAA_V4_SET_REG(val, def.drd_reg >>
		    DF_FICAA_REG_SHIFT);
		break;
	default:
		panic("Unsupported DF revision %d", df_rev);
	}

	val = DF_FICAA_V2_SET_TARG_INST(val, 1);
	val = DF_FICAA_V2_SET_FUNC(val, def.drd_func);
	val = DF_FICAA_V2_SET_INST(val, inst);
	val = DF_FICAA_V2_SET_64B(val, 0);

	mutex_enter(&iodie->zi_df_ficaa_lock);
	pci_putl_func(AMDZEN_DF_BUSNO, iodie->zi_devno, ficaa.drd_func,
	    ficaa.drd_reg, val);
	val = pci_getl_func(AMDZEN_DF_BUSNO, iodie->zi_devno, ficad.drd_func,
	    ficad.drd_reg);
	mutex_exit(&iodie->zi_df_ficaa_lock);

	return (val);
}
