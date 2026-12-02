// SPDX-License-Identifier: GPL-2.0+
/*
 * RK3588 boot framebuffer: a linear XRGB8888 surface shared by HDMI QP on
 * VP0 and an optional fixed DSI2 link on VP2. Based on the Linux sequences
 * (drivers/gpu/drm/{rockchip,bridge/synopsys}, drivers/pmdomain/rockchip and
 * drivers/phy/rockchip).
 *
 * Copyright (c) 2021-2022 Rockchip Electronics Co., Ltd.
 * Copyright (c) 2024 Collabora Ltd.
 */

#include <clk.h>
#include <dm.h>
#include <dm/ofnode.h>
#include <dm/uclass.h>
#include <linux/build_bug.h>
#include <malloc.h>
#include <mapmem.h>
#include <asm/arch-rockchip/cru_rk3588.h>
#include <asm/cache.h>
#include <asm/io.h>
#include <dt-bindings/clock/rockchip,rk3588-cru.h>
#include <asm/gpio.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/iopoll.h>
#include <video.h>
#include "rk3588-hdptx.h"
#include "rk3588-video.h"

/* PMU bus-idle and memory repair controls */
#define PMU_IDLE_REQ		0x10c
#define PMU_IDLE_ACK		0x118
#define PMU_IDLE_STATUS		0x120
#define PMU_PWR_GATE		0x150
#define PMU_MEM_GATE		0x1a4
#define PMU_CHAIN_STATUS	0x1f0
#define PMU_MEM_STATUS		0x1f8
#define PMU_BISR_CON3		0x20c
#define PMU_REPAIR_STATUS	0x290
#define PMU_BISR_STATUS5	0x294
#define PMU_ESMART_REPAIR	BIT(15)

/* VOP2 global, video port and Esmart register offsets */
#define VOP_CFG_DONE		0x000
#define VOP_VERSION		0x004
#define VOP_AUTO_GATING		0x008
#define VOP_IF_EN		0x028
#define VOP_IF_DIV		0x02c
#define VOP_IF_POL		0x030
#define VOP_PD_CTRL		0x034
#define VOP_SYS_STATUS0		0x060
#define VOP_VP_INT_CLR(vp)	(0x0a4 + (vp) * 0x10)
#define VOP_VP_INT_RAW(vp)	(0x0ac + (vp) * 0x10)
#define VOP_OVL_CTRL		0x600
#define VOP_LAYER_SEL		0x604
#define VOP_PORT_SEL		0x608
#define VOP_VP_BG_DELAY(vp)	(0x6e0 + (vp) * 4)
#define VOP_ESMART_DLY		0x6f8
#define VOP_VP_BASE(vp)		(0xc00 + (vp) * 0x100)
#define VP_DSP_CTRL		0x00
#define VP_CLK_CTRL		0x0c
#define VP_DSP_BG		0x2c
#define VP_PRE_SCAN		0x30
#define VP_POST_HACT		0x34
#define VP_POST_VACT		0x38
#define VP_POST_SCALE_CTRL	0x40
#define VP_HTOTAL		0x48
#define VP_HACT			0x4c
#define VP_VTOTAL		0x50
#define VP_VACT			0x54
#define VP_BCSH_CTRL		0x60
#define VOP_ESMART_BASE(win)	(0x1800 + (win) * 0x200)
#define ES_CTRL0		0x00
#define ES_CTRL1		0x04
#define ES_AXI_CTRL		0x08
#define ES_REGION0_CTRL		0x10
#define ES_YRGB_ADDR		0x14
#define ES_VIR			0x1c
#define ES_ACT			0x20
#define ES_DSP			0x24
#define ES_DSP_ST		0x28
#define ES_SCL_CTRL		0x30

#define VOP_GLOBAL_CFG_DONE	BIT(15)
#define VOP_VP_FRAME_START	BIT(0)
#define VOP_VP_HOLD_VALID	BIT(6)
#define VOP_VP_STANDBY		BIT(31)
#define VOP_VP_PRE_DITHER	BIT(16)
#define VOP_ESMART_OFF		BIT(7)
#define VOP_ESMART_STATUS	BIT(15)

/* HDMI QP and HDMI PHY register offsets */
#define QP_TIMER_BASE		0x080
#define QP_CMU_STATUS		0x0b0
#define QP_DDC_SS_SCL		0x0e0
#define QP_DDC_FS_SCL		0x0e4
#define QP_DDC_RESET		0x0ec
#define QP_DDC_CTRL		0x0f4
#define QP_DDC_DATA		0x10c
#define QP_HDCP2_CTRL		0x8e0
#define QP_LINK_CTRL		0x968
#define QP_PKT_CFG1		0xa9c
#define QP_PKT_EN		0xaa8
#define QP_AVI_HDR		0xbe0
#define QP_AVI_DATA		0xbe4
#define QP_INT0_MASK		0x3014
#define QP_INT1_STATUS		0x3020
#define QP_INT1_MASK		0x3024
#define QP_INT1_CLEAR		0x3028
#define QP_DDC_DONE		BIT(0)
#define QP_DDC_NACK		BIT(2)
#define QP_DDC_READ		BIT(2)
#define QP_DISPLAY_CLOCKS	GENMASK(5, 0)
#define QP_DISPLAY_LOCKED	0x15
#define QP_DVI_MODE		BIT(4)
#define QP_AVI_ENABLE		BIT(13)
#define QP_GCP_ENABLE		BIT(3)
#define PHY_PLL_EN		BIT(7)
#define PHY_BIAS_EN		BIT(6)
#define PHY_BG_EN		BIT(5)
#define PHY_LOCK		BIT(3)
#define PHY_CLK_READY		BIT(2)
#define PHY_LANE_READY		BIT(1)

#define RST_VOP_HCLK		CRU_RESET(52, 8)
#define RST_VOP_ACLK		CRU_RESET(52, 9)
#define RST_VOP_DCLK0		CRU_RESET(52, 13)
#define RST_VOP_DCLK2		CRU_RESET(53, 1)

static const struct rk3588_hdmi_reset {
	unsigned int pclk, ref, hpd, bridge;
	unsigned int phy_pclk, phy, ropll, init, common, lane;
} hdmi_reset[] = {
	{ CRU_RESET(60, 11), CRU_RESET(61, 0), CRU_RESET(73, 12), CRU_RESET(52, 14),
	  CRU_RESET(72, 5), CRU_RESET(72, 14), CRU_RESET(72, 12),
	  PMU_RESET(3, 11), PMU_RESET(3, 12), PMU_RESET(3, 13) },
	{ CRU_RESET(61, 2), CRU_RESET(61, 7), CRU_RESET(73, 13), CRU_RESET(52, 15),
	  CRU_RESET(72, 6), CRU_RESET(73, 1), CRU_RESET(72, 15),
	  PMU_RESET(3, 15), PMU_RESET(4, 0), PMU_RESET(4, 1) },
};

static const struct rk3588_video_mode modes[] = {
	{ 148500000, 1920, 88, 44, 148, 1080, 4, 5, 36, 16, false,
	  123, 3, 4, 3, 0, 5, 5, 16 },
	{ 74250000, 1280, 110, 40, 220, 720, 5, 5, 20, 4, false,
	  124, 7, 62, 16, 1, 5, 0, 1 },
	{ 25175000, 640, 16, 96, 48, 480, 10, 2, 33, 1, true,
	  84, 15, 168, 16, 1, 4, 1, 1 },
};

struct rk3588_boot_video {
	void __iomem *vop, *pmu, *grf, *vop_grf, *vo_grf;
	void __iomem *qp, *phy, *phy_grf;
	struct rk3588_dsi dsi;
	struct rk3588_dp dp;
	void *fb;
	unsigned int port, active_vps;
	u32 preferred_vic;
	bool phy_started;
};

static int rk3588_domain_on(void __iomem *pmu, u32 pwr, u32 mem,
			   u32 repair, unsigned int req_reg, u32 req, u32 idle)
{
	u32 val;
	int ret;

	if ((readl(pmu + PMU_REPAIR_STATUS) & repair) != repair) {
		bool mem_on = !(readl(pmu + PMU_MEM_STATUS) & mem);

		hiword(pmu + PMU_PWR_GATE, pwr, 0);
		if (mem_on) {
			ret = readl_poll_timeout(pmu + PMU_CHAIN_STATUS, val,
						 val & mem, 10000);
			if (ret)
				return ret;
			udelay(20);
			hiword(pmu + PMU_MEM_GATE, pwr, pwr);
			ret = readl_poll_timeout(pmu + PMU_MEM_STATUS, val,
						 val & mem, 10000);
			hiword(pmu + PMU_MEM_GATE, pwr, 0);
			if (ret)
				return ret;
			ret = readl_poll_timeout(pmu + PMU_MEM_STATUS, val,
						 !(val & mem), 10000);
			if (ret)
				return ret;
		}
		ret = readl_poll_timeout(pmu + PMU_REPAIR_STATUS, val,
					 val & repair, 10000);
		if (ret)
			return ret;
	}
	hiword(pmu + PMU_IDLE_REQ + req_reg, req, 0);
	ret = readl_poll_timeout(pmu + PMU_IDLE_ACK, val, !(val & idle), 10000);
	if (ret)
		return ret;
	return readl_poll_timeout(pmu + PMU_IDLE_STATUS, val, !(val & idle), 10000);
}

static int rk3588_display_clocks(struct udevice *dev,
				 struct rk3588_boot_video *p, ulong *gpll_rate,
				 bool vo1)
{
	void __iomem *cru = (void __iomem *)CRU_BASE;
	struct clk bus, gpll;
	ulong rate;
	int ret;

	ret = clk_get_by_name(dev, "aclk", &bus);
	if (ret)
		return ret;
	gpll = (struct clk){ .dev = bus.dev, .id = PLL_GPLL };
	rate = clk_get_rate(&gpll);
	if (IS_ERR_VALUE(rate) || !rate)
		return -EINVAL;
	/* ACLK_VOP = GPLL / 2. Keep the HDMI QP reference on GPLL / 4. */
	hiword(cru + RK3588_CLKSEL_CON(110), GENMASK(13, 0), 1);
	hiword(cru + RK3588_CLKSEL_CON(115), BIT(9), 0);
	hiword(cru + RK3588_CLKSEL_CON(128), GENMASK(6, 0), 3);
	*gpll_rate = rate;

	gate_enable(52, GENMASK(3, 0) | BIT(8) | BIT(9) | BIT(13));
	ret = rk3588_domain_on(p->pmu, BIT(1), BIT(25), BIT(16), 0,
			       BIT(13) | BIT(14), BIT(13) | BIT(14));
	if (ret || !vo1)
		return ret;
	gate_enable(59, GENMASK(6, 0) | BIT(9) | BIT(12));
	gate_enable(60, BIT(5) | BIT(6));
	gate_enable(74, BIT(0) | BIT(2));
	return rk3588_domain_on(p->pmu, BIT(3), BIT(27), BIT(18), 4,
			       BIT(0), BIT(16));
}

static int qp_find_sink(struct udevice *video, struct rk3588_boot_video *p)
{
	ofnode node = dev_ofnode(video);

	for (int i = 0; i < 2; i++) {
		ofnode hdmi = ofnode_parse_phandle(node, "u-boot,hdmi", i);
		struct udevice *tx;
		void __iomem *addr;
		unsigned int port;
		u32 val, timeout;

		if (!ofnode_valid(hdmi) || !ofnode_is_enabled(hdmi) ||
		    !ofnode_device_is_compatible(hdmi, "rockchip,rk3588-dw-hdmi-qp"))
			continue;
		addr = node_regs(hdmi);
		if (addr == (void __iomem *)0xfde80000)
			port = 0;
		else if (addr == (void __iomem *)0xfdea0000)
			port = 1;
		else
			continue;

		/* Probe selects the pin mux and turns on any board-level output. */
		if (uclass_get_device_by_ofnode(UCLASS_DISPLAY, hdmi, &tx))
			continue;
		gate_enable(73, BIT(12 + port));
		hiword(p->grf + 0x31c, BIT(12 + port), BIT(12 + port));
		/* The HPD pad is outside VO1 and can be checked headless. */
		timeout = dev_read_bool(tx, "enable-gpios") ||
			  dev_read_bool(tx, "frl-enable-gpios") ? 100000 : 1000;
		if (readl_poll_timeout(p->grf + 0x384, val,
				       val & BIT(port ? 24 : 16), timeout))
			continue;
		p->qp = addr;
		p->port = port;
		p->preferred_vic = dev_read_u32_default(tx, "u-boot,preferred-vic", 0);
		p->phy = phandle_regs(hdmi, "phys");
		p->phy_grf = phandle_regs(ofnode_parse_phandle(hdmi, "phys", 0),
					  "rockchip,grf");
		return p->phy && p->phy_grf ? 0 : -EINVAL;
	}
	return -ENODEV;
}

static void qp_init(struct rk3588_boot_video *p, ulong ref)
{
	const struct rk3588_hdmi_reset *rst = &hdmi_reset[p->port];
	u32 io = BIT(9) | BIT(10) | BIT(11) | BIT(13);
	u32 grant = BIT(p->port ? 12 : 10);
	u32 scl = DIV_ROUND_UP(ref, 200000);

	gate_enable(72, BIT(5 + p->port));
	gate_enable(73, BIT(12 + p->port));
	if (!p->port)
		gate_enable(60, BIT(11) | BIT(15));
	gate_enable(61, p->port ? BIT(2) | BIT(6) | BIT(7) : BIT(0));
	reset_pulse(rst->pclk);
	reset_set(rst->ref, false);
	reset_set(rst->hpd, false);
	hiword(p->vo_grf + (p->port ? 0x18 : 0x0c), io | GENMASK(7, 0), io);
	hiword(p->vo_grf + 0x24, grant, grant);
	hiword(p->grf + 0x308, BIT(13 + p->port * 2), BIT(13 + p->port * 2));

	writel(0, p->qp + QP_INT0_MASK);
	writel(0, p->qp + QP_INT1_MASK);
	writel(ref, p->qp + QP_TIMER_BASE);
	writel(1, p->qp + QP_DDC_RESET);
	writel(scl << 16 | scl, p->qp + QP_DDC_SS_SCL);
	writel(scl << 16 | scl, p->qp + QP_DDC_FS_SCL);
}

static int qp_read_edid(void *context, u8 data[128], unsigned int base)
{
	struct rk3588_boot_video *p = context;
	u32 mask = QP_DDC_NACK | QP_DDC_DONE;
	u32 status;
	unsigned int sum = 0;
	int ret = 0;

	writel(mask, p->qp + QP_INT1_MASK);
	for (unsigned int i = 0; i < 128; i++) {
		u32 cmd = ((base + i) << 12) | (0x50 << 5);

		writel(mask, p->qp + QP_INT1_CLEAR);
		writel(cmd, p->qp + QP_DDC_CTRL);
		writel(cmd | QP_DDC_READ, p->qp + QP_DDC_CTRL);
		ret = readl_poll_timeout(p->qp + QP_INT1_STATUS, status,
					 status & mask, 2000);
		if (ret || (status & QP_DDC_NACK)) {
			writel(1, p->qp + QP_DDC_RESET);
			ret = -EIO;
			break;
		}
		data[i] = readl(p->qp + QP_DDC_DATA);
		sum += data[i];
	}
	writel(0, p->qp + QP_DDC_CTRL);
	writel(mask, p->qp + QP_INT1_CLEAR);
	writel(0, p->qp + QP_INT1_MASK);
	return ret ? ret : (sum & 0xff) ? -EINVAL : 0;
}

static unsigned int edid_modes(const u8 *edid, unsigned int start, unsigned int end)
{
	unsigned int mask = 0;

	for (unsigned int i = start; i + 18 <= end; i += 18) {
		const u8 *d = edid + i;
		u32 hz = ((d[1] << 8) | d[0]) * 10000;
		u16 width = ((d[4] & 0xf0) << 4) | d[2];
		u16 height = ((d[7] & 0xf0) << 4) | d[5];
		u16 hblank = ((d[4] & 0x0f) << 8) | d[3];
		u16 vblank = ((d[7] & 0x0f) << 8) | d[6];

		if (!hz || (d[17] & BIT(7)))
			continue;
		for (unsigned int j = 0; j < ARRAY_SIZE(modes); j++) {
			const struct rk3588_video_mode *m = &modes[j];

			if (hz >= m->pixel_hz - 5000 && hz <= m->pixel_hz + 5000 &&
			    width == m->width && height == m->height &&
			    hblank == m->hfront + m->hsync + m->hback &&
			    vblank == m->vfront + m->vsync + m->vback)
				mask |= BIT(j);
		}
	}
	return mask;
}

static const struct rk3588_video_mode *select_mode(void *context, unsigned int preferred_vic,
			  int (*read_edid)(void *, u8 *, unsigned int), bool *hdmi)
{
	static const u8 header[] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	unsigned int mask = 0;
	u8 data[128];

	if (read_edid(context, data, 0) || memcmp(data, header, sizeof(header)))
		return &modes[1]; /* Use 720p when the sink EDID is unavailable. */
	mask = edid_modes(data, 54, 126);
	if (data[35] & BIT(5))
		mask |= BIT(2); /* Standard 640x480 at 60 Hz. */

	if (data[126] && !read_edid(context, data, 128) && data[0] == 0x02 &&
	    data[2] >= 4 && data[2] <= 127) {
		mask |= edid_modes(data, data[2], 127);
		for (unsigned int i = 4; i < data[2]; ) {
			unsigned int tag = data[i] >> 5, len = data[i] & 0x1f;

			if (i + len + 1 > data[2])
				break;
			if (hdmi && tag == 3 && len >= 3 && data[i + 1] == 0x03 &&
			    data[i + 2] == 0x0c && data[i + 3] == 0)
				*hdmi = true;
			if (tag == 2) {
				for (unsigned int k = 1; k <= len; k++)
					for (unsigned int j = 0; j < ARRAY_SIZE(modes); j++)
						if ((data[i + k] & 0x7f) == modes[j].vic)
							mask |= BIT(j);
			}
			i += len + 1;
		}
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(modes); i++)
		if ((mask & BIT(i)) && modes[i].vic == preferred_vic)
			return &modes[i];
	for (unsigned int i = 0; i < ARRAY_SIZE(modes); i++)
		if (mask & BIT(i))
			return &modes[i];
	return &modes[1];
}

static void phy_write_table(void __iomem *phy, const struct hdptx_reg *table,
			    unsigned int count, unsigned int base)
{
	for (unsigned int i = 0; i < count; i++)
		writel(table[i].value, phy + (base + table[i].reg) * 4);
}

#define PHY_SEQ(phy, table, base) phy_write_table(phy, table, ARRAY_SIZE(table), base)

static int rk3588_hdptx_enable(struct rk3588_boot_video *p, const struct rk3588_video_mode *m)
{
	const struct rk3588_hdmi_reset *rst = &hdmi_reset[p->port];
	void __iomem *phy = p->phy;
	u32 val;
	int ret;

	p->phy_started = true;
	reset_set(rst->phy, false);
	reset_set(rst->ropll, false);
	reset_pulse(rst->phy_pclk);
	reset_set(rst->lane, true);
	reset_set(rst->common, true);
	reset_set(rst->init, true);
	hiword(p->phy_grf, PHY_PLL_EN | PHY_BIAS_EN | PHY_BG_EN | BIT(11), 0);
	PHY_SEQ(phy, common_cmn_init_seq, 0);
	PHY_SEQ(phy, tmds_cmn_init_seq, 0);
	writel(m->mdiv, phy + 0x51 * 4);
	writel(m->mdiv, phy + 0x55 * 4);
	writel(0x11, phy + 0x59 * 4);
	writel(m->sdiv << 4, phy + 0x5a * 4);
	setbits_le32(phy + 0x5e * 4, BIT(6)); /* Fractional SDM enable */
	writel(m->sdm_deno, phy + 0x60 * 4);
	clrsetbits_le32(phy + 0x64 * 4, BIT(3), m->sdm_negative << 3);
	writel(m->sdm_num, phy + 0x65 * 4);
	clrsetbits_le32(phy + 0x69 * 4, GENMASK(2, 0), m->sdc_n);
	writel(m->sdc_num, phy + 0x6c * 4);
	writel(m->sdc_deno, phy + 0x70 * 4);
	writel(m->sdiv << 4 | BIT(0), phy + 0x86 * 4); /* Pixel-clock output, 8 bpc */

	hiword(p->phy_grf, PHY_BIAS_EN | PHY_BG_EN, PHY_BIAS_EN | PHY_BG_EN);
	udelay(15);
	reset_set(rst->init, false);
	udelay(15);
	hiword(p->phy_grf, PHY_PLL_EN, PHY_PLL_EN);
	udelay(15);
	reset_set(rst->common, false);
	ret = readl_poll_timeout(p->phy_grf + 0x80, val, val & PHY_CLK_READY, 1000);
	if (ret)
		return ret;
	PHY_SEQ(phy, common_sb_init_seq, 0);
	writel(0x06, phy + 0x200 * 4); /* TMDS mode */
	PHY_SEQ(phy, tmds_lntop_lowbr_seq, 0);
	writel(0x07, phy + 0x206 * 4);
	for (unsigned int i = 3; i <= 6; i++) {
		PHY_SEQ(phy, common_lane_init_seq, i * 0x100);
		PHY_SEQ(phy, tmds_lane_init_seq, i * 0x100);
	}
	writel(0x0a, phy + 0x61e * 4); /* Clock-lane skew adjustment */
	reset_set(rst->lane, false);
	writel(0x0f, phy + 0x207 * 4);
	return readl_poll_timeout(p->phy_grf + 0x80, val,
				  (val & (PHY_LOCK | PHY_LANE_READY)) ==
				  (PHY_LOCK | PHY_LANE_READY), 5000);
}

static int qp_enable_video(struct rk3588_boot_video *p, const struct rk3588_video_mode *m,
			   bool hdmi)
{
	u8 aspect = (m->width == 640 ? 0x10 : 0x20) | 0x08;
	u8 checksum = -(0x82 + 2 + 13 + 0x10 + aspect + 0x08 + m->vic);
	u32 val;
	int ret;

	/* Packet scheduler registers are inaccessible without the video clocks. */
	ret = readl_poll_timeout(p->qp + QP_CMU_STATUS, val,
				 (val & QP_DISPLAY_CLOCKS) == QP_DISPLAY_LOCKED, 50000);
	if (ret)
		return ret;
	setbits_le32(p->qp + QP_HDCP2_CTRL, BIT(0)); /* Unencrypted boot output */
	writel(hdmi ? 0 : QP_DVI_MODE, p->qp + QP_LINK_CTRL);
	if (!hdmi)
		return 0;

	/* AVI: RGB full range, active picture matches the coded aspect ratio. */
	writel(2 << 8 | 13 << 16, p->qp + QP_AVI_HDR);
	writel(checksum | 0x10 << 8 | aspect << 16 | 0x08 << 24, p->qp + QP_AVI_DATA);
	writel(m->vic, p->qp + QP_AVI_DATA + 4);
	writel(0, p->qp + QP_AVI_DATA + 8);
	writel(0, p->qp + QP_AVI_DATA + 12);
	clrbits_le32(p->qp + QP_PKT_CFG1, BIT(12));
	writel(QP_AVI_ENABLE | QP_GCP_ENABLE, p->qp + QP_PKT_EN);
	return 0;
}

static void vop_commit(struct rk3588_boot_video *p, unsigned int vp)
{
	writel(VOP_GLOBAL_CFG_DONE | BIT(16 + vp) | BIT(vp), p->vop + VOP_CFG_DONE);
}

static int vop_esmart_on(struct rk3588_boot_video *p)
{
	u32 val;

	clrbits_le32(p->vop + VOP_PD_CTRL, VOP_ESMART_OFF);
	/* With memory repair enabled, the PMU owns the power status. */
	if (readl(p->pmu + PMU_BISR_CON3) & PMU_ESMART_REPAIR)
		return readl_poll_timeout(p->pmu + PMU_BISR_STATUS5, val,
					  val & PMU_ESMART_REPAIR, 50000);
	return readl_poll_timeout(p->vop + VOP_SYS_STATUS0, val,
				  !(val & VOP_ESMART_STATUS), 50000);
}

static void vop_hdmi_route(struct rk3588_boot_video *p, const struct rk3588_video_mode *mode)
{
	u32 pol = 5 + p->port * 2;

	/* DCLK_VOP0 mux inputs 1 and 2 are the HDMI0/1 PHY pixel clocks. */
	hiword((void __iomem *)CRU_BASE + RK3588_CLKSEL_CON(112),
	       GENMASK(8, 7), (p->port + 1) << 7);
	reset_pulse(RST_VOP_DCLK0);
	reset_pulse(hdmi_reset[p->port].bridge);

	writel(2, p->vop + VOP_VP_BASE(0) + VP_CLK_CTRL); /* VP core = pixel clock / 4 */
	setbits_le32(p->vop + VOP_IF_EN, BIT(3 + p->port * 2));
	writel(6 << (16 + p->port * 4), p->vop + VOP_IF_DIV);
	hiword(p->vop_grf + 8, BIT(1 + p->port * 3), BIT(1 + p->port * 3));
	hiword(p->vo_grf, 3 << pol, mode->negative_sync ? 3 << pol : 0);
}

static int vop_dsi_clock(const struct rk3588_video_mode *mode, ulong gpll)
{
	unsigned int div = gpll / mode->pixel_hz;

	if (!div || div > 32 || gpll != div * mode->pixel_hz)
		return -EINVAL;

	/* DCLK_VOP2 is sourced by GPLL. Both VOP2 core and IPI divide by four. */
	hiword((void __iomem *)CRU_BASE + RK3588_CLKSEL_CON(112),
	       GENMASK(12, 11) | GENMASK(6, 0), div - 1);
	gate_enable(52, BIT(5) | BIT(12));
	gate_enable(53, BIT(1));
	reset_pulse(RST_VOP_DCLK2);
	return 0;
}

static void vop_dsi_route(struct rk3588_boot_video *p)
{
	/* Both DSI muxes select VP2 with a zero-valued selector. */
	writel(2 | (2 << 2), p->vop + VOP_VP_BASE(2) + VP_CLK_CTRL);
	setbits_le32(p->vop + VOP_IF_EN, BIT(6 + p->dsi.id));
}

#if IS_ENABLED(CONFIG_VIDEO_ROCKCHIP_RK3588_DP)
static int boot_dp_clocks(struct rk3588_boot_video *p, unsigned int id, ulong gpll)
{
	void __iomem *cru = (void __iomem *)CRU_BASE;
	unsigned int div = DIV_ROUND_UP(gpll, 16000000);

	if (!div || div > 256)
		return -EINVAL;
	/* AUX is sourced from GPLL. VP2 pixel-rate changes must keep that PLL steady. */
	hiword(cru + RK3588_CLKSEL_CON(117), 0xff << (id * 8), (div - 1) << (id * 8));
	gate_enable(55, GENMASK(5, 0) | BIT(10));
	gate_enable(56, BIT(2 + id) | BIT(4 + id) | BIT(8 + id));
	gate_enable(72, BIT(2 + id * 2));
	gate_enable(2, BIT(id ? 15 : 8));
	hiword(cru + RK3588_PMU_CLKSEL_CON(14), GENMASK(8, 0), 0); /* 24 MHz PHY refclk */
	hiword(cru + RK3588_PMU_CLKGATE_CON(4), BIT(3), 0);
	return rk3588_domain_on(p->pmu, BIT(2), BIT(26), BIT(17), 0, BIT(15), BIT(15));
}

static int vop_dp_clock(struct udevice *dev, const struct rk3588_video_mode *mode, ulong gpll)
{
	void __iomem *sel = (void __iomem *)CRU_BASE + RK3588_CLKSEL_CON(112);
	unsigned int div = gpll / mode->pixel_hz;

	if (div && div <= 32 && gpll == div * mode->pixel_hz)
		return vop_dsi_clock(mode, gpll);
	else {
		struct clk pixel, v0pll;
		ulong actual;
		int ret = clk_get_by_name(dev, "dclk_vp2", &pixel);

		if (ret)
			return ret;
		hiword(sel, DCLK2_VOP_SEL_MASK | DCLK2_VOP_SRC_SEL_MASK,
		       DCLK_VOP_SRC_SEL_V0PLL << DCLK2_VOP_SRC_SEL_SHIFT);
		v0pll = (struct clk){ .dev = pixel.dev, .id = PLL_V0PLL };
		div = DIV_ROUND_UP(600000000U, mode->pixel_hz);
		actual = clk_set_rate(&v0pll, mode->pixel_hz * div);
		if (IS_ERR_VALUE(actual))
			return (int)actual;
		hiword(sel, DCLK2_VOP_SRC_DIV_MASK, div - 1);
		actual = clk_get_rate(&pixel);
		if (actual < mode->pixel_hz - 50000 || actual > mode->pixel_hz + 50000)
			return -ERANGE;
		gate_enable(52, BIT(5) | BIT(12));
		gate_enable(53, BIT(1));
		reset_pulse(RST_VOP_DCLK2);
		return 0;
	}
}

static int dp_read_edid(void *context, u8 *edid, unsigned int offset)
{
	return rk3588_dp_read_edid(context, edid, offset);
}

static void vop_dp_route(struct rk3588_boot_video *p, const struct rk3588_video_mode *mode)
{
	unsigned int mux = 12 + p->dp.id * 2, pol = 8 + p->dp.id * 4;

	writel(2 | (2 << 2), p->vop + VOP_VP_BASE(2) + VP_CLK_CTRL);
	clrsetbits_le32(p->vop + VOP_IF_EN, 3 << mux, 2 << mux | BIT(p->dp.id));
	clrsetbits_le32(p->vop + VOP_IF_POL, 7 << pol,
		       mode->negative_sync ? 0 : 3 << pol);
}

static const struct rk3588_video_mode *dp_output_prepare(struct udevice *dev,
						struct rk3588_boot_video *p, ulong gpll)
{
	const struct rk3588_video_mode *mode;
	int ret = rk3588_dp_find(dev_ofnode(dev), &p->dp);

	if (!ret) {
		ret = boot_dp_clocks(p, p->dp.id, gpll);
		if (ret)
			printf("RKdev: DP%u clock and power setup failed (%d)\n", p->dp.id, ret);
	}
	if (!ret)
		ret = rk3588_dp_prepare(&p->dp);
	if (!ret) {
		mode = select_mode(&p->dp, 0, dp_read_edid, NULL);
		ret = vop_dp_clock(dev, mode, gpll);
		if (!ret) {
			ret = rk3588_dp_train(&p->dp, mode);
			if (ret)
				printf("RKdev: DP%u link training failed (%d)\n", p->dp.id, ret);
		}
		if (!ret)
			return mode;
	}
	if (ret != -ENOTCONN && ret != -ENODEV)
		printf("RKdev: USB-C DP did not start (%d)\n", ret);
	rk3588_dp_disable(&p->dp);
	return NULL;
}
#endif

static int vop_init(struct rk3588_boot_video *p, bool hdmi, bool dsi)
{
	reset_pulse(RST_VOP_HCLK);
	reset_pulse(RST_VOP_ACLK);
	if (readl(p->vop + VOP_VERSION) != 0x40176786)
		return -ENODEV;
	writel(0, p->vop + VOP_IF_EN);
	writel(0, p->vop + VOP_IF_DIV);
	writel(BIT(28), p->vop + VOP_IF_POL); /* Apply the interface mux immediately. */
	writel(0, p->vop + VOP_OVL_CTRL); /* RGB layer mixer */
	writel(VOP_GLOBAL_CFG_DONE, p->vop + VOP_CFG_DONE);
	clrbits_le32(p->vop + VOP_AUTO_GATING, BIT(31));

	/* Assign one Esmart layer to each output. Both read the same framebuffer. */
	if (dsi) {
		writel(hdmi ? 0x16543072 : 0x26543017, p->vop + VOP_LAYER_SEL);
		writel(BIT(31) | (hdmi ? 0x7180 : 0x7088), p->vop + VOP_PORT_SEL);
	} else {
		writel(0x76543012, p->vop + VOP_LAYER_SEL);
		writel(0x7880, p->vop + VOP_PORT_SEL);
	}
	return vop_esmart_on(p);
}

static int vop_enable(struct rk3588_boot_video *p, unsigned int vp, unsigned int es,
		      const struct rk3588_video_mode *m, const struct rk3588_video_mode *fb_mode,
		      ulong framebuffer, bool dsi)
{
	void __iomem *port = p->vop + VOP_VP_BASE(vp);
	void __iomem *window = p->vop + VOP_ESMART_BASE(es);
	u16 hstart = m->hsync + m->hback, vstart = m->vsync + m->vback;
	u16 htotal = hstart + m->width + m->hfront, vtotal = vstart + m->height + m->vfront;
	u32 size = (fb_mode->height - 1) << 16 | (fb_mode->width - 1);
	u32 hact = hstart << 16 | (hstart + m->width);
	u32 vact = vstart << 16 | (vstart + m->height);
	u32 x = (m->width - fb_mode->width) / 2, y = (m->height - fb_mode->height) / 2;
	u32 bg_delay = vp == 0 ? 54 : 52;
	u32 val;

	writel(VOP_VP_STANDBY, port + VP_DSP_CTRL);
	clrsetbits_le32(p->vop + VOP_ESMART_DLY, 0xffU << (es * 8), 23U << (es * 8));
	writel(bg_delay << 24, p->vop + VOP_VP_BG_DELAY(vp));
	writel((bg_delay + (m->width >> 1) - 1) << 16 | m->hsync, port + VP_PRE_SCAN);
	writel(0, port + VP_DSP_BG);
	writel(0, port + VP_BCSH_CTRL);
	writel(htotal << 16 | m->hsync, port + VP_HTOTAL);
	writel(vtotal << 16 | m->vsync, port + VP_VTOTAL);
	writel(hact, port + VP_HACT);
	writel(vact, port + VP_VACT);
	writel(hact, port + VP_POST_HACT);
	writel(vact, port + VP_POST_VACT);
	writel(0, port + VP_POST_SCALE_CTRL);

	/* Center the shared surface when the HDMI sink selects a smaller mode. */
	writel(y << 16 | x, window + ES_DSP_ST);
	writel(size, window + ES_ACT);
	writel(size, window + ES_DSP);
	writel(framebuffer, window + ES_YRGB_ADDR);
	writel(fb_mode->width, window + ES_VIR); /* RGB stride, in words */
	writel(0, window + ES_CTRL0);
	writel(es == 0 ? (0xa << 4 | 0xb << 12) : (0xc << 4 | 0xd << 12),
	       window + ES_CTRL1);
	writel(es == 0 ? 0 : BIT(1), window + ES_AXI_CTRL);
	writel(0, window + ES_SCL_CTRL);
	writel(BIT(0), window + ES_REGION0_CTRL); /* Region enabled, XRGB8888 */
	vop_commit(p, vp);
	writel(BIT(16) | VOP_VP_FRAME_START, p->vop + VOP_VP_INT_CLR(vp));
	p->active_vps |= BIT(vp);
	/* AAAA packing for HDMI/DP, P888 with pre-dither for DSI. */
	writel(dsi ? VOP_VP_PRE_DITHER : 15, port + VP_DSP_CTRL);
	vop_commit(p, vp);
	return readl_poll_timeout(p->vop + VOP_VP_INT_RAW(vp), val,
				  val & VOP_VP_FRAME_START, 50000);
}

static void vop_stop(struct rk3588_boot_video *p, unsigned int vp, unsigned int es)
{
	u32 val;

	if (!(p->active_vps & BIT(vp)))
		return;
	/* Retire the plane at a frame boundary, then stop the port. */
	writel(0, p->vop + VOP_ESMART_BASE(es) + ES_REGION0_CTRL);
	vop_commit(p, vp);
	readl_poll_timeout(p->vop + VOP_CFG_DONE, val, !(val & BIT(vp)), 50000);
	writel(VOP_VP_HOLD_VALID << 16 | VOP_VP_HOLD_VALID,
	       p->vop + VOP_VP_INT_CLR(vp));
	writel(VOP_VP_STANDBY, p->vop + VOP_VP_BASE(vp) + VP_DSP_CTRL);
	/* Gating ACLK before DSP_HOLD_VALID can stall the memory bus. */
	if (readl_poll_timeout(p->vop + VOP_VP_INT_RAW(vp), val,
			       val & VOP_VP_HOLD_VALID, 50000))
		printf("RKdev: VP%u display standby timed out\n", vp);
	p->active_vps &= ~BIT(vp);
}

static void hdmi_disable(struct rk3588_boot_video *p)
{
	const struct rk3588_hdmi_reset *rst = &hdmi_reset[p->port];
	void __iomem *cru = (void __iomem *)CRU_BASE;

	if (!p->phy_started)
		return;
	vop_stop(p, 0, 0);
	clrbits_le32(p->vop + VOP_IF_EN, BIT(3 + p->port * 2));
	reset_pulse(rst->bridge);
	reset_pulse(RST_VOP_DCLK0);
	/* Reparent the port before removing its PHY pixel clock. */
	gate_enable(52, BIT(10));
	hiword(cru + RK3588_CLKSEL_CON(112), GENMASK(8, 7), 0);
	reset_pulse(rst->pclk);
	writel(0, p->phy + 0x207 * 4);
	reset_set(rst->lane, true);
	reset_set(rst->common, true);
	reset_set(rst->init, true);
	hiword(p->phy_grf, PHY_PLL_EN | PHY_BIAS_EN | PHY_BG_EN, 0);
	p->phy_started = false;
}

static void dsi_disable(struct rk3588_boot_video *p)
{
	if (!p->dsi.powered)
		return;
	vop_stop(p, 2, 3);
	clrbits_le32(p->vop + VOP_IF_EN, BIT(6 + p->dsi.id));
	reset_pulse(RST_VOP_DCLK2);
	rk3588_dsi_disable(&p->dsi);
}

static int rk3588_video_remove(struct udevice *dev)
{
	struct rk3588_boot_video *p = dev_get_priv(dev);
	struct video_uc_plat *uc = dev_get_uclass_plat(dev);
	bool scanout = p->active_vps;

#if IS_ENABLED(CONFIG_VIDEO_ROCKCHIP_RK3588_DP)
	if (p->dp.powered) {
		vop_stop(p, 2, 3);
		clrbits_le32(p->vop + VOP_IF_EN, BIT(p->dp.id));
		rk3588_dp_disable(&p->dp);
		reset_pulse(RST_VOP_DCLK2);
	}
#endif
	dsi_disable(p);
	hdmi_disable(p);
	if (scanout) {
		reset_pulse(RST_VOP_ACLK);
		reset_pulse(RST_VOP_HCLK);
	}
	free(p->fb);
	p->fb = NULL;
	uc->base = 0;
	uc->size = 0;
	return 0;
}

static int rk3588_video_probe(struct udevice *dev)
{
	struct rk3588_boot_video *p = dev_get_priv(dev);
	struct video_uc_plat *uc = dev_get_uclass_plat(dev);
	struct video_priv *video = dev_get_uclass_priv(dev);
	const struct rk3588_video_mode *mode, *hdmi_mode = NULL, *dp_mode = NULL;
	ofnode node = dev_ofnode(dev);
	bool hdmi, dsi, dp, hdmi_packets = false;
	ulong gpll, base, size;
	int ret;

	dp = IS_ENABLED(CONFIG_VIDEO_ROCKCHIP_RK3588_DP) && dev_read_prop(dev, "u-boot,dp", NULL);
	if (!dp && !dev_read_prop(dev, "u-boot,hdmi", NULL) &&
	    !dev_read_prop(dev, "u-boot,dsi", NULL))
		return -ENODEV;
	p->vop = dev_read_addr_ptr(dev);
	p->pmu = phandle_regs(node, "rockchip,pmu");
	p->grf = phandle_regs(node, "rockchip,grf");
	p->vop_grf = phandle_regs(node, "rockchip,vop-grf");
	p->vo_grf = phandle_regs(node, "rockchip,vo1-grf");
	if (!p->vop || !p->pmu || !p->grf || !p->vop_grf)
		return -EINVAL;

	hdmi = !qp_find_sink(dev, p);
	ret = rk3588_dsi_find(node, &p->dsi);
	dsi = !ret;
	if (ret && ret != -ENODEV)
		printf("RKdev: invalid DSI boot output (%d)\n", ret);
	if (!hdmi && !dsi && !dp)
		return -ENODEV;
	if ((hdmi || dsi) && !p->vo_grf)
		return -EINVAL;
	ret = rk3588_display_clocks(dev, p, &gpll, hdmi || dsi);
	if (ret) {
		printf("RKdev: boot display clocks unavailable (%d)\n", ret);
		return ret;
	}
	if (hdmi) {
		qp_init(p, gpll / 4);
		hdmi_mode = select_mode(p, p->preferred_vic, qp_read_edid, &hdmi_packets);
	}
#if IS_ENABLED(CONFIG_VIDEO_ROCKCHIP_RK3588_DP)
	/* DSI and DP both use VP2. Prefer the attached DP sink. */
	if (dp)
		dp_mode = dp_output_prepare(dev, p, gpll);
#endif
	if (dp_mode)
		dsi = false;
	mode = dsi ? &p->dsi.mode : dp_mode;
	if (hdmi_mode && (!mode || (hdmi_mode->width <= mode->width &&
				    hdmi_mode->height <= mode->height)))
		mode = hdmi_mode;
	if (!mode)
		return -ENODEV;

	size = (ulong)mode->width * mode->height * 4;
	p->fb = memalign(4096, size);
	if (!p->fb) {
		ret = -ENOMEM;
		goto err_fb;
	}
	base = map_to_sysmem(p->fb);
	if (base > U32_MAX - (size - 1)) {
		ret = -ERANGE;
		goto err_fb;
	}
	memset(p->fb, 0, size);
	flush_dcache_range((ulong)p->fb, ALIGN((ulong)p->fb + size, ARCH_DMA_MINALIGN));

	ret = vop_init(p, hdmi, dsi || dp_mode);
	if (ret)
		goto err_fb;

	if (hdmi) {
		ret = rk3588_hdptx_enable(p, hdmi_mode);
		if (!ret) {
			vop_hdmi_route(p, hdmi_mode);
			ret = vop_enable(p, 0, 0, hdmi_mode, mode, base, false);
		}
		if (!ret)
			ret = qp_enable_video(p, hdmi_mode, hdmi_packets);
		if (ret) {
			printf("RKdev: HDMI%u output did not start (%d)\n", p->port, ret);
			hdmi_disable(p);
		} else {
			printf("RKdev: HDMI%u %ux%u @ 60 Hz\n", p->port,
			       hdmi_mode->width, hdmi_mode->height);
		}
	}
#if IS_ENABLED(CONFIG_VIDEO_ROCKCHIP_RK3588_DP)
	if (dp_mode) {
		vop_dp_route(p, dp_mode);
		ret = vop_enable(p, 2, 3, dp_mode, mode, base, false);
		if (ret) {
			printf("RKdev: DP%u video port did not start (%d)\n", p->dp.id, ret);
			vop_stop(p, 2, 3);
			clrbits_le32(p->vop + VOP_IF_EN, BIT(p->dp.id));
			rk3588_dp_disable(&p->dp);
		} else {
			rk3588_dp_stream(&p->dp, dp_mode);
			printf("RKdev: DP%u %ux%u @ 60 Hz, %u lanes at %u Mbps\n", p->dp.id,
			       dp_mode->width, dp_mode->height, p->dp.lanes, p->dp.rate);
		}
	}
#endif
	if (dsi) {
		ret = vop_dsi_clock(&p->dsi.mode, gpll);
		if (!ret)
			ret = rk3588_dsi_enable(&p->dsi, gpll);
		if (!ret) {
			vop_dsi_route(p);
			ret = vop_enable(p, 2, 3, &p->dsi.mode, mode, base, true);
		}
		if (ret) {
			printf("RKdev: DSI%u output did not start (%d)\n", p->dsi.id, ret);
			dsi_disable(p);
		} else {
			printf("RKdev: DSI%u %ux%u @ 60 Hz\n", p->dsi.id,
			       p->dsi.mode.width, p->dsi.mode.height);
		}
	}
	if (!p->active_vps)
		goto err_fb;

	uc->base = base;
	uc->size = size;
	video->xsize = mode->width;
	video->ysize = mode->height;
	video->bpix = VIDEO_BPP32;
	video->format = VIDEO_X8R8G8B8;
	video_set_flush_dcache(dev, true);
	return 0;

err_fb:
	rk3588_video_remove(dev);
	return ret;
}

static int rk3588_video_bind(struct udevice *dev)
{
	struct video_uc_plat *uc = dev_get_uclass_plat(dev);

	/* The optional display allocates its buffer when probed, after relocation. */
	uc->hide_logo = true;
	return 0;
}

static const struct udevice_id rk3588_video_ids[] = {
	{ .compatible = "rockchip,rk3588-vop" },
	{ }
};

U_BOOT_DRIVER(rkdev_rk3588_video) = {
	.name = "rkdev_rk3588_video",
	.id = UCLASS_VIDEO,
	.of_match = rk3588_video_ids,
	.bind = rk3588_video_bind,
	.probe = rk3588_video_probe,
	.remove = rk3588_video_remove,
	.priv_auto = sizeof(struct rk3588_boot_video),
	.flags = DM_FLAG_OS_PREPARE,
};

static const struct udevice_id rk3588_qp_ids[] = {
	{ .compatible = "rockchip,rk3588-dw-hdmi-qp" },
	{ }
};

static int rk3588_qp_probe(struct udevice *dev)
{
	struct gpio_desc *gpio;

	if (dev_read_bool(dev, "enable-gpios"))
		gpio = devm_gpiod_get(dev, "enable", GPIOD_IS_OUT | GPIOD_IS_OUT_ACTIVE);
	else if (dev_read_bool(dev, "frl-enable-gpios"))
		/* This driver sends TMDS only; leave the FRL selector inactive. */
		gpio = devm_gpiod_get(dev, "frl-enable", GPIOD_IS_OUT);
	else
		return 0;

	return PTR_ERR_OR_ZERO(gpio);
}

U_BOOT_DRIVER(rkdev_rk3588_qp) = {
	.name = "rkdev_rk3588_qp",
	.id = UCLASS_DISPLAY,
	.of_match = rk3588_qp_ids,
	.probe = rk3588_qp_probe,
};
