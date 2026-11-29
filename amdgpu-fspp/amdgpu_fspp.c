// SPDX-License-Identifier: GPL-2.0
/*
 * amdgpu_fspp - FreeSync 2 HDR Native ("FreeSync Premium Pro" HDR) signalling for
 * amdgpu DisplayPort sinks, without patching amdgpu.
 *
 * Windows' AMD driver drives FreeSync Premium Pro monitors in FreeSync 2 HDR Native
 * mode: gamma 2.2 in the panel's native primaries, announced in a v2 FreeSync
 * infopacket (PB6 "Native Color Active", PB9 "Gamma 2.2 EOTF Active"), which makes
 * the monitor switch off its own HDR tone mapping. amdgpu can build that packet
 * (app_tf = TRANSFER_FUNC_GAMMA_22) but never does for regular DP monitors.
 *
 * KWin with MR !8423 renders that mode and asks for it by sending HDR_OUTPUT_METADATA
 * with EOTF 0. This module notices that request per CRTC and rewrites the FreeSync
 * packet amdgpu builds for that CRTC. Everything else is left untouched; unloading
 * the module restores stock behaviour on the next frame.
 *
 * Hooks (kprobes, no amdgpu changes):
 *  - drm_connector_atomic_hdr_metadata_equal(old, new)      DRM core, public structs:
 *      new->crtc + new->hdr_output_metadata -> per-CRTC "native requested"
 *  - amdgpu_dm_update_freesync_state_on_stream(dm, dm_crtc_state, stream, ...)
 *      remembers which CRTC the stream belongs to (dm_crtc_state starts with
 *      struct drm_crtc_state)
 *  - mod_freesync_build_vrr_infopacket(mod, stream, vrr, type, app_tf, packet, sdp13)
 *      kretprobe: rewrites *packet (r9) after amdgpu built it
 * The register assumptions are checked at load time (see fspp_check_abi()) and the
 * stream->CRTC mapping is verified on every call.
 *
 * Runtime knobs and state: /sys/module/amdgpu_fspp/parameters/
 */
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_property.h>
#include <linux/hdmi.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/ptrace.h>
#include <linux/string.h>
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
#define FSPP_MAX_CRTCS		8

static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "Rewrite FreeSync infopackets (default: on)");

/*
 * auto: FreeSync 2 HDR Native for each CRTC whose connector gets HDR metadata with
 *       EOTF 0 (KWin's FreeSync HDR mode), stock packets everywhere else.
 * manual: apply the pb6_or, pb9_and, pb9_or and pb10 knobs to every DP FreeSync
 *       packet (experiments only).
 */
static bool manual;
module_param(manual, bool, 0644);
MODULE_PARM_DESC(manual, "Use the raw pb*/only_hdr knobs instead of auto mode (default: off)");

static bool native_requested;
module_param(native_requested, bool, 0444);
MODULE_PARM_DESC(native_requested, "At least one CRTC currently requests FreeSync 2 HDR Native");

static bool skip_abi_check;
module_param(skip_abi_check, bool, 0444);
MODULE_PARM_DESC(skip_abi_check, "Load even if the amdgpu code doesn't match the expected ABI (unsafe)");

static bool only_hdr = true;
module_param(only_hdr, bool, 0644);
MODULE_PARM_DESC(only_hdr, "manual: only when amdgpu reports PQ (HDR) output (default: on)");

static bool force_v2 = true;
module_param(force_v2, bool, 0644);
MODULE_PARM_DESC(force_v2, "manual: upgrade a v1 DP FreeSync SDP to v2 (default: on)");

static int pb6_or = 0x08;
module_param(pb6_or, int, 0644);
MODULE_PARM_DESC(pb6_or, "manual: bits OR'ed into PB6 (0x08 = Native Color Active)");

static int pb9_or = 0x04;
module_param(pb9_or, int, 0644);
MODULE_PARM_DESC(pb9_or, "manual: bits OR'ed into PB9 (0x04 = Gamma 2.2 EOTF Active, 0x20 = PQ EOTF Active)");

static int pb9_and = 0xdf;
module_param(pb9_and, int, 0644);
MODULE_PARM_DESC(pb9_and, "manual: mask applied to PB9 before OR'ing (default 0xdf: clear PQ)");

static int pb10 = -1;
module_param(pb10, int, 0644);
MODULE_PARM_DESC(pb10, "manual: value for PB10, -1 = leave as built (default)");

static char last[160] = "none yet";
module_param_string(last, last, sizeof(last), 0444);
MODULE_PARM_DESC(last, "Last packet sent after rewriting (hex)");

static unsigned long rewrites;
module_param(rewrites, ulong, 0444);
MODULE_PARM_DESC(rewrites, "Number of packets rewritten");

static unsigned long map_misses;
module_param(map_misses, ulong, 0444);
MODULE_PARM_DESC(map_misses, "Packets whose CRTC was not seen directly (last decision for the stream reused)");

/* per-CRTC "FreeSync 2 HDR Native requested", filled from connector atomic checks */
static struct {
	const struct drm_crtc *crtc;
	bool native;
} crtc_state[FSPP_MAX_CRTCS];

/* stream -> CRTC, recorded by the caller hook right before it builds the packet */
struct fspp_stream_crtc {
	const void *stream;
	const struct drm_crtc *crtc;
};
static DEFINE_PER_CPU(struct fspp_stream_crtc, cur_stream);

/*
 * last decision per stream, used when the per-CPU record doesn't match (task migrated
 * between the caller hook and the packet build), so a frame never flips back to stock
 */
static struct {
	const void *stream;
	bool native;
} stream_cache[FSPP_MAX_CRTCS];
static unsigned int stream_cache_next;

static int stream_cached(const void *stream)
{
	int i;

	for (i = 0; i < FSPP_MAX_CRTCS; i++)
		if (READ_ONCE(stream_cache[i].stream) == stream)
			return READ_ONCE(stream_cache[i].native);
	return -1;
}

static void stream_remember(const void *stream, bool native)
{
	int i;

	for (i = 0; i < FSPP_MAX_CRTCS; i++) {
		if (READ_ONCE(stream_cache[i].stream) == stream) {
			WRITE_ONCE(stream_cache[i].native, native);
			return;
		}
	}
	i = READ_ONCE(stream_cache_next) % FSPP_MAX_CRTCS;
	WRITE_ONCE(stream_cache_next, i + 1);
	WRITE_ONCE(stream_cache[i].native, native);
	WRITE_ONCE(stream_cache[i].stream, stream);
}

static void update_native_requested(void)
{
	bool any = false;
	int i;

	for (i = 0; i < FSPP_MAX_CRTCS; i++)
		any |= READ_ONCE(crtc_state[i].crtc) && READ_ONCE(crtc_state[i].native);
	WRITE_ONCE(native_requested, any);
}

static int crtc_native(const struct drm_crtc *crtc)
{
	int i;

	for (i = 0; i < FSPP_MAX_CRTCS; i++)
		if (READ_ONCE(crtc_state[i].crtc) == crtc)
			return READ_ONCE(crtc_state[i].native);
	return -1;
}

static void set_crtc_native(const struct drm_crtc *crtc, bool native)
{
	int i, free = -1;

	for (i = 0; i < FSPP_MAX_CRTCS; i++) {
		if (READ_ONCE(crtc_state[i].crtc) == crtc) {
			WRITE_ONCE(crtc_state[i].native, native);
			goto out;
		}
		if (free < 0 && !READ_ONCE(crtc_state[i].crtc))
			free = i;
	}
	if (free >= 0) {
		WRITE_ONCE(crtc_state[free].native, native);
		WRITE_ONCE(crtc_state[free].crtc, crtc);
	}
out:
	update_native_requested();
}

/*
 * bool drm_connector_atomic_hdr_metadata_equal(struct drm_connector_state *old_state,
 *                                              struct drm_connector_state *new_state)
 * Exported DRM core function; amdgpu calls it from its connector atomic check.
 */
static int fspp_hdr_pre(struct kprobe *kp, struct pt_regs *regs)
{
	const struct drm_connector_state *ns = (const struct drm_connector_state *)regs->si;
	const struct drm_property_blob *blob;
	const struct hdr_output_metadata *md;
	bool native = false;

	if (!ns || !ns->crtc)
		return 0;
	blob = READ_ONCE(ns->hdr_output_metadata);
	if (blob && blob->length >= sizeof(*md)) {
		md = blob->data;
		native = md->metadata_type == HDMI_STATIC_METADATA_TYPE1 &&
			 md->hdmi_metadata_type1.eotf == HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
	}
	set_crtc_native(ns->crtc, native);
	return 0;
}

/*
 * void amdgpu_dm_update_freesync_state_on_stream(struct amdgpu_display_manager *dm,
 *        struct dm_crtc_state *new_crtc_state, struct dc_stream_state *new_stream, ...)
 * struct dm_crtc_state starts with struct drm_crtc_state, whose ->crtc is public.
 */
static int fspp_caller_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct fspp_stream_crtc *cur = this_cpu_ptr(&cur_stream);
	const struct drm_crtc_state *cs = (const struct drm_crtc_state *)regs->si;
	struct drm_crtc *crtc = NULL;

	cur->stream = (const void *)regs->dx;
	cur->crtc = NULL;
	if (cs && !copy_from_kernel_nofault(&crtc, &cs->crtc, sizeof(crtc)))
		cur->crtc = crtc;
	return 0;
}

struct fspp_args {
	struct fspp_info_packet *pkt;
	const void *stream;
	unsigned long app_tf;
};

/* SysV x86-64: stream in rsi, app_tf in r8, packet in r9 (checked by fspp_check_abi) */
static int fspp_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct fspp_args *a = (struct fspp_args *)ri->data;

	a->stream = (const void *)regs->si;
	a->app_tf = regs->r8;
	a->pkt = (struct fspp_info_packet *)regs->r9;
	return 0;
}

static int fspp_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct fspp_args *a = (struct fspp_args *)ri->data;
	struct fspp_info_packet p;
	unsigned int i;
	u8 sum;

	if (!READ_ONCE(enable))
		return 0;

	if (READ_ONCE(manual)) {
		if (READ_ONCE(only_hdr) && a->app_tf != TRANSFER_FUNC_PQ2084)
			return 0;
	} else {
		const struct fspp_stream_crtc *cur = this_cpu_ptr(&cur_stream);
		int native;

		if (!READ_ONCE(native_requested))
			return 0;
		/* the caller hook must have seen this very stream to tell the CRTC */
		if (cur->stream == a->stream && cur->crtc) {
			native = crtc_native(cur->crtc);
			stream_remember(a->stream, native > 0);
		} else {
			map_misses++;
			native = stream_cached(a->stream);
		}
		if (native <= 0)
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

static struct kprobe fspp_hdr_kp = {
	.symbol_name	= "drm_connector_atomic_hdr_metadata_equal",
	.pre_handler	= fspp_hdr_pre,
};

static struct kprobe fspp_caller_kp = {
	.symbol_name	= "amdgpu_dm_update_freesync_state_on_stream",
	.pre_handler	= fspp_caller_pre,
};

static void *fspp_lookup(const char *name)
{
	struct kprobe kp = { .symbol_name = name };
	void *addr;

	if (register_kprobe(&kp))
		return NULL;
	addr = kp.addr;
	unregister_kprobe(&kp);
	return addr;
}

static bool fspp_find(const void *fn, size_t len, const u8 *pat, size_t plen)
{
	u8 buf[64 + 16];
	size_t off;

	for (off = 0; off < len; off += 64) {
		size_t i;

		if (copy_from_kernel_nofault(buf, (const u8 *)fn + off, sizeof(buf)))
			return false;
		for (i = 0; i < 64; i++)
			if (!memcmp(buf + i, pat, plen))
				return true;
	}
	return false;
}

/*
 * Refuse to run if amdgpu was compiled differently than this module assumes:
 *  - the packet builder must write the AMD OUI through r9 at offset 6
 *    ("movw $0x1a,0x6(%r9)"), i.e. r9 = struct dc_info_packet *, sb[] at offset 5
 *  - the caller must test rdx (new_stream) for NULL right at its start
 *    ("test %rdx,%rdx"), i.e. rdx = struct dc_stream_state *
 * If this module doesn't load, KWin's FreeSync HDR mode stays off and HDR works
 * as usual (PQ), so a mismatch is never silently wrong.
 */
static int fspp_check_abi(void)
{
	static const u8 oui_via_r9[] = { 0x66, 0x41, 0xc7, 0x41, 0x06, 0x1a, 0x00 };
	static const u8 test_rdx[] = { 0x48, 0x85, 0xd2 };
	void *builder = fspp_lookup(fspp_krp.kp.symbol_name);
	void *caller = fspp_lookup(fspp_caller_kp.symbol_name);

	if (!builder || !caller) {
		pr_err("amdgpu_fspp: amdgpu symbols not found - is amdgpu loaded?\n");
		return -ENOENT;
	}
	if (skip_abi_check)
		return 0;
	if (!fspp_find(builder, 0xA00, oui_via_r9, sizeof(oui_via_r9))) {
		pr_err("amdgpu_fspp: %s doesn't write the FreeSync packet through r9; refusing to load\n",
		       fspp_krp.kp.symbol_name);
		return -ENOEXEC;
	}
	if (!fspp_find(caller, 0x80, test_rdx, sizeof(test_rdx))) {
		pr_err("amdgpu_fspp: %s doesn't take the stream in rdx; refusing to load\n",
		       fspp_caller_kp.symbol_name);
		return -ENOEXEC;
	}
	return 0;
}

static int __init fspp_init(void)
{
	int ret = fspp_check_abi();

	if (ret)
		return ret;
	ret = register_kprobe(&fspp_hdr_kp);
	if (ret)
		goto err;
	ret = register_kprobe(&fspp_caller_kp);
	if (ret)
		goto err_hdr;
	ret = register_kretprobe(&fspp_krp);
	if (ret)
		goto err_caller;
	pr_info("amdgpu_fspp: active (FreeSync 2 HDR Native on request)\n");
	return 0;

err_caller:
	unregister_kprobe(&fspp_caller_kp);
err_hdr:
	unregister_kprobe(&fspp_hdr_kp);
err:
	pr_err("amdgpu_fspp: cannot register probes (%d)\n", ret);
	return ret;
}

static void __exit fspp_exit(void)
{
	unregister_kretprobe(&fspp_krp);
	unregister_kprobe(&fspp_caller_kp);
	unregister_kprobe(&fspp_hdr_kp);
	pr_info("amdgpu_fspp: unhooked (%lu packets rewritten)\n", rewrites);
}

module_init(fspp_init);
module_exit(fspp_exit);
MODULE_SOFTDEP("pre: amdgpu");
MODULE_DESCRIPTION("FreeSync 2 HDR Native infopacket for amdgpu DisplayPort sinks");
MODULE_LICENSE("GPL");
