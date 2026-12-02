// SPDX-License-Identifier: GPL-2.0+
/*
 * RK3588 DesignWare DSI2 boot output for a fixed RGB888, four-lane link.
 * The host and Samsung DC-PHY sequences are based on the Linux drivers.
 *
 * Copyright (c) 2023-2024 Rockchip Electronics Co., Ltd.
 * Copyright (c) 2024 Collabora Ltd.
 */

#include <div64.h>
#include <dm/ofnode_graph.h>
#include <fdtdec.h>
#include <linux/iopoll.h>
#include "rk3588-video.h"

#define DSI_POWER		0x00c
#define DSI_SOFT_RESET		0x010
#define DSI_MODE		0x018
#define DSI_MODE_STATUS		0x01c
#define DSI_CORE_STATUS		0x020
#define DSI_MANUAL_MODE		0x024
#define DSI_PHY_MODE		0x100
#define DSI_PHY_CLOCK		0x104
#define DSI_PHY_LP2HS		0x10c
#define DSI_PHY_HS2LP		0x114
#define DSI_PHY_IPI_RATIO	0x134
#define DSI_PHY_SYS_RATIO	0x13c
#define DSI_TX_OPTIONS		0x200
#define DSI_TX_VCID		0x204
#define DSI_VIDEO_CFG		0x20c
#define DSI_CMD_HEADER		0x2c0
#define DSI_IPI_COLOR		0x300
#define DSI_IPI_HSA		0x304
#define DSI_IPI_HBP		0x30c
#define DSI_IPI_HACT		0x314
#define DSI_IPI_HLINE		0x31c
#define DSI_IPI_VSA		0x324
#define DSI_IPI_VBP		0x32c
#define DSI_IPI_VACT		0x334
#define DSI_IPI_VFP		0x33c
#define DSI_IPI_PIXELS		0x344
#define DSI_COMMAND_MODE	2
#define DSI_VIDEO_MODE		3
#define DSI_COMMAND_PENDING	GENMASK(17, 16)

#define DCPHY_PLL_CON0		0x100
#define DCPHY_PLL_STATUS	0x140
#define DCPHY_PLL_EN		BIT(12)
#define DCPHY_PLL_LOCK		BIT(0)
#define DPHY_CLOCK_LANE		0x300
#define DPHY_LANE_STRIDE	0x100
#define DPHY_LANE_ENABLE	BIT(0)

#define DSI_HOST_HZ		396000000UL
#define DSI_PIXEL_HZ		148500000UL
#define DSI_LANE_RATE		990000000UL
#define DSI_PHY_HS_HZ		(DSI_LANE_RATE / 16)

struct rk3588_dsi_clock {
	unsigned int host_sel, phy_gate_reg, phy_gate_bit;
	unsigned int host_apb, host_sys, phy_apb, phy_grf, phy_master, phy_slave;
};

static const struct rk3588_dsi_clock dsi_clocks[] = {
	{ 114, 3, 14, CRU_RESET(53, 4), CRU_RESET(53, 6),
	  CRU_RESET(3, 14), CRU_RESET(3, 15), PMU_RESET(4, 3), PMU_RESET(4, 4) },
	{ 115, 4, 3, CRU_RESET(53, 5), CRU_RESET(53, 7),
	  CRU_RESET(4, 3), CRU_RESET(4, 4), PMU_RESET(4, 5), PMU_RESET(4, 6) },
};

int rk3588_dsi_find(ofnode vop, struct rk3588_dsi *dsi)
{
	struct display_timing timing;
	ofnode host, bridge, phy, input;
	u32 lanes[4], port;

	host = ofnode_parse_phandle(vop, "u-boot,dsi", 0);
	if (!ofnode_valid(host) || !ofnode_is_enabled(host))
		return -ENODEV;
	if (!ofnode_device_is_compatible(host, "rockchip,rk3588-mipi-dsi2"))
		return -EINVAL;

	input = ofnode_graph_get_endpoint_by_regs(host, 0, -1);
	if (!ofnode_valid(input))
		return -EINVAL;
	input = ofnode_graph_get_remote_port(input);
	phy = ofnode_parse_phandle(host, "phys", 0);
	bridge = ofnode_graph_get_remote_node(host, 1, -1);
	if (!ofnode_valid(input) || ofnode_read_u32(input, "reg", &port) || port != 2 ||
	    !ofnode_valid(phy) || !ofnode_is_enabled(phy) ||
	    !ofnode_device_is_compatible(phy, "rockchip,rk3588-mipi-dcphy") ||
	    !ofnode_valid(bridge) || !ofnode_is_enabled(bridge))
		return -EINVAL;

	dsi->host = node_regs(host);
	dsi->phy = node_regs(phy);
	dsi->grf = phandle_regs(host, "rockchip,grf");
	switch ((uintptr_t)dsi->host) {
	case 0xfde20000:
		dsi->id = 0;
		break;
	case 0xfde30000:
		dsi->id = 1;
		break;
	default:
		return -EINVAL;
	}
	if (!dsi->phy || !dsi->grf ||
	    ofnode_read_u32(bridge, "reg", &dsi->channel) || dsi->channel > 3 ||
	    ofnode_read_u32_array(bridge, "data-lanes", lanes, ARRAY_SIZE(lanes)) ||
	    lanes[0] != 1 || lanes[1] != 2 || lanes[2] != 3 || lanes[3] != 4 ||
	    ofnode_decode_display_timing(bridge, 0, &timing))
		return -EINVAL;

	/* The PLL and lane timing below are for a 148.5 MHz, 1080p RGB888 link. */
	if (timing.pixelclock.typ != DSI_PIXEL_HZ ||
	    timing.hactive.typ != 1920 || timing.vactive.typ != 1080 ||
	    timing.hfront_porch.typ > 4095 || timing.hback_porch.typ > 4095 ||
	    timing.hsync_len.typ > 255 || timing.vfront_porch.typ > 255 ||
	    timing.vback_porch.typ > 255 || timing.vsync_len.typ > 63 ||
	    timing.flags & (DISPLAY_FLAGS_INTERLACED | DISPLAY_FLAGS_DOUBLESCAN |
			    DISPLAY_FLAGS_DOUBLECLK))
		return -EINVAL;

	dsi->mode = (struct rk3588_video_mode) {
		.pixel_hz = timing.pixelclock.typ,
		.width = timing.hactive.typ,
		.hfront = timing.hfront_porch.typ,
		.hsync = timing.hsync_len.typ,
		.hback = timing.hback_porch.typ,
		.height = timing.vactive.typ,
		.vfront = timing.vfront_porch.typ,
		.vsync = timing.vsync_len.typ,
		.vback = timing.vback_porch.typ,
	};
	dsi->display_on = ofnode_read_bool(bridge, "u-boot,dcs-display-on");
	return 0;
}

static int dcphy_power_on(struct rk3588_dsi *dsi)
{
	const struct rk3588_dsi_clock *clock = &dsi_clocks[dsi->id];
	void __iomem *phy = dsi->phy;
	u32 val;
	int ret;

	/* Bias for D-PHY at a 400 mV output swing. */
	writel(0x10, phy + 0x000);
	writel(0x110, phy + 0x004);
	writel(0x3223, phy + 0x008);
	clrbits_le32(phy + 0x010, GENMASK(6, 5));

	/* 24 MHz reference: P = 2, M = 165, S = 1 gives 990 Mb/s per lane. */
	writel(0x202, phy + DCPHY_PLL_CON0);
	writel(0, phy + 0x104);
	writel(165, phy + 0x108);
	writel(BIT(10) | BIT(8), phy + 0x114);
	writel(0xf000, phy + 0x11c);
	writel(0xf000, phy + 0x120);

	for (unsigned int i = 0; i <= 4; i++) {
		void __iomem *lane = phy + DPHY_CLOCK_LANE + i * DPHY_LANE_STRIDE;

		writel(0x7133, lane + 0x08); /* TX edge control and drive strength */
		/* Samsung DC-PHY 990 Mb/s timing, clock lane then data lanes. */
		writel(0x11d0, lane + 0x30);
		writel(i ? 0x0627 : 0x0f27, lane + 0x34);
		writel(i ? 0x0535 : 0x053c, lane + 0x38);
		writel(i ? 0x0030 : 0x0003, lane + 0x3c);
		writel(0x01f4, lane + 0x40); /* 20 MHz escape clock counter */
	}
	setbits_le32(phy + DCPHY_PLL_CON0, DCPHY_PLL_EN);
	ret = readl_poll_timeout(phy + DCPHY_PLL_STATUS, val, val & DCPHY_PLL_LOCK, 20000);
	if (ret)
		return ret;
	for (unsigned int i = 0; i <= 4; i++) {
		void __iomem *lane = phy + DPHY_CLOCK_LANE + i * DPHY_LANE_STRIDE;

		writel(0x2000, lane + 4);
		setbits_le32(lane, DPHY_LANE_ENABLE);
	}
	reset_set(clock->phy_master, false);
	udelay(100);
	return 0;
}

static int dsi_set_mode(void __iomem *host, u32 mode)
{
	u32 val;

	writel(mode, host + DSI_MODE);
	return readl_poll_timeout(host + DSI_MODE_STATUS, val,
				  (val & GENMASK(3, 0)) == mode, 20000);
}

static u32 dsi_hperiod(u32 pixels)
{
	return DIV_ROUND_CLOSEST_ULL((u64)pixels * DSI_PHY_HS_HZ << 16, DSI_PIXEL_HZ);
}

int rk3588_dsi_enable(struct rk3588_dsi *dsi, ulong gpll)
{
	const struct rk3588_dsi_clock *clock = &dsi_clocks[dsi->id];
	const struct rk3588_video_mode *mode = &dsi->mode;
	void __iomem *cru = (void __iomem *)CRU_BASE;
	void __iomem *host = dsi->host;
	unsigned int div = gpll / DSI_HOST_HZ;
	u32 val;
	int ret;

	/* The D-PHY uses the existing 24 MHz reference shared with USB-DP. */
	if (!div || div > 128 || gpll != div * DSI_HOST_HZ ||
	    (readl(cru + RK3588_PMU_CLKSEL_CON(14)) & GENMASK(8, 0)))
		return -EINVAL;

	/* Select GPLL before enabling the host. The SPLL route can stall the IPI FIFO. */
	hiword(cru + RK3588_CLKSEL_CON(clock->host_sel), GENMASK(8, 0), div - 1);
	gate_enable(53, BIT(3) | BIT(4 + dsi->id) | BIT(6 + dsi->id));
	gate_enable(clock->phy_gate_reg, BIT(clock->phy_gate_bit) |
		    BIT(clock->phy_gate_bit + 1));
	reset_set(clock->phy_master, true);
	reset_pulse(clock->phy_apb);
	reset_pulse(clock->phy_grf);
	reset_set(clock->phy_slave, false);
	reset_pulse(clock->host_sys);
	reset_pulse(clock->host_apb);
	dsi->powered = true;

	/* 8-bit RGB, normal gating and no IPI shutdown. */
	hiword(dsi->grf + 4 * dsi->id, GENMASK(11, 0), 5 << 4);
	writel(0, host + DSI_SOFT_RESET);
	udelay(50);
	writel(7, host + DSI_SOFT_RESET);
	writel(0, host + DSI_POWER);
	writel(1, host + DSI_MANUAL_MODE);
	writel(BIT(8) | 3 << 4, host + DSI_PHY_MODE); /* 16-bit PPI, four lanes */
	val = DIV_ROUND_UP(DSI_HOST_HZ, 40000000UL) << 8;
	writel(val | BIT(0), host + DSI_PHY_CLOCK); /* Non-continuous during calibration */
	writel(dsi_hperiod(4), host + DSI_PHY_IPI_RATIO);
	writel(DIV_ROUND_CLOSEST_ULL((u64)DSI_PHY_HS_HZ << 16, DSI_HOST_HZ),
	       host + DSI_PHY_SYS_RATIO);
	/* LP-to-HS and HS-to-LP transitions in 16.16 D-PHY clock periods. */
	writel(0xd4f1a, host + DSI_PHY_LP2HS);
	writel(0xae64f, host + DSI_PHY_HS2LP);
	ret = dcphy_power_on(dsi);
	if (ret)
		return ret;

	writel(val, host + DSI_PHY_CLOCK); /* Continuous clock for video */
	writel(BIT(1), host + DSI_TX_OPTIONS); /* BTA enabled, no EoT packet */
	writel(dsi->channel, host + DSI_TX_VCID);
	writel(1, host + DSI_POWER);
	ret = dsi_set_mode(host, DSI_COMMAND_MODE);
	if (ret)
		return ret;

	writel(5 << 4, host + DSI_IPI_COLOR); /* RGB888 */
	writel(dsi_hperiod(mode->hsync), host + DSI_IPI_HSA);
	writel(dsi_hperiod(mode->hback), host + DSI_IPI_HBP);
	writel(dsi_hperiod(mode->width), host + DSI_IPI_HACT);
	writel(dsi_hperiod(mode->width + mode->hfront + mode->hsync + mode->hback),
	       host + DSI_IPI_HLINE);
	writel(mode->vsync, host + DSI_IPI_VSA);
	writel(mode->vback, host + DSI_IPI_VBP);
	writel(mode->height, host + DSI_IPI_VACT);
	writel(mode->vfront, host + DSI_IPI_VFP);
	writel(mode->width, host + DSI_IPI_PIXELS);

	if (dsi->display_on) {
		/* Low-power DCS short write: exit display-off on the fixed bridge. */
		writel(BIT(24) | (0x29 << 8) | (dsi->channel << 6) | 0x05,
		       host + DSI_CMD_HEADER);
		ret = readl_poll_timeout(host + DSI_CORE_STATUS, val,
					 !(val & DSI_COMMAND_PENDING), 20000);
		if (ret)
			return ret;
		mdelay(120);
	}
	writel(2, host + DSI_VIDEO_CFG); /* Video burst mode */
	return dsi_set_mode(host, DSI_VIDEO_MODE);
}

void rk3588_dsi_disable(struct rk3588_dsi *dsi)
{
	const struct rk3588_dsi_clock *clock = &dsi_clocks[dsi->id];

	if (!dsi->powered)
		return;
	writel(0, dsi->host + DSI_IPI_PIXELS);
	writel(0, dsi->host + DSI_POWER);
	for (unsigned int i = 0; i <= 4; i++)
		clrbits_le32(dsi->phy + DPHY_CLOCK_LANE + i * DPHY_LANE_STRIDE,
			     DPHY_LANE_ENABLE);
	clrbits_le32(dsi->phy + DCPHY_PLL_CON0, DCPHY_PLL_EN);
	reset_pulse(clock->host_sys);
	reset_pulse(clock->host_apb);
	dsi->powered = false;
}
