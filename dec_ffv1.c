/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / FFV1 decoder filter.
 *
 *  FFV1 (RFC 9043) is the lossless codec of film and sound archives. The decoder is
 *  the one of FFmpeg's libavcodec, where the format was born, built alone.
 *
 *  It codes grey, Y'CbCr of every subsampling and RGB, on 8 to 16 bits. The pictures
 *  leave on 8 bits in 4:2:0, the only format that the video encoders take.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/log.h>
#include <libavutil/pixdesc.h>

#include "yuv_reduce.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

typedef struct
{
	GF_FilterPid *ipid, *opid;
	AVCodecContext *dec;
	AVPacket *pkt;
	AVFrame *frame;
	u32 width, height;
	Bool colour_known; /* the source gives it */
	Bool from_rgb;
	Bool flushed;
	u32 nb_bad;
} GF_FFV1Ctx;

static void ffv1_close(GF_FFV1Ctx *ctx)
{
	avcodec_free_context(&ctx->dec);
	av_packet_free(&ctx->pkt);
	av_frame_free(&ctx->frame);
}

static GF_Err ffv1_open(GF_FFV1Ctx *ctx, u32 width, u32 height, const GF_PropertyValue *config)
{
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_FFV1);
	ffv1_close(ctx);
	ctx->dec = codec ? avcodec_alloc_context3(codec) : NULL;
	ctx->pkt = av_packet_alloc();
	ctx->frame = av_frame_alloc();
	if (!ctx->dec || !ctx->pkt || !ctx->frame)
		return codec ? GF_OUT_OF_MEM : GF_NOT_SUPPORTED;
	ctx->dec->thread_count = 1;
	ctx->dec->pkt_timebase = (AVRational){1, 1};
	/* the stream does not tell its size */
	ctx->dec->width = ctx->dec->coded_width = (int)width;
	ctx->dec->height = ctx->dec->coded_height = (int)height;
	if (config && config->value.data.size)
	{
		ctx->dec->extradata = av_mallocz(config->value.data.size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (!ctx->dec->extradata)
			return GF_OUT_OF_MEM;
		memcpy(ctx->dec->extradata, config->value.data.ptr, config->value.data.size);
		ctx->dec->extradata_size = (int)config->value.data.size;
	}
	return (avcodec_open2(ctx->dec, codec, NULL) < 0) ? GF_NON_COMPLIANT_BITSTREAM : GF_OK;
}

static void ffv1_set_size(GF_FFV1Ctx *ctx, u32 width, u32 height)
{
	if ((width == ctx->width) && (height == ctx->height))
		return;
	ctx->width = width;
	ctx->height = height;
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(height));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE_UV, &PROP_UINT((width + 1) / 2));
}

static GF_Err ffv1_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_FFV1Ctx *ctx = (GF_FFV1Ctx *)gf_filter_get_udta(filter);
	const GF_PropertyValue *p, *w, *h;
	GF_Err e;

	if (is_remove)
	{
		if (ctx->opid)
			gf_filter_pid_remove(ctx->opid);
		ctx->opid = ctx->ipid = NULL;
		ffv1_close(ctx);
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;
	w = gf_filter_pid_get_property(pid, GF_PROP_PID_WIDTH);
	h = gf_filter_pid_get_property(pid, GF_PROP_PID_HEIGHT);
	/* the graph is built on what the output says now, and the decoder needs them */
	if (!w || !h || !w->value.uint || !h->value.uint)
		return GF_NOT_SUPPORTED;

	p = gf_filter_pid_get_property(pid, GF_PROP_PID_DECODER_CONFIG);
	e = ffv1_open(ctx, w->value.uint, h->value.uint, p);
	if (e)
		return e;
	ctx->ipid = pid;
	ctx->flushed = GF_FALSE;
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	if (!ctx->opid)
		ctx->opid = gf_filter_pid_new(filter);
	if (!ctx->opid)
		return GF_OUT_OF_MEM;
	gf_filter_pid_copy_properties(ctx->opid, pid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PROFILE_LEVEL, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_BITRATE, NULL);
	ctx->colour_known = gf_filter_pid_get_property(pid, GF_PROP_PID_COLR_MX) ? GF_TRUE : GF_FALSE;

	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_YUV));
	ctx->width = 0;
	ffv1_set_size(ctx, w->value.uint, h->value.uint);
	return GF_OK;
}

/* One component of a picture. */
typedef struct
{
	const u8 *data;
	int stride, step, shift; /* shift: bits above 8 */
	u32 width, height;
	int log2_w, log2_h; /* its subsampling */
} Component;

/* A sample at its place in the picture, over 8 bits. */
static u32 at(const Component *c, u32 x, u32 y)
{
	const u8 *p;
	u32 v;
	x >>= c->log2_w;
	y >>= c->log2_h;
	p = c->data + (ptrdiff_t)c->stride * ((y < c->height) ? y : c->height - 1) + (ptrdiff_t)c->step * ((x < c->width) ? x : c->width - 1);
	if (!c->shift)
		return *p;
	v = ((p[0] | ((u32)p[1] << 8)) + (1u << (c->shift - 1))) >> c->shift;
	return (v > 255) ? 255 : v;
}

/* Red, green and blue become Y'CbCr of BT.709, in the range of video. */
static void ffv1_from_rgb(const Component *in, u32 w, u32 h, u8 *out)
{
	const u32 cw = (w + 1) / 2, ch = (h + 1) / 2;
	u32 x, y, k;
	int i;
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			*out++ = (u8)(((11966 * at(&in[0], x, y) + 40254 * at(&in[1], x, y) + 4064 * at(&in[2], x, y) + 32768) >> 16) + 16);
	for (y = 0; y < ch; y++)
		for (x = 0; x < cw; x++, out++)
		{
			int v[3] = {0, 0, 0};
			for (i = 0; i < 3; i++)
				for (k = 0; k < 4; k++)
					v[i] += (int)at(&in[i], 2 * x + (k & 1), 2 * y + (k >> 1));
			out[0] = (u8)(((-6596 * v[0] - 22189 * v[1] + 28785 * v[2] + 131072) >> 18) + 128);
			out[(size_t)cw * ch] = (u8)(((28785 * v[0] - 26145 * v[1] - 2640 * v[2] + 131072) >> 18) + 128);
		}
}

/* Any other subsampling than those of yuv_reduce: 4:4:0, 4:1:1 and 4:1:0. Each sample
 * of 4:2:0 is the mean of the four points it stands for. */
static void ffv1_from_yuv(const Component *in, u32 w, u32 h, u8 *out)
{
	const u32 cw = (w + 1) / 2, ch = (h + 1) / 2;
	u32 x, y;
	int c;
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			*out++ = (u8)at(&in[0], x, y);
	for (c = 1; c < 3; c++)
		for (y = 0; y < ch; y++)
			for (x = 0; x < cw; x++)
				*out++ = (u8)((at(&in[c], 2 * x, 2 * y) + at(&in[c], 2 * x + 1, 2 * y) + at(&in[c], 2 * x, 2 * y + 1) + at(&in[c], 2 * x + 1, 2 * y + 1) + 2) >> 2);
}

static GF_Err ffv1_send(GF_FFV1Ctx *ctx)
{
	const AVFrame *f = ctx->frame;
	const AVPixFmtDescriptor *d = av_pix_fmt_desc_get((enum AVPixelFormat)f->format);
	GF_FilterPacket *dst;
	Component part[3];
	u32 w = (u32)f->width, h = (u32)f->height;
	Bool rgb, interlaced;
	u8 *out;
	int c, nb;
	if (!d || !w || !h || (d->flags & (AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_FLOAT)))
		return GF_NOT_SUPPORTED;
	rgb = (d->flags & AV_PIX_FMT_FLAG_RGB) ? GF_TRUE : GF_FALSE;
	/* grey, with or without transparency, which is left out everywhere */
	nb = (d->nb_components < 3) ? 1 : 3;
	memset(part, 0, sizeof(part));
	for (c = 0; c < nb; c++)
	{
		const AVComponentDescriptor *cd = &d->comp[c];
		if ((cd->depth < 8) || cd->shift || (f->linesize[cd->plane] <= 0))
			return GF_NOT_SUPPORTED;
		part[c].data = f->data[cd->plane] + cd->offset;
		part[c].stride = f->linesize[cd->plane];
		part[c].step = cd->step;
		part[c].shift = cd->depth - 8;
		part[c].log2_w = (c && !rgb) ? d->log2_chroma_w : 0;
		part[c].log2_h = (c && !rgb) ? d->log2_chroma_h : 0;
		part[c].width = (w + (1u << part[c].log2_w) - 1) >> part[c].log2_w;
		part[c].height = (h + (1u << part[c].log2_h) - 1) >> part[c].log2_h;
	}
	interlaced = (f->flags & AV_FRAME_FLAG_INTERLACED) ? GF_TRUE : GF_FALSE;
	ffv1_set_size(ctx, w, h);
	if (rgb && !ctx->from_rgb)
	{
		ctx->from_rgb = GF_TRUE;
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_MX, &PROP_UINT(1));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_RANGE, &PROP_BOOL(GF_FALSE));
	}
	else if (!rgb && !ctx->colour_known)
	{
		ctx->colour_known = GF_TRUE;
		if (f->colorspace != AVCOL_SPC_UNSPECIFIED)
			gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_MX, &PROP_UINT((u32)f->colorspace));
		if ((nb == 1) || (f->color_range != AVCOL_RANGE_UNSPECIFIED))
			gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_RANGE, &PROP_BOOL((nb == 3) && (f->color_range == AVCOL_RANGE_JPEG)));
	}

	dst = gf_filter_pck_new_alloc(ctx->opid, (u32)yuv_reduced_size(w, h), &out);
	if (!dst)
		return GF_OUT_OF_MEM;
	if (rgb)
		ffv1_from_rgb(part, w, h, out);
	else if ((nb == 3) && ((part[1].log2_w > 1) || (part[1].log2_h > part[1].log2_w)))
		ffv1_from_yuv(part, w, h, out);
	else if (nb == 1)
	{
		/* grey goes from 0 to 255, unless the file says otherwise */
		const u32 scale = (f->color_range == AVCOL_RANGE_MPEG) ? 0 : 219;
		u32 x, y;
		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++)
			{
				const u32 v = at(&part[0], x, y);
				*out++ = (u8)(scale ? 16 + (v * scale + 127) / 255 : v);
			}
		memset(out, 128, 2 * (size_t)((w + 1) / 2) * ((h + 1) / 2));
	}
	else
	{
		YuvSource in;
		memset(&in, 0, sizeof(in));
		in.width = w;
		in.height = h;
		in.chroma = part[1].log2_h ? 1 : part[1].log2_w ? 2 : 3;
		in.interlaced = interlaced;
		for (c = 0; c < 3; c++)
		{
			in.plane[c] = part[c].data;
			in.stride[c] = (size_t)part[c].stride;
			in.depth[c] = part[c].shift + 8;
		}
		yuv_reduce(&in, out);
	}
	if (f->pts != AV_NOPTS_VALUE)
	{
		gf_filter_pck_set_cts(dst, (u64)f->pts);
		gf_filter_pck_set_dts(dst, (u64)f->pts);
	}
	if (f->duration > 0)
		gf_filter_pck_set_duration(dst, (u32)f->duration);
	if (interlaced)
		gf_filter_pck_set_interlaced(dst, (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) ? 1 : 2);
	gf_filter_pck_set_sap(dst, GF_FILTER_SAP_1);
	return gf_filter_pck_send(dst);
}

/* Every picture that is ready. */
static GF_Err ffv1_receive(GF_FFV1Ctx *ctx)
{
	GF_Err e = GF_OK;
	while (!e && (avcodec_receive_frame(ctx->dec, ctx->frame) >= 0))
	{
		e = ffv1_send(ctx);
		av_frame_unref(ctx->frame);
	}
	return e;
}

static GF_Err ffv1_process(GF_Filter *filter)
{
	GF_FFV1Ctx *ctx = (GF_FFV1Ctx *)gf_filter_get_udta(filter);
	GF_FilterPacket *pck;
	const u8 *data;
	u32 size;
	GF_Err e;
	int r;

	if (!ctx->ipid || !ctx->dec)
		return GF_OK;
	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (!gf_filter_pid_is_eos(ctx->ipid))
			return GF_OK;
		if (!ctx->flushed)
		{
			ctx->flushed = GF_TRUE;
			avcodec_send_packet(ctx->dec, NULL);
			ffv1_receive(ctx);
			/* ready for another sequence, after a seek */
			avcodec_flush_buffers(ctx->dec);
			if (ctx->nb_bad)
				GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[FFV1Dec] %u damaged pictures\n", ctx->nb_bad));
			ctx->nb_bad = 0;
		}
		gf_filter_pid_set_eos(ctx->opid);
		return GF_EOS;
	}
	ctx->flushed = GF_FALSE;
	data = gf_filter_pck_get_data(pck, &size);
	if (!data || !size)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OK;
	}
	if (av_new_packet(ctx->pkt, (int)size) < 0)
		return GF_OUT_OF_MEM;
	memcpy(ctx->pkt->data, data, size);
	ctx->pkt->pts = (gf_filter_pck_get_cts(pck) == GF_FILTER_NO_TS) ? AV_NOPTS_VALUE : (int64_t)gf_filter_pck_get_cts(pck);
	ctx->pkt->duration = gf_filter_pck_get_duration(pck);
	gf_filter_pid_drop_packet(ctx->ipid);
	/* the pictures are all taken after each packet: the decoder is never full */
	r = avcodec_send_packet(ctx->dec, ctx->pkt);
	av_packet_unref(ctx->pkt);
	if (r < 0)
		ctx->nb_bad++;
	e = ffv1_receive(ctx);
	return e;
}

static GF_Err ffv1_initialize(GF_Filter *filter)
{
	av_log_set_level(AV_LOG_QUIET);
	return GF_OK;
}

static void ffv1_finalize(GF_Filter *filter)
{
	ffv1_close((GF_FFV1Ctx *)gf_filter_get_udta(filter));
}

static const GF_FilterCapability FFV1Caps[] = {
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_FFV1),
	CAP_BOOL(GF_CAPS_INPUT_EXCLUDED, GF_PROP_PID_UNFRAMED, GF_TRUE),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister FFV1Register = {
	.name = "ffv1dec",
	GF_FS_SET_DESCRIPTION("FFV1 decoder")
	GF_FS_SET_HELP("This filter decodes FFV1, the lossless video codec of archives, with the decoder of FFmpeg: grey, YUV of every subsampling and RGB, 8 to 16 bits. The pictures leave in YUV 4:2:0, 8 bits.")
	.private_size = sizeof(GF_FFV1Ctx),
	SETCAPS(FFV1Caps),
	.initialize = ffv1_initialize,
	.finalize = ffv1_finalize,
	.configure_pid = ffv1_configure_pid,
	.process = ffv1_process,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE ffv1dec_register(GF_FilterSession *session)
{
	return &FFV1Register;
}

#include "filter_register.h"
__attribute__((constructor))
void register_ffv1dec(void) {
	gf_filter_auto_register("ffv1dec", ffv1dec_register);
}
