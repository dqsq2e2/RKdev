// SPDX-License-Identifier: GPL-2.0+
/*
 * Synopsys DesignWare DP boot output.
 * Register programming based on Rockchip's GPL-2.0 DesignWare DP driver.
 * Copyright (c) 2021 Rockchip Electronics Co., Ltd.
 */
#include <linux/bitfield.h>
#include <linux/iopoll.h>
#include <linux/usb/phy-rockchip-usbdp.h>

#include "logicore_dp_dpcd.h"
#include "rk3588-video.h"

#define DP_VERSION			0x0000
#define DP_CCTL				0x0200
#define DP_ENHANCED_FRAMING		BIT(1)
#define DP_SCRAMBLING_DISABLE		BIT(0)
#define DP_RESET			0x0204
#define DP_RESET_VIDEO			BIT(5)
#define DP_RESET_AUX			BIT(4)
#define DP_RESET_PHY			BIT(1)
#define DP_RESET_CONTROLLER		BIT(0)
#define DP_VSAMPLE			0x0300
#define DP_QUAD_PIXEL			(2 << 21)
#define DP_RGB888			(1 << 16)
#define DP_STREAM_ENABLE		BIT(5)
#define DP_VIDEO_POLARITY		0x030c
#define DP_VIDEO_HACTIVE			0x0310
#define DP_VIDEO_VACTIVE			0x0314
#define DP_VIDEO_HSYNC			0x0318
#define DP_VIDEO_VSYNC			0x031c
#define DP_VIDEO_TU			0x0320
#define DP_VIDEO_MSA_START		0x0324
#define DP_VIDEO_MSA_MISC0		0x0328
#define DP_VIDEO_MSA_MISC1		0x032c
#define DP_VIDEO_HBLANK			0x0330
#define DP_PHYIF			0x0a00
#define DP_PHY_POWERDOWN		GENMASK(20, 17)
#define DP_PHY_SSC_DISABLE		BIT(16)
#define DP_PHY_XMIT_ENABLE		GENMASK(11, 8)
#define DP_PHY_LANES			GENMASK(7, 6)
#define DP_PHY_RATE			GENMASK(5, 4)
#define DP_PHY_PATTERN			GENMASK(3, 0)
#define DP_AUX_CMD			0x0b00
#define DP_AUX_STATUS			0x0b04
#define DP_AUX_TIMEOUT			BIT(17)
#define DP_AUX_RX_COUNT			GENMASK(23, 19)
#define DP_AUX_REPLY			GENMASK(7, 4)
#define DP_AUX_DATA			0x0b08
#define DP_IRQ_STATUS			0x0d00
#define DP_IRQ_HPD			BIT(0)
#define DP_IRQ_AUX_REPLY			BIT(1)
#define DP_IRQ_ENABLE			0x0d04
#define DP_HPD_STATUS			0x0d08
#define DP_HPD_STATE			GENMASK(11, 9)
#define DP_HPD_PLUGGED			7
#define DP_HPD_IRQ_ENABLE		0x0d0c
#define DP_HPD_IRQ_ALL			GENMASK(2, 0)

#define AUX_WRITE			0
#define AUX_READ			1
#define AUX_MOT				4
#define AUX_NATIVE			8
#define AUX_DEFER			2
#define AUX_I2C_DEFER			8

#define DP_TRAIN_SCRAMBLING_DISABLE	BIT(5)
#define DP_TRAIN_MAX_SWING		BIT(2)
#define DP_TRAIN_MAX_PREEMPH		BIT(5)
#define DP_TRAIN_CLOCK_OK		BIT(0)
#define DP_TRAIN_EQ_OK			GENMASK(2, 0)
#define DP_TRAIN_ALIGN_OK		BIT(0)

static const u8 link_codes[] = { 0x06, 0x0a, 0x14 };

static int dp_aux(struct rk3588_dp *dp, u8 request, u32 addr, u8 *bytes, unsigned int len)
{
	unsigned int attempt;
	u32 reply, count, val;
	int ret;

	if (!len || len > 16)
		return -EINVAL;
	if (!(request & AUX_READ)) {
		for (unsigned int i = 0; i < len; i += 4) {
			val = 0;
			for (unsigned int j = 0; j < 4 && i + j < len; j++)
				val |= (u32)bytes[i + j] << (j * 8);
			writel(val, dp->regs + DP_AUX_DATA + i);
		}
	}
	for (attempt = 0; attempt < 7; attempt++) {
		writel(DP_IRQ_AUX_REPLY, dp->regs + DP_IRQ_STATUS);
		writel((u32)request << 28 | addr << 8 | (len - 1), dp->regs + DP_AUX_CMD);
		ret = readl_poll_timeout(dp->regs + DP_IRQ_STATUS, val,
					 val & DP_IRQ_AUX_REPLY, 10000);
		if (ret)
			return ret;
		writel(DP_IRQ_AUX_REPLY, dp->regs + DP_IRQ_STATUS);
		val = readl(dp->regs + DP_AUX_STATUS);
		if (val & DP_AUX_TIMEOUT)
			return -ETIMEDOUT;
		reply = FIELD_GET(DP_AUX_REPLY, val);
		if (!reply)
			break;
		if (reply != AUX_DEFER && reply != AUX_I2C_DEFER)
			return -EIO;
		udelay(500);
	}
	if (attempt == 7)
		return -ETIMEDOUT;
	if (!(request & AUX_READ))
		return 0;

	count = FIELD_GET(DP_AUX_RX_COUNT, val);
	if (count != len + 1)
		return -EIO;
	for (unsigned int i = 0; i < len; i += 4) {
		val = readl(dp->regs + DP_AUX_DATA + i);
		for (unsigned int j = 0; j < 4 && i + j < len; j++)
			bytes[i + j] = val >> (j * 8);
	}
	return 0;
}

static int dpcd_read(struct rk3588_dp *dp, u32 addr, u8 *buffer, unsigned int len)
{
	return dp_aux(dp, AUX_NATIVE | AUX_READ, addr, buffer, len);
}

static int dpcd_write(struct rk3588_dp *dp, u32 addr, u8 *buffer, unsigned int len)
{
	return dp_aux(dp, AUX_NATIVE | AUX_WRITE, addr, buffer, len);
}

int rk3588_dp_read_edid(struct rk3588_dp *dp, u8 edid[128], unsigned int offset)
{
	u8 block_start = offset, sum = 0;
	int ret;

	ret = dp_aux(dp, AUX_WRITE | AUX_MOT, 0x50, &block_start, 1);
	if (ret)
		return ret;
	for (unsigned int i = 0; i < 128; i += 16) {
		u8 mot = i < 112 ? AUX_MOT : 0;

		ret = dp_aux(dp, AUX_READ | mot, 0x50, edid + i, 16);
		if (ret)
			return ret;
	}
	for (unsigned int i = 0; i < 128; i++)
		sum += edid[i];
	return sum ? -EBADMSG : 0;
}

int rk3588_dp_find(ofnode vop, struct rk3588_dp *dp)
{
	ofnode node = ofnode_parse_phandle(vop, "u-boot,dp", 0);
	ofnode tcpm;
	int ret;

	if (!ofnode_valid(node) || !ofnode_is_enabled(node))
		return -ENODEV;
	dp->regs = node_regs(node);
	if (dp->regs == (void __iomem *)0xfde50000)
		dp->id = 0;
	else if (dp->regs == (void __iomem *)0xfde60000)
		dp->id = 1;
	else
		return -EINVAL;
	tcpm = ofnode_parse_phandle(node, "u-boot,typec", 0);
	if (!ofnode_valid(tcpm))
		return -EINVAL;
	ret = generic_phy_get_by_index_nodev(node, 0, &dp->phy);
	if (ret) {
		printf("RKdev: DP%u PHY probe failed (%d)\n", dp->id, ret);
		return ret;
	}
	return rkdev_dp_altmode_enter(tcpm, &dp->altmode);
}

int rk3588_dp_prepare(struct rk3588_dp *dp)
{
	const unsigned int reset = CRU_RESET(56, 8 + dp->id);
	const u32 soft_reset = DP_RESET_CONTROLLER | DP_RESET_PHY | DP_RESET_AUX | DP_RESET_VIDEO;
	u32 val;
	u8 power;
	int ret;

	reset_pulse(reset);
	if (readl(dp->regs + DP_VERSION) != 0x3231312a)
		return -ENODEV;
	writel(soft_reset, dp->regs + DP_RESET);
	udelay(20);
	writel(0, dp->regs + DP_RESET);
	writel(0, dp->regs + DP_CCTL);
	writel(DP_HPD_IRQ_ALL, dp->regs + DP_HPD_IRQ_ENABLE);
	writel(DP_IRQ_AUX_REPLY | DP_IRQ_HPD, dp->regs + DP_IRQ_ENABLE);
	ret = rockchip_usbdp_display_enable(&dp->phy, dp->altmode.reverse, dp->altmode.lanes);
	if (ret) {
		printf("RKdev: DP%u USBDP PHY did not start (%d)\n", dp->id, ret);
		return ret;
	}
	dp->powered = true;
	/* AUX accepts transactions after the controller debounces HPD. */
	ret = readl_poll_timeout(dp->regs + DP_HPD_STATUS, val,
				 FIELD_GET(DP_HPD_STATE, val) == DP_HPD_PLUGGED, 220000);
	if (ret) {
		printf("RKdev: DP%u controller HPD low (%#x)\n", dp->id, val);
		return ret;
	}
	ret = dpcd_read(dp, DPCD_REV, dp->dpcd, sizeof(dp->dpcd));
	if (ret) {
		printf("RKdev: DP%u DPCD read failed (%d, AUX cmd %#x, status %#x, IRQ %#x, HPD %#x)\n",
		       dp->id, ret, readl(dp->regs + DP_AUX_CMD), readl(dp->regs + DP_AUX_STATUS),
		       readl(dp->regs + DP_IRQ_STATUS), readl(dp->regs + DP_HPD_STATUS));
		return ret;
	}
	printf("RKdev: DP%u DPCD %x, max rate %x, lanes %x\n", dp->id, dp->dpcd[0],
	       dp->dpcd[1], (unsigned int)(dp->dpcd[2] & GENMASK(4, 0)));
	dp->lanes = min_t(u8, dp->altmode.lanes, dp->dpcd[2] & GENMASK(4, 0));
	if (dp->lanes != 1 && dp->lanes != 2 && dp->lanes != 4)
		return -ENOLINK;
	if (dp->dpcd[0] < 0x11)
		return 0;

	/* DPCD SET_POWER. Wake up displays that were already in a low power state. */
	ret = dpcd_read(dp, 0x600, &power, 1);
	if (ret)
		return ret;
	power = (power & ~GENMASK(2, 0)) | 1;
	ret = dpcd_write(dp, 0x600, &power, 1);
	mdelay(1);
	return ret;
}

static int dp_train_phase(struct rk3588_dp *dp, u8 pattern, u8 drive[4])
{
	u8 training = pattern | DP_TRAIN_SCRAMBLING_DISABLE;
	u8 status[6], required = pattern == 1 ? DP_TRAIN_CLOCK_OK : DP_TRAIN_EQ_OK;
	unsigned int delay = (dp->dpcd[0x0e] & 0x7f) * 4000;
	int ret;

	setbits_le32(dp->regs + DP_CCTL, DP_SCRAMBLING_DISABLE);
	clrsetbits_le32(dp->regs + DP_PHYIF, DP_PHY_PATTERN, pattern);
	ret = dpcd_write(dp, DPCD_TP_SET, &training, 1);
	if (ret)
		return ret;
	delay = delay ? min(delay, 16000U) : pattern == 1 ? 100 : 400;
	for (unsigned int try = 0; try < 5; try++) {
		bool done;

		for (unsigned int lane = 0; lane < dp->lanes; lane++) {
			u8 voltage = drive[lane] & 3, pre = (drive[lane] >> 3) & 3;

			rockchip_usbdp_display_drive(&dp->phy, lane, voltage, pre);
		}
		ret = dpcd_write(dp, DPCD_TRAINING_LANE0_SET, drive, dp->lanes);
		if (ret)
			return ret;
		udelay(delay);
		ret = dpcd_read(dp, DPCD_STATUS_LANE_0_1, status, sizeof(status));
		if (ret)
			return ret;
		done = pattern == 1 || (status[2] & DP_TRAIN_ALIGN_OK);
		for (unsigned int lane = 0; lane < dp->lanes; lane++) {
			unsigned int shift = 4 * (lane % 2);
			u8 lane_status = status[lane / 2] >> shift;
			u8 request = status[4 + lane / 2] >> shift;
			u8 voltage = request & 3, pre = min_t(u8, (request >> 2) & 3, 3 - voltage);

			if ((lane_status & required) != required)
				done = false;
			drive[lane] = voltage | (pre << 3);
			if (voltage == 3 - pre)
				drive[lane] |= DP_TRAIN_MAX_SWING;
			if (pre == 3 - voltage)
				drive[lane] |= DP_TRAIN_MAX_PREEMPH;
		}
		if (done)
			return 0;
	}
	return -ENOLINK;
}

static int dp_train_rate(struct rk3588_dp *dp, unsigned int rate)
{
	bool enhanced = dp->dpcd[2] & BIT(7);
	u8 link[] = { link_codes[rate], dp->lanes | (enhanced ? BIT(7) : 0) };
	u8 coding[] = { 0, 1 }; /* No SSC, 8b/10b encoding. */
	u8 drive[4] = { }, training_off = 0;
	int ret, stop;

	clrsetbits_le32(dp->regs + DP_PHYIF, DP_PHY_POWERDOWN | DP_PHY_XMIT_ENABLE,
		       FIELD_PREP(DP_PHY_POWERDOWN, 3));
	ret = rockchip_usbdp_display_rate(&dp->phy, rate, dp->lanes);
	if (ret)
		return ret;
	clrsetbits_le32(dp->regs + DP_PHYIF, DP_PHY_POWERDOWN | DP_PHY_LANES | DP_PHY_RATE,
		       DP_PHY_SSC_DISABLE | FIELD_PREP(DP_PHY_LANES, dp->lanes / 2) |
		       FIELD_PREP(DP_PHY_RATE, rate));
	setbits_le32(dp->regs + DP_PHYIF,
		     FIELD_PREP(DP_PHY_XMIT_ENABLE, BIT(dp->lanes) - 1));
	clrsetbits_le32(dp->regs + DP_CCTL, DP_ENHANCED_FRAMING,
		       enhanced ? DP_ENHANCED_FRAMING : 0);
	ret = dpcd_write(dp, DPCD_LINK_BW_SET, link, sizeof(link));
	if (ret)
		return ret;
	ret = dpcd_write(dp, DPCD_DOWNSPREAD_CTRL, coding, sizeof(coding));
	if (ret)
		return ret;
	ret = dp_train_phase(dp, 1, drive);
	if (!ret)
		ret = dp_train_phase(dp, rate == 2 && (dp->dpcd[2] & BIT(6)) ? 3 : 2, drive);
	stop = dpcd_write(dp, DPCD_TP_SET, &training_off, 1);
	clrbits_le32(dp->regs + DP_PHYIF, DP_PHY_PATTERN);
	clrbits_le32(dp->regs + DP_CCTL, DP_SCRAMBLING_DISABLE);
	return ret ? ret : stop;
}

int rk3588_dp_train(struct rk3588_dp *dp, const struct rk3588_video_mode *mode)
{
	int ret = -ENOLINK;

	for (int rate = ARRAY_SIZE(link_codes) - 1; rate >= 0; rate--) {
		unsigned int bandwidth = link_codes[rate] * 27000000U * dp->lanes;

		if (link_codes[rate] > dp->dpcd[1] || mode->pixel_hz * 3 > bandwidth)
			continue;
		ret = dp_train_rate(dp, rate);
		if (!ret) {
			dp->rate = link_codes[rate] * 270;
			break;
		}
	}
	return ret;
}

void rk3588_dp_stream(struct rk3588_dp *dp, const struct rk3588_video_mode *mode)
{
	unsigned int hblank = mode->hfront + mode->hsync + mode->hback;
	unsigned int vblank = mode->vfront + mode->vsync + mode->vback;
	unsigned int clock_khz = mode->pixel_hz / 1000;
	unsigned int link_khz = dp->rate * 100;
	unsigned int tu = clock_khz * 3 * 64 / (link_khz / 1000 * dp->lanes);
	unsigned int threshold = 187 * dp->lanes * (link_khz / 4 * 1000 / clock_khz) *
				 DIV_ROUND_UP(tu, 1000) / 1000000;

	if (threshold <= 16 || tu < 10000)
		threshold = 40;
	writel(mode->negative_sync ? 0 : 3, dp->regs + DP_VIDEO_POLARITY);
	writel(mode->width << 16 | hblank << 2, dp->regs + DP_VIDEO_HACTIVE);
	writel(vblank << 16 | mode->height, dp->regs + DP_VIDEO_VACTIVE);
	writel(mode->hsync << 16 | mode->hfront, dp->regs + DP_VIDEO_HSYNC);
	writel(mode->vsync << 16 | mode->vfront, dp->regs + DP_VIDEO_VSYNC);
	writel((threshold >> 6) << 21 | (tu / 100 % 10) << 16 |
	       (threshold & 63) << 7 | tu / 1000, dp->regs + DP_VIDEO_TU);
	writel((mode->vsync + mode->vback) << 16 | (mode->hsync + mode->hback),
	       dp->regs + DP_VIDEO_MSA_START);
	writel(BIT(29), dp->regs + DP_VIDEO_MSA_MISC0); /* RGB, 8 bits per component */
	writel(0, dp->regs + DP_VIDEO_MSA_MISC1);
	writel(BIT(16) | (hblank * (link_khz / 4) / clock_khz),
	       dp->regs + DP_VIDEO_HBLANK);
	writel(DP_QUAD_PIXEL | DP_RGB888 | DP_STREAM_ENABLE, dp->regs + DP_VSAMPLE);
}

void rk3588_dp_disable(struct rk3588_dp *dp)
{
	if (dp->powered) {
		clrbits_le32(dp->regs + DP_VSAMPLE, DP_STREAM_ENABLE);
		clrsetbits_le32(dp->regs + DP_PHYIF, DP_PHY_XMIT_ENABLE | DP_PHY_POWERDOWN,
			       FIELD_PREP(DP_PHY_POWERDOWN, 3));
		writel(0, dp->regs + DP_IRQ_ENABLE);
		rockchip_usbdp_display_disable(&dp->phy);
		dp->powered = false;
	}
	rkdev_dp_altmode_exit(&dp->altmode);
}
