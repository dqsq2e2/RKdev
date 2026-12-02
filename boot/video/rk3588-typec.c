// SPDX-License-Identifier: GPL-2.0+
/* USB PD DisplayPort Alt Mode for the boot framebuffer. */
#include <dm/uclass.h>
#include <linux/bitfield.h>
#include <time.h>
#include <usb/tcpm.h>

#include "rk3588-video.h"

#define USB_SID			0xff00
#define DP_SID			0xff01
#define SVDM_STRUCTURED		BIT(15)
#define SVDM_VERSION		GENMASK(14, 13)
#define SVDM_MODE		GENMASK(10, 8)
#define SVDM_TYPE		GENMASK(7, 6)
#define SVDM_COMMAND		GENMASK(4, 0)
#define SVDM_MATCH		(GENMASK(31, 15) | SVDM_MODE | SVDM_COMMAND)
#define SVDM_ACK		1
#define SVDM_BUSY		3

#define DISCOVER_IDENTITY	1
#define DISCOVER_SVIDS		2
#define DISCOVER_MODES		3
#define ENTER_MODE		4
#define EXIT_MODE		5
#define ATTENTION		6
#define DP_STATUS		16
#define DP_CONFIGURE		17

#define DP_CAP_UFP_D		BIT(0)
#define DP_CAP_RECEPTACLE	BIT(6)
#define DP_CAP_DFP_PINS		GENMASK(15, 8)
#define DP_CAP_UFP_PINS		GENMASK(23, 16)
#define DP_PIN_C		BIT(2)
#define DP_PIN_D		BIT(3)
#define DP_PIN_E		BIT(4)
#define DP_STATUS_DFP_D		BIT(0)
#define DP_STATUS_MULTI_FUNC	BIT(4)
#define DP_STATUS_EXIT		BIT(6)
#define DP_STATUS_HPD		BIT(7)
#define DP_CONFIG_UFP_D		BIT(1)
#define DP_CONFIG_SIGNAL_DP	BIT(2)

static void altmode_receive(void *context, const struct pd_message *msg)
{
	struct rkdev_dp_altmode *alt = context;
	unsigned int count = pd_header_cnt_le(msg->header);
	u32 header = le32_to_cpu(msg->payload[0]);

	if (!(header & SVDM_STRUCTURED))
		return;
	if ((header & SVDM_MATCH) ==
	    (((u32)DP_SID << 16) | SVDM_STRUCTURED | (alt->mode << 8) | ATTENTION)) {
		if (alt->mode && count >= 2)
			alt->status = le32_to_cpu(msg->payload[1]);
		return;
	}
	if (!(header & SVDM_TYPE) || (header & SVDM_MATCH) != alt->expected)
		return;
	for (unsigned int i = 0; i < count; i++)
		alt->response[i] = le32_to_cpu(msg->payload[i]);
	alt->count = count;
}

static int altmode_command(struct rkdev_dp_altmode *alt, u16 svid, u8 mode,
			   u8 command, const u32 *payload)
{
	u32 vdo[2] = { (u32)svid << 16 | SVDM_STRUCTURED | (mode << 8) | command,
		       payload ? *payload : 0 };
	int ret;

	alt->expected = vdo[0];
	vdo[0] |= FIELD_PREP(SVDM_VERSION, alt->version);
	for (unsigned int retry = 0; retry < 3; retry++) {
		ulong start;
		u32 response;

		alt->count = 0;
		ret = tcpm_pd_vdm_send(alt->tcpm, vdo, payload ? 2 : 1);
		if (ret)
			return ret;
		start = get_timer(0);
		while (!alt->count && get_timer(start) < 60) {
			tcpm_pd_poll(alt->tcpm);
			udelay(500);
		}
		if (!alt->count)
			return -ETIMEDOUT;
		response = FIELD_GET(SVDM_TYPE, alt->response[0]);
		if (response == SVDM_ACK) {
			alt->version = min_t(u8, alt->version,
					     FIELD_GET(SVDM_VERSION, alt->response[0]));
			return 0;
		}
		if (response != SVDM_BUSY)
			return -EOPNOTSUPP;
		mdelay(50);
	}
	return -EBUSY;
}

static int altmode_find_svid(struct rkdev_dp_altmode *alt)
{
	int ret;

	ret = altmode_command(alt, USB_SID, 0, DISCOVER_IDENTITY, NULL);
	if (ret)
		return ret;
	for (unsigned int page = 0; page < 4; page++) {
		ret = altmode_command(alt, USB_SID, 0, DISCOVER_SVIDS, NULL);
		if (ret)
			return ret;
		for (unsigned int i = 1; i < alt->count; i++) {
			u16 first = alt->response[i] >> 16, second = alt->response[i];

			if (first == DP_SID || second == DP_SID)
				return 0;
			if (!first || !second)
				return -ENODEV;
		}
		if (alt->count < ARRAY_SIZE(alt->response))
			break;
	}
	return -ENODEV;
}

static unsigned int altmode_local_pins(ofnode tcpc)
{
	ofnode connector = ofnode_find_subnode(tcpc, "connector");
	ofnode modes, mode;
	u16 svid;
	u32 vdo;

	if (!ofnode_valid(connector))
		return 0;
	modes = ofnode_find_subnode(connector, "altmodes");
	if (!ofnode_valid(modes))
		return 0;

	ofnode_for_each_subnode(mode, modes) {
		if (!ofnode_read_u16(mode, "svid", &svid) && svid == DP_SID &&
		    !ofnode_read_u32(mode, "vdo", &vdo))
			return FIELD_GET(DP_CAP_DFP_PINS, vdo);
	}
	return 0;
}

int rkdev_dp_altmode_enter(ofnode node, struct rkdev_dp_altmode *alt)
{
	unsigned int local_pins = altmode_local_pins(node), pins = 0;
	u32 peer, status = DP_STATUS_DFP_D, config, pin;
	unsigned int mode;
	ulong start;
	int ret;

	if (!local_pins)
		return -EINVAL;
	ret = uclass_get_device_by_ofnode(UCLASS_TCPM, node, &alt->tcpm);
	if (ret) {
		printf("RKdev: USB-C controller probe failed (%d)\n", ret);
		return ret;
	}
	start = get_timer(0);
	do {
		tcpm_pd_poll(alt->tcpm);
		if (tcpm_pd_ready(alt->tcpm) && tcpm_get_data_role(alt->tcpm) == TYPEC_HOST)
			break;
		udelay(1000);
	} while (get_timer(start) < 1000);
	if (!tcpm_pd_ready(alt->tcpm) || tcpm_get_data_role(alt->tcpm) != TYPEC_HOST) {
		printf("RKdev: USB-C PD %s, ready %d, data role %d, CC orientation %d\n",
		       tcpm_get_state(alt->tcpm), tcpm_pd_ready(alt->tcpm), tcpm_get_data_role(alt->tcpm),
		       tcpm_get_orientation(alt->tcpm));
		return -ENOTCONN;
	}

	alt->reverse = tcpm_get_orientation(alt->tcpm) == TYPEC_ORIENTATION_REVERSE;
	alt->version = tcpm_get_pd_rev(alt->tcpm) >= PD_REV30 ? 1 : 0;
	tcpm_pd_vdm_listen(alt->tcpm, altmode_receive, alt);
	ret = altmode_find_svid(alt);
	if (ret)
		goto fail;
	ret = altmode_command(alt, DP_SID, 0, DISCOVER_MODES, NULL);
	if (ret)
		goto fail;
	for (mode = 1; mode < alt->count; mode++) {
		peer = alt->response[mode];
		if (!(peer & DP_CAP_UFP_D))
			continue;
		pins = peer & DP_CAP_RECEPTACLE ? FIELD_GET(DP_CAP_UFP_PINS, peer) :
						 FIELD_GET(DP_CAP_DFP_PINS, peer);
		pins &= local_pins & (DP_PIN_C | DP_PIN_D | DP_PIN_E);
		if (pins)
			break;
	}
	if (!pins) {
		ret = -EOPNOTSUPP;
		goto fail;
	}
	ret = altmode_command(alt, DP_SID, mode, ENTER_MODE, NULL);
	if (ret)
		goto fail;
	alt->mode = mode;
	ret = altmode_command(alt, DP_SID, mode, DP_STATUS, &status);
	if (ret)
		goto fail;
	if (alt->count < 2 || (alt->response[1] & DP_STATUS_EXIT)) {
		ret = -EOPNOTSUPP;
		goto fail;
	}
	alt->status = alt->response[1];
	if ((pins & DP_PIN_D) && (alt->status & DP_STATUS_MULTI_FUNC))
		pin = DP_PIN_D;
	else
		pin = pins & DP_PIN_C ? DP_PIN_C : pins & DP_PIN_E ? DP_PIN_E : DP_PIN_D;
	config = pin << 8 | DP_CONFIG_SIGNAL_DP | DP_CONFIG_UFP_D;
	ret = altmode_command(alt, DP_SID, mode, DP_CONFIGURE, &config);
	if (ret)
		goto fail;

	start = get_timer(0);
	/* Allow the sink to switch its mux and report HPD after Configure. */
	while (!(alt->status & (DP_STATUS_HPD | DP_STATUS_EXIT)) &&
	       tcpm_pd_ready(alt->tcpm) && get_timer(start) < 1600) {
		tcpm_pd_poll(alt->tcpm);
		udelay(1000);
	}
	if (!(alt->status & DP_STATUS_HPD) || (alt->status & DP_STATUS_EXIT)) {
		printf("RKdev: USB-C DP HPD low after Configure (status %#x)\n", alt->status);
		ret = -ENOLINK;
		goto fail;
	}
	alt->lanes = pin == DP_PIN_D ? 2 : 4;
	printf("RKdev: USB-C DP Alt Mode pin %c, %s cable, HPD high\n",
	       pin == DP_PIN_C ? 'C' : pin == DP_PIN_D ? 'D' : 'E',
	       alt->reverse ? "reversed" : "normal");
	return 0;

fail:
	rkdev_dp_altmode_exit(alt);
	return ret;
}

void rkdev_dp_altmode_exit(struct rkdev_dp_altmode *alt)
{
	if (!alt->tcpm)
		return;
	if (alt->mode)
		altmode_command(alt, DP_SID, alt->mode, EXIT_MODE, NULL);
	tcpm_pd_vdm_listen(alt->tcpm, NULL, NULL);
	alt->tcpm = NULL;
	alt->mode = 0;
	alt->lanes = 0;
	alt->status = 0;
}
