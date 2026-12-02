/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef RKDEV_RK3588_VIDEO_H
#define RKDEV_RK3588_VIDEO_H

#include <asm/arch-rockchip/cru_rk3588.h>
#include <asm/io.h>
#include <dm/ofnode.h>
#include <linux/delay.h>

struct rk3588_video_mode {
	u32 pixel_hz;
	u16 width, hfront, hsync, hback;
	u16 height, vfront, vsync, vback;
	u8 vic;
	bool negative_sync;
	/* HDPTX ROPLL values for HDMI with a 24 MHz reference and 8 bpc. */
	u8 mdiv, sdiv, sdm_deno, sdm_num, sdm_negative, sdc_n, sdc_num, sdc_deno;
};

struct rk3588_dsi {
	struct rk3588_video_mode mode;
	void __iomem *host, *phy, *grf;
	unsigned int id, channel;
	bool display_on;
	bool powered;
};

/* RK3588 DT reset IDs are sparse; the CRU uses these register/bit pairs. */
#define CRU_RESET(reg, bit)	((RK3588_SOFTRST_CON(reg) << 4) | (bit))
#define PMU_RESET(reg, bit)	((RK3588_PMU_SOFTRST_CON(reg) << 4) | (bit))

static inline void __iomem *node_regs(ofnode node)
{
	fdt_addr_t addr = ofnode_valid(node) ? ofnode_get_addr(node) : FDT_ADDR_T_NONE;

	return addr == FDT_ADDR_T_NONE ? NULL : (void __iomem *)(uintptr_t)addr;
}

static inline void __iomem *phandle_regs(ofnode node, const char *name)
{
	return node_regs(ofnode_parse_phandle(node, name, 0));
}

static inline void hiword(void __iomem *reg, u32 mask, u32 value)
{
	writel(mask << 16 | (value & mask), reg);
}

static inline void gate_enable(unsigned int reg, u32 mask)
{
	hiword((void __iomem *)CRU_BASE + RK3588_CLKGATE_CON(reg), mask, 0);
}

static inline void reset_set(unsigned int reset, bool assert)
{
	u32 mask = BIT(reset & 15);

	hiword((void __iomem *)CRU_BASE + (reset >> 4), mask, assert ? mask : 0);
}

static inline void reset_pulse(unsigned int id)
{
	reset_set(id, true);
	udelay(20);
	reset_set(id, false);
}

int rk3588_dsi_find(ofnode vop, struct rk3588_dsi *dsi);
int rk3588_dsi_enable(struct rk3588_dsi *dsi, ulong gpll);
void rk3588_dsi_disable(struct rk3588_dsi *dsi);

#endif
