// SPDX-License-Identifier: GPL-2.0
/*
 * amdgpu_fspp - signal FreeSync Premium Pro HDR to DisplayPort monitors on Linux.
 *
 * amdgpu only sends the FreeSync v2 infopacket (which carries the FreeSync
 * Premium Pro HDR bits) to Panel-Replay/PCON sinks, so a regular FreeSync
 * Premium Pro monitor (AMD VSDB v2, e.g. Samsung Odyssey OLED G9 G93SD) gets
 * the v1 packet in HDR and keeps doing its own HDR tone mapping, unlike on
 * Windows. This module hooks mod_freesync_build_vrr_infopacket() with a
 * kretprobe and, after amdgpu built the packet, turns it into a v2 packet with
 * configurable PB6/PB9/PB10 bits and a fixed checksum. amdgpu itself is not
 * modified; unloading this module restores stock behaviour on the next frame.
 *
 * Runtime knobs: /sys/module/amdgpu_fspp/parameters/
 */
#include <drm/drm_connector.h>
#include <drm/drm_property.h>
#include <linux/hdmi.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/ptrace.h>
#include <linux/uaccess.h>

/* drivers/gpu/drm/amd/display/dc/dc_types.h (layout verified against amdgpu.ko) */
struct fspp_info_packet {
	bool valid;
	u8 hb0, hb1, hb2, hb3;
	u8 sb[32];
};

#define TRANSFER_FUNC_PQ2084	3	/* enum color_transfer_func, mod_shared.h */
#define SDP_TYPE_SPD		0x83	/* HB1: Source Product Descriptor */
#define FS_PAYLOAD_SIZE		0x1B	/* HB2 / payload size of the DP FreeSync SDP */
#define FS_DP_HB3_V1		0x04
#define FS_DP_HB3_V2		0x08

static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "Rewrite the FreeSync infopacket (default: on)");

/*
 * auto: FreeSync 2 HDR Native (PB6 Native Color + PB9 Gamma 2.2) while the
 *       compositor sends HDR_OUTPUT_METADATA with EOTF 0 - what KWin's FreeSync
 *       HDR mode (MR !8423) does - and stock packets otherwise.
 * manual: always apply the pb6_or, pb9_and, pb9_or and pb10 knobs below (for experiments).
 */
static bool manual;
module_param(manual, bool, 0644);
MODULE_PARM_DESC(manual, "Use the raw pb*/only_hdr knobs instead of auto mode (default: off)");

static bool native_requested;
module_param(native_requested, bool, 0444);
MODULE_PARM_DESC(native_requested, "Compositor currently requests FreeSync 2 HDR Native (auto mode)");

static bool only_hdr = true;
module_param(only_hdr, bool, 0644);
MODULE_PARM_DESC(only_hdr, "Only when amdgpu reports PQ (HDR) output (default: on)");

static bool force_v2 = true;
module_param(force_v2, bool, 0644);
MODULE_PARM_DESC(force_v2, "Upgrade a v1 DP FreeSync SDP to v2 (default: on)");

static int pb6_or = 0x08;
module_param(pb6_or, int, 0644);
MODULE_PARM_DESC(pb6_or, "Bits OR'ed into PB6 (0x08 = Native Color Active)");

static int pb9_or = 0x20;
module_param(pb9_or, int, 0644);
MODULE_PARM_DESC(pb9_or, "Bits OR'ed into PB9 (0x20 = PQ EOTF Active, 0x04 = Gamma 2.2 EOTF Active)");

static int pb9_and = 0xff;
module_param(pb9_and, int, 0644);
MODULE_PARM_DESC(pb9_and, "Mask applied to PB9 before OR'ing (default 0xff)");

static int pb10 = -1;
module_param(pb10, int, 0644);
MODULE_PARM_DESC(pb10, "Value for PB10, -1 = leave as built (default)");

static char last[160] = "none yet";
module_param_string(last, last, sizeof(last), 0444);
MODULE_PARM_DESC(last, "Last packet sent after rewriting (hex)");

static unsigned long rewrites;
module_param(rewrites, ulong, 0444);
MODULE_PARM_DESC(rewrites, "Number of packets rewritten");

struct fspp_args {
	struct fspp_info_packet *pkt;
	unsigned long app_tf;
};

/*
 * mod_freesync_build_vrr_infopacket(mod_freesync, stream, vrr, packet_type,
 *                                   app_tf, infopacket, pack_sdp_v1_3)
 * SysV x86-64: app_tf in r8, infopacket in r9 (checked in the disassembly).
 */
static int fspp_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct fspp_args *a = (struct fspp_args *)ri->data;

	a->app_tf = regs->r8;
	a->pkt = (struct fspp_info_packet *)regs->r9;
	return 0;
}

static int fspp_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct fspp_args *a = (struct fspp_args *)ri->data;
	struct fspp_info_packet p;
	unsigned int i;
	u8 sum = 0;

	if (!READ_ONCE(enable))
		return 0;
	if (READ_ONCE(manual)) {
		if (READ_ONCE(only_hdr) && a->app_tf != TRANSFER_FUNC_PQ2084)
			return 0;
	} else if (!READ_ONCE(native_requested)) {
		return 0;
	}
	if (copy_from_kernel_nofault(&p, a->pkt, sizeof(p)))
		return 0;
	/* only a valid AMD FreeSync SDP for DisplayPort */
	if (!p.valid || p.hb0 != 0 || p.hb1 != SDP_TYPE_SPD || p.hb2 != FS_PAYLOAD_SIZE)
		return 0;
	if (p.sb[1] != 0x1A || p.sb[2] != 0x00 || p.sb[3] != 0x00)
		return 0;

	if (READ_ONCE(manual)) {
		if (READ_ONCE(force_v2) && p.hb3 == FS_DP_HB3_V1)
			p.hb3 = FS_DP_HB3_V2;
		p.sb[6] |= (u8)READ_ONCE(pb6_or);
		p.sb[9] = (p.sb[9] & (u8)READ_ONCE(pb9_and)) | (u8)READ_ONCE(pb9_or);
		if (READ_ONCE(pb10) >= 0)
			p.sb[10] = (u8)READ_ONCE(pb10);
	} else {
		/* same as amdgpu with app_tf = TRANSFER_FUNC_GAMMA_22 in a v2 packet */
		if (p.hb3 == FS_DP_HB3_V1)
			p.hb3 = FS_DP_HB3_V2;
		p.sb[6] |= 0x08;			/* PB6 bit 3: Native Color Active */
		p.sb[9] = (p.sb[9] & ~0x20) | 0x04;	/* PB9 bit 2: Gamma 2.2 EOTF Active */
	}

	sum = p.hb0 + p.hb1 + p.hb2 + p.hb3;
	for (i = 1; i <= FS_PAYLOAD_SIZE; i++)
		sum += p.sb[i];
	p.sb[0] = (u8)(0x100 - sum);

	/* a->pkt is amdgpu's own argument and was just read successfully */
	memcpy(a->pkt, &p, sizeof(p));

	rewrites++;
	snprintf(last, sizeof(last),
		 "hb %02x %02x %02x %02x | sb0-12 %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
		 p.hb0, p.hb1, p.hb2, p.hb3, p.sb[0], p.sb[1], p.sb[2], p.sb[3], p.sb[4],
		 p.sb[5], p.sb[6], p.sb[7], p.sb[8], p.sb[9], p.sb[10], p.sb[11], p.sb[12]);
	return 0;
}

static struct kretprobe fspp_krp = {
	.kp.symbol_name	= "mod_freesync_build_vrr_infopacket",
	.entry_handler	= fspp_entry,
	.handler	= fspp_return,
	.data_size	= sizeof(struct fspp_args),
	.maxactive	= 16,
};

/*
 * bool drm_connector_atomic_hdr_metadata_equal(struct drm_connector_state *old_state,
 *                                              struct drm_connector_state *new_state)
 * amdgpu calls this from its connector atomic check with the state the
 * compositor wants. HDR_OUTPUT_METADATA with EOTF 0 ("traditional gamma, SDR")
 * is how KWin's FreeSync HDR mode asks for FreeSync 2 HDR Native; no metadata
 * (SDR) or EOTF 2 (PQ HDR) means stock behaviour.
 */
static int fspp_hdr_pre(struct kprobe *kp, struct pt_regs *regs)
{
	const struct drm_connector_state *ns = (const struct drm_connector_state *)regs->si;
	const struct drm_property_blob *blob;
	const struct hdr_output_metadata *md;

	if (!ns)
		return 0;
	blob = READ_ONCE(ns->hdr_output_metadata);
	if (!blob) {
		WRITE_ONCE(native_requested, false);
		return 0;
	}
	if (blob->length < sizeof(*md))
		return 0;
	md = blob->data;
	WRITE_ONCE(native_requested,
		   md->metadata_type == HDMI_STATIC_METADATA_TYPE1 &&
		   md->hdmi_metadata_type1.eotf == HDMI_EOTF_TRADITIONAL_GAMMA_SDR);
	return 0;
}

static struct kprobe fspp_hdr_kp = {
	.symbol_name	= "drm_connector_atomic_hdr_metadata_equal",
	.pre_handler	= fspp_hdr_pre,
};

static int __init fspp_init(void)
{
	int ret = register_kprobe(&fspp_hdr_kp);

	if (ret) {
		pr_err("amdgpu_fspp: cannot hook %s (%d)\n", fspp_hdr_kp.symbol_name, ret);
		return ret;
	}
	ret = register_kretprobe(&fspp_krp);
	if (ret) {
		unregister_kprobe(&fspp_hdr_kp);
		pr_err("amdgpu_fspp: cannot hook %s (%d) - is amdgpu loaded?\n",
		       fspp_krp.kp.symbol_name, ret);
		return ret;
	}
	pr_info("amdgpu_fspp: active (FreeSync 2 HDR Native on request)\n");
	return 0;
}

static void __exit fspp_exit(void)
{
	unregister_kretprobe(&fspp_krp);
	unregister_kprobe(&fspp_hdr_kp);
	pr_info("amdgpu_fspp: unhooked (%lu packets rewritten)\n", rewrites);
}

module_init(fspp_init);
module_exit(fspp_exit);
MODULE_SOFTDEP("pre: amdgpu");
MODULE_DESCRIPTION("FreeSync Premium Pro HDR infopacket for amdgpu DisplayPort sinks");
MODULE_LICENSE("GPL");
