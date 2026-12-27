/* SPDX-License-Identifier: LGPL-2.1-or-later
 * FFmpeg 7.1.6 private AVHWAccel. FFmpeg still parses SPS/PPS, slices,
 * reference management, display order and timestamps. Only the compressed
 * VCL data goes to the Tegra client. No software pixel decoder here.
 */
#include "tegra.h"
#include "libavutil/mem.h"
#include "decode.h"
#include "nvdec_native.h"
#include "nvdec_control.h"
#include "tgd3d_h264_map.h"

#ifndef TG_NVDEC_ESCAPE_MAX_INPUT
#define TG_NVDEC_ESCAPE_MAX_INPUT TG_NVDEC_ESCAPE_MAX_PAYLOAD
#endif

typedef struct {
    struct tg_nvdec_native device;
    struct tg_nvdec_config_result layout;
    uint32_t width, height, serial;
    uint8_t owners[TG_NVDEC_MAX_SURFACES];
    uint8_t *raw;
    size_t used;
    struct tgd3d_h264_slice_in slices[TG_NVDEC_MAX_SLICES];
    unsigned count;
    DXVA_PicParams_H264 params;
    DXVA_Qmatrix_H264 quant;
    int failed;
} TegraDecode;

typedef struct {
    unsigned id;
    size_t bytes;
    struct tg_nvdec_decode_result *result;
} TegraFrame;

static TegraDecode *tegra_state(AVCodecContext *c)
{
    return c->internal->hwaccel_priv_data;
}
static TegraFrame *tegra_frame(const AVFrame *f)
{
    if (!f || !f->buf[0] || f->buf[0]->size != sizeof(TegraFrame) ||
        f->data[3] != f->buf[0]->data)
        return NULL;
    return (TegraFrame *)f->buf[0]->data;
}
static unsigned tegra_index(const AVFrame *f)
{
    const TegraFrame *p = tegra_frame(f);
    return p ? p->id : 127;
}
static void tegra_free_frame(void *opaque, uint8_t *ptr)
{
    TegraFrame *p = (TegraFrame *)ptr;
    av_free(p->result);
    av_free(p);
}
static int tegra_alloc(AVCodecContext *c, AVFrame *f)
{
    TegraDecode *t = tegra_state(c);
    TegraFrame *p = av_mallocz(sizeof(*p));
    if (!p) return AVERROR(ENOMEM);
    // At most 16 stored references, but a long-term reference can span
    // any number of pictures. Never recycle a live DPB identifier.
    for (unsigned j = 0; j < TGD3D_DXVA_H264_SURFACES; ++j) {
        p->id = t->serial++ % TGD3D_DXVA_H264_SURFACES;
        if (!memchr(t->owners, p->id + 1, sizeof(t->owners))) break;
    }
    f->buf[0] = av_buffer_create((uint8_t *)p, sizeof(*p), tegra_free_frame, NULL, 0);
    if (!f->buf[0]) { av_free(p); return AVERROR(ENOMEM); }
    f->data[3] = f->buf[0]->data;
    return ff_attach_decode_data(f);
}

static int tegra_load(struct tg_nvdec_native *device)
{
    static const uint8_t hash[32] = {
        0x7b,0x5a,0xc5,0xad,0x66,0xda,0xd4,0x7e,0x77,0xf2,0xa0,0x56,0x99,0x1e,0x42,0x2d,
        0xd2,0x63,0x0f,0xa1,0x7e,0x0a,0x57,0xa5,0x87,0x4a,0xf4,0x92,0xef,0xa0,0xf9,0x09
    };
    // Read only the pinned firmware adjacent to the loaded display UMD.
    HMODULE dll = GetModuleHandleW(L"TegraGpuD3DVk.dll");
    if (!dll) dll = GetModuleHandleW(L"tg_d3d_arm64.dll");
    if (!dll) return AVERROR(ENOENT);
    wchar_t path[32768];
    DWORD n = GetModuleFileNameW(dll, path, FF_ARRAY_ELEMS(path));
    if (!n || n >= FF_ARRAY_ELEMS(path)) return AVERROR(ENOENT);
    wchar_t *sep = wcsrchr(path, L'\\');
    if (!sep || sep - path + 11 >= FF_ARRAY_ELEMS(path)) return AVERROR(ENOENT);
    wcscpy(sep + 1, L"nvdec.bin");
    struct tg_nvdec_load_request *req = av_mallocz(sizeof(*req) + 128000u);
    if (!req) return AVERROR(ENOMEM);
    FILE *file = _wfopen(path, L"rb");
    int ok = file && fread(req + 1, 1, 128000u, file) == 128000u && fgetc(file) == EOF;
    if (file) fclose(file);
    if (ok) {
        req->version = TG_NVDEC_CONTROL_VERSION;
        req->size = 128000u;
        tg_nvdec_sha256((const uint8_t *)(req + 1), req->size, req->sha256);
        struct tg_nvdec_load_result reply = {0};
        ok = !memcmp(req->sha256, hash, sizeof(hash)) &&
             !tg_nvdec_native_call(device,TG_NVDEC_ESCAPE_LOAD,req,sizeof(*req)+req->size,
                                   &reply,sizeof(reply)) &&
             reply.version == req->version && !reply.result && reply.booted &&
             reply.firmware_bytes == req->size && !memcmp(reply.sha256, hash, sizeof(hash));
    }
    av_free(req);
    return ok ? 0 : AVERROR_EXTERNAL;
}

static int tegra_close(AVCodecContext *c)
{
    TegraDecode *t = tegra_state(c);
    av_freep(&t->raw);
    return tg_nvdec_native_close(&t->device) ? AVERROR_EXTERNAL : 0;
}

static int tegra_init(AVCodecContext *c)
{
    TegraDecode *t = tegra_state(c);
    struct tg_kmt_scan scan = {0};
    struct tg_nvdec_config_result *r = &t->layout;
    struct tg_nvdec_config_request q = {TG_NVDEC_CONTROL_VERSION,c->coded_width,c->coded_height};
    if (!q.width || !q.height || ((q.width|q.height)&15u) ||
        tg_gpu_kmt_scan_system(&scan) || scan.matched!=1 || scan.native_ready!=1 ||
        tg_nvdec_native_open(&t->device, &scan.first_ready))
        return AVERROR_EXTERNAL;
    if (tegra_load(&t->device)<0 ||
        tg_nvdec_native_call(&t->device,TG_NVDEC_ESCAPE_CONFIGURE,&q,sizeof(q),r,sizeof(*r)) ||
        r->version!=q.version || r->result || r->pitch!=((q.width+255u)&~255u) ||
        r->aligned_height!=q.height || r->frame_size!=(uint64_t)r->pitch*q.height*3u/2u) {
        tegra_close(c);
        return AVERROR_EXTERNAL;
    }
    t->width=q.width; t->height=q.height;
    return 0;
}

static int tegra_start(AVCodecContext *c,const uint8_t *buf,uint32_t size)
{
    TegraDecode *t = tegra_state(c);
    AVDXVAContext ctx = {0};
    if (t->failed || t->width!=c->coded_width || t->height!=c->coded_height)
        return AVERROR_INVALIDDATA;
    t->used=t->count=0;
    ff_dxva2_h264_fill_picture_parameters(c,&ctx,&t->params);
    ff_dxva2_h264_fill_scaling_lists(c,&ctx,&t->quant);
    return 0;
}
static int tegra_slice(AVCodecContext *c,const uint8_t *buf,uint32_t size)
{
    TegraDecode *t = tegra_state(c);
    const H264Context *h = c->priv_data;
    if (!size || t->count>=TG_NVDEC_MAX_SLICES ||
        size>TG_NVDEC_ESCAPE_MAX_INPUT-t->used || t->failed) {
        t->failed=1; return AVERROR_INVALIDDATA;
    }
    uint8_t *data = av_realloc(t->raw,t->used+size);
    if (!data) { t->failed=1; return AVERROR(ENOMEM); }
    t->raw=data;
    memcpy(data+t->used,buf,size);
    t->slices[t->count++]=(struct tgd3d_h264_slice_in){(uint32_t)t->used,size};
    t->used+=size;
    if (h->slice_ctx[0].slice_type!=AV_PICTURE_TYPE_I && h->slice_ctx[0].slice_type!=AV_PICTURE_TYPE_SI)
        t->params.wBitFields &= ~(1u<<15);
    return 0;
}
static int tegra_end(AVCodecContext *c)
{
    H264Context *h = c->priv_data;
    TegraDecode *t = tegra_state(c);
    TegraFrame *f = tegra_frame(h->cur_pic_ptr->f);
    tgd3d_dxva_pic_h264 params;
    tgd3d_dxva_qmatrix_h264 quant;
    _Static_assert(sizeof(params)<=sizeof(t->params),"DXVA prefix");
    _Static_assert(offsetof(DXVA_PicParams_H264,Reserved8BitsB)==offsetof(tgd3d_dxva_pic_h264,Reserved8BitsB),"DXVA offsets");
    _Static_assert(sizeof(quant)==sizeof(t->quant),"DXVA matrix");
    memcpy(&params,&t->params,sizeof(params)); memcpy(&quant,&t->quant,sizeof(quant));
    if (t->failed || !t->count || !f || f->result || f->id!=tgd3d_dxva_entry_index(&params.CurrPic))
        return AVERROR_INVALIDDATA;
    t->failed=1; // Never continue a DPB chain after a partial/failed submit.
    const size_t cap=t->used+t->count*3u+16u;
    const size_t tail=(t->count+1u)*sizeof(uint32_t);
    struct tg_nvdec_decode_request *q;
    if (sizeof(*q)+cap+tail>TG_NVDEC_ESCAPE_MAX_INPUT) return AVERROR_INVALIDDATA;
    q=av_mallocz(sizeof(*q)+cap+tail);
    if (!q) return AVERROR(ENOMEM);
    uint32_t offsets[TG_NVDEC_MAX_SLICES+1];
    char why[TG_NVDEC_ERROR_SIZE]={0};
    int ret=AVERROR_INVALIDDATA;
    if (tgd3d_h264_map_dxva(&params,&quant,t->owners,t->width,t->height,&q->pic,why,sizeof(why)) ||
        tgd3d_h264_assemble_bitstream(t->raw,t->used,t->slices,t->count,(uint8_t *)(q+1),
                                    cap,&q->bitstream_size,offsets,&q->slice_count) ||
        q->slice_count!=t->count) goto out;
    q->version=TG_NVDEC_CONTROL_VERSION;
    q->output_size=t->layout.frame_size;
    q->pic.pitch_luma=q->pic.pitch_chroma=t->layout.pitch;
    memcpy((uint8_t *)(q+1)+q->bitstream_size,offsets,tail);
    f->bytes=sizeof(*f->result)+q->output_size;
    struct tg_nvdec_decode_result *r=av_mallocz(f->bytes);
    if (!r) { ret=AVERROR(ENOMEM);goto out; }
    t->owners[q->pic.curr_slot]=0;
    if (tg_nvdec_native_call(&t->device,TG_NVDEC_ESCAPE_DECODE,q,sizeof(*q)+q->bitstream_size+tail,r,f->bytes) ||
        r->version!=q->version || r->result || r->error_status || r->mbs_in_error || r->slice_header_error_code ||
        r->expected_syncpoint!=r->observed_syncpoint ||
        r->mbs_correctly_decoded!=(q->pic.coded_width/16u)*(q->pic.coded_height/16u) ||
        r->width!=t->width || r->height!=t->height || r->pitch!=t->layout.pitch ||
        r->aligned_height!=t->layout.aligned_height || r->frame_size!=q->output_size ||
        r->bytes_written!=q->output_size) {
        av_free(r);ret=AVERROR_EXTERNAL;goto out;
    }
    if (q->pic.ref_pic_flag) t->owners[q->pic.curr_slot]=f->id+1;
    f->result=r;
    t->failed=0;
    ret=0;
out:
    av_free(q);
    return ret;
}
int tegra_readback(const AVFrame *frame,AVFrame *out)
{
    TegraFrame *f=tegra_frame(frame);
    const struct tg_nvdec_decode_result *r=f?f->result:NULL;
    if (!r || f->bytes!=sizeof(*r)+r->frame_size || frame->width<=0 || frame->height<=0 ||
        frame->width>r->width || frame->height>r->height || frame->crop_left || frame->crop_top)
        return AVERROR_INVALIDDATA;
    out->buf[0]=av_buffer_ref(frame->buf[0]);
    if (!out->buf[0]) return AVERROR(ENOMEM);
    out->width=frame->width;out->height=frame->height;out->format=AV_PIX_FMT_NV12;
    out->linesize[0]=out->linesize[1]=r->pitch;
    out->data[0]=(uint8_t *)(r+1);
    out->data[1]=out->data[0]+r->pitch*r->aligned_height;
    return 0;
}

const FFHWAccel ff_h264_d3d11va_hwaccel = {
    .p.name="h264_tegra_wddm", .p.type=AVMEDIA_TYPE_VIDEO,
    .p.id=AV_CODEC_ID_H264, .p.pix_fmt=AV_PIX_FMT_D3D11VA_VLD,
    .init=tegra_init, .uninit=tegra_close, .alloc_frame=tegra_alloc,
    .start_frame=tegra_start, .decode_slice=tegra_slice, .end_frame=tegra_end,
    .priv_data_size=sizeof(TegraDecode),
};
