/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / OpenVDB filter: sparse volumes of smoke, clouds,
 *  fire and surfaces, drawn as one picture.
 *
 *  The reader and the renderer have no GPAC dependency, see vdb.h.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>

#include "vdb.h"

typedef struct
{
	GF_FilterPid *ipid, *opid;
} GF_VDBDecCtx;

/* Announced before the file is read, then corrected: the graph is resolved
 * from the size and the pixel format. */
#define DEFAULT_WIDTH 800
#define DEFAULT_HEIGHT 774

static void vdbdec_set_size(GF_FilterPid *opid, u32 width, u32 height)
{
	gf_filter_pid_set_property(opid, GF_PROP_PID_WIDTH, &PROP_UINT(width));
	gf_filter_pid_set_property(opid, GF_PROP_PID_HEIGHT, &PROP_UINT(height));
	gf_filter_pid_set_property(opid, GF_PROP_PID_STRIDE, &PROP_UINT(width * 3));
}

static GF_Err vdbdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_VDBDecCtx *ctx = (GF_VDBDecCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
		{
			gf_filter_pid_remove(ctx->opid);
			ctx->opid = NULL;
		}
		ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	ctx->ipid = pid;
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);

	if (!ctx->opid)
		ctx->opid = gf_filter_pid_new(filter);

	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_RGB));
	vdbdec_set_size(ctx->opid, DEFAULT_WIDTH, DEFAULT_HEIGHT);

	return GF_OK;
}

static GF_Err vdbdec_error(int err)
{
	switch (err)
	{
	case VDB_ERR_MEMORY:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[VDBDec] Not enough memory for this volume\n"));
		return GF_OUT_OF_MEM;
	case VDB_ERR_FORMAT:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[VDBDec] Not an OpenVDB file\n"));
		return GF_NOT_SUPPORTED;
	case VDB_ERR_VERSION:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[VDBDec] The file is from before OpenVDB 1.0, of 2012\n"));
		return GF_NOT_SUPPORTED;
	case VDB_ERR_TYPE:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[VDBDec] No grid of a type that can be drawn\n"));
		return GF_NOT_SUPPORTED;
	case VDB_ERR_EMPTY:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[VDBDec] The volume is empty\n"));
		return GF_NOT_SUPPORTED;
	case VDB_ERR_CODEC:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[VDBDec] The compression is not one that OpenVDB uses\n"));
		return GF_NOT_SUPPORTED;
	default:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[VDBDec] Truncated or damaged file\n"));
		return GF_NON_COMPLIANT_BITSTREAM;
	}
}

static GF_Err vdbdec_process(GF_Filter *filter)
{
	GF_FilterPacket *pck, *dst_pck = NULL;
	VdbPicture *img = NULL;
	const u8 *data;
	u8 *output;
	u32 size;
	unsigned int width = 0, height = 0;
	int err;
	GF_VDBDecCtx *ctx = (GF_VDBDecCtx *)gf_filter_get_udta(filter);

	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		return GF_OK;
	}
	data = gf_filter_pck_get_data(pck, &size);
	if (!data)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_IO_ERR;
	}

	err = vdb_prepare(data, size, &img, &width, &height);
	if (err == VDB_OK)
	{
		vdbdec_set_size(ctx->opid, width, height);
		dst_pck = gf_filter_pck_new_alloc(ctx->opid, width * height * 3, &output);
		err = dst_pck ? vdb_draw(img, output) : VDB_ERR_MEMORY;
	}
	vdb_release(img);
	gf_filter_pid_drop_packet(ctx->ipid);
	if (err != VDB_OK)
	{
		if (dst_pck)
			gf_filter_pck_discard(dst_pck);
		return vdbdec_error(err);
	}

	gf_filter_pck_set_cts(dst_pck, 0);
	gf_filter_pck_set_sap(dst_pck, GF_FILTER_SAP_1);
	gf_filter_pck_send(dst_pck);

	gf_filter_pid_set_eos(ctx->opid);
	return GF_EOS;
}

static const char *vdbdec_probe_data(const u8 *data, u32 size, GF_FilterProbeScore *score)
{
	if ((size >= 21) && !memcmp(data, " BDV\0\0\0", 8))
	{
		*score = GF_FPROBE_SUPPORTED;
		return "image/x-openvdb";
	}
	*score = GF_FPROBE_NOT_SUPPORTED;
	return NULL;
}

static const GF_FilterCapability VDBDecCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "vdb"),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, "image/x-openvdb"),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister VDBDecoderRegister = {
	.name = "vdbdec",
	GF_FS_SET_DESCRIPTION("OpenVDB volume viewer")
		GF_FS_SET_HELP("This filter draws the sparse volumes of OpenVDB files (.vdb), of visual effects, as one picture: smoke and clouds, fire from a temperature, surfaces given as a distance, clouds of points.")
			.private_size = sizeof(GF_VDBDecCtx),
	SETCAPS(VDBDecCaps),
	.configure_pid = vdbdec_configure_pid,
	.process = vdbdec_process,
	.probe_data = vdbdec_probe_data,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE vdbdec_register(GF_FilterSession *session)
{
	return &VDBDecoderRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_vdbdec(void) {
    gf_filter_auto_register("vdbdec", vdbdec_register);
}
