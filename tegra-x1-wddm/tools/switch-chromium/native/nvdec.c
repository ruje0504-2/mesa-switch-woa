// SPDX-License-Identifier: MIT
// Synchronous, single-session Node-API binding. Only the dedicated utility process
// may load this module. The network and renderer never pass paths into the addon.
#define NAPI_VERSION 8
#include <node_api.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include "tegra.h"

typedef struct {
    FILE *file;
    uint8_t *input;
    int64_t size,offset;
    AVIOContext *io;
    AVFormatContext *fmt;
    AVCodecContext *video, *audio, *receiving;
    AVFrame *decoded, *linear;
    AVPacket *packet;
    SwrContext *swr;
    int vi, ai, drain, reusable;
    int64_t base, guessed_time, step;
} Player;
static Player s;
static void release(void *unused) {
    (void)unused;
    swr_free(&s.swr);
    av_frame_free(&s.decoded);
    av_frame_free(&s.linear);
    av_packet_free(&s.packet);
    avcodec_free_context(&s.audio);
    avcodec_free_context(&s.video);
    avformat_close_input(&s.fmt);
    if (s.io) av_freep(&s.io->buffer);
    avio_context_free(&s.io);
    if (s.file) fclose(s.file);
    av_freep(&s.input);
    memset(&s,0,sizeof(s));
}
static napi_value fail(napi_env e,const char *where,int rc) {
    char msg[280],why[AV_ERROR_MAX_STRING_SIZE]={0};
    if (rc<0) av_strerror(rc,why,sizeof(why));
    snprintf(msg,sizeof(msg),"%s%s%s",where,rc<0?" - ":"",why);
    release(NULL);
    napi_throw_error(e,NULL,msg);
    return NULL;
}
#define JS(expr) do { if((expr)!=napi_ok) return fail(e,"Node-API",0); } while(0)
#define TRY(expr,what) do { int code_=(expr); if(code_<0) return fail(e,(what),code_); } while(0)
static napi_status number(napi_env e,napi_value obj,const char *key,int64_t x) {
    napi_value v; napi_status rc=napi_create_int64(e,x,&v);
    return rc==napi_ok ? napi_set_named_property(e,obj,key,v) : rc;
}
static int read_buffer(void *opaque,uint8_t *buf,int n) {
    Player *p=opaque;
    if(p->offset>=p->size)return AVERROR_EOF;
    if(n>p->size-p->offset)n=(int)(p->size-p->offset);
    if(n<=0)return AVERROR(EINVAL);
    memcpy(buf,p->input+p->offset,(size_t)n);
    p->offset+=n;
    return n;
}
static int64_t seek_buffer(void *opaque,int64_t n,int whence) {
    Player *p=opaque;
    if(whence&AVSEEK_SIZE)return p->size;
    int mode=whence&~AVSEEK_FORCE;
    if(mode!=SEEK_SET && mode!=SEEK_CUR && mode!=SEEK_END)return AVERROR(EINVAL);
    int64_t base=mode==SEEK_SET?0:mode==SEEK_CUR?p->offset:p->size;
    if(n < -base || n > p->size-base)return AVERROR(EINVAL);
    return p->offset=base+n;
}
static int read_local(void *fp,uint8_t *buf,int n) {
    size_t got=fread(buf,1,n,(FILE*)fp);
    return got ? (int)got : (ferror((FILE*)fp)? AVERROR(EIO) : AVERROR_EOF);
}
static int64_t seek_local(void *fp,int64_t n,int whence) {
    FILE *f=fp;
    if (whence&AVSEEK_SIZE) {
        int64_t saved=_ftelli64(f);
        if(saved<0 || _fseeki64(f,0,SEEK_END))return AVERROR(EIO);
        int64_t size=_ftelli64(f);
        if(_fseeki64(f,saved,SEEK_SET))return AVERROR(EIO);
        return size;
    }
    if (_fseeki64(f,n,whence & ~AVSEEK_FORCE))return AVERROR(EIO);
    return _ftelli64(f);
}
static int no_other_files(AVFormatContext *c,AVIOContext **pb,const char *url,int flags,AVDictionary **opts) {
    (void)c;(void)pb;(void)url;(void)flags;(void)opts;
    return AVERROR(EACCES);
}
static int supported(int w,int h) {
    // Validate a real NV12 layout. The driver owns capability decisions.
    return w>0 && h>0 && !((w|h)&1) &&
        av_image_get_buffer_size(AV_PIX_FMT_NV12,w,h,1)>0;
}
static enum AVPixelFormat hardware_only(AVCodecContext *c,const enum AVPixelFormat *formats) {
    // FFmpeg must own each init attempt. avcodec_get_hw_frames_parameters()
    // can retain decoder-private state even when texture allocation fails.
    // Return exactly one choice and let ff_get_format tear it down before
    // selecting another backend, whose private structure is a different size.
    for (const enum AVPixelFormat *p=formats; *p!=AV_PIX_FMT_NONE; ++p)
        if (*p==AV_PIX_FMT_D3D11 && c->hw_device_ctx) return *p;
    for (const enum AVPixelFormat *p=formats; *p!=AV_PIX_FMT_NONE; ++p)
        if (*p==AV_PIX_FMT_D3D11VA_VLD && c->codec_id==AV_CODEC_ID_H264)
            return *p;
    return AV_PIX_FMT_NONE;
}
static int make_codec(AVCodecContext **out,int idx,int video) {
    AVStream *stream=s.fmt->streams[idx];
    const AVCodec *codec=avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec)return AVERROR_DECODER_NOT_FOUND;
    AVCodecContext *c=*out=avcodec_alloc_context3(codec);
    if(!c)return AVERROR(ENOMEM);
    int rc=avcodec_parameters_to_context(c,stream->codecpar);
    if(rc<0)return rc;
    c->thread_count=1;
    c->pkt_timebase=stream->time_base;
    if(video) {
        c->get_format=hardware_only;
        c->err_recognition=AV_EF_EXPLODE;
        rc=av_hwdevice_ctx_create(&c->hw_device_ctx,AV_HWDEVICE_TYPE_D3D11VA,"0",NULL,0);
        if(rc<0)return rc;
    }
    return avcodec_open2(c,codec,NULL);
}
// An independent fMP4 fragment can reuse the hardware decoder after
// EOF or an explicit flush. Keep only the codec context,
// never the demuxer, packet buffers or the old time origin.
static int same_video(const AVCodecContext *c,const AVStream *v) {
    const AVCodecParameters *p=v->codecpar;
    return c && c->codec_id==p->codec_id && c->width==p->width && c->height==p->height &&
        c->profile==p->profile && c->level==p->level &&
        c->pkt_timebase.num==v->time_base.num && c->pkt_timebase.den==v->time_base.den &&
        c->extradata_size>0 && c->extradata_size==p->extradata_size &&
        c->extradata && p->extradata && !memcmp(c->extradata,p->extradata,c->extradata_size);
}
static napi_value open_input(napi_env e,napi_callback_info info,int memory) {
    napi_value arg,obj;
    size_t argc=1,n=0;
    AVCodecContext *cached=NULL;
    if(memory && s.input && s.reusable && s.video && !s.audio) {
        cached=s.video;
        s.video=NULL;s.receiving=NULL;
    }
    release(NULL);
    s.video=cached;
    JS(napi_get_cb_info(e,info,&argc,&arg,NULL,NULL));
    if(!argc)return fail(e,"Missing file",0);
    if(memory) {
        void *data=NULL;
        JS(napi_get_arraybuffer_info(e,arg,&data,&n));
        if(!data || n<32 || n>16*1024*1024)return fail(e,"Invalid segment size",0);
        s.input=av_memdup(data,n);
        if(!s.input)return fail(e,"Segment",AVERROR(ENOMEM));
        s.size=(int64_t)n;
    } else {
        JS(napi_get_value_string_utf16(e,arg,NULL,0,&n));
        if(!n || n>32766)return fail(e,"Invalid path",0);
        wchar_t *path=calloc(n+1,sizeof(*path));
        if(!path)return fail(e,"Path",AVERROR(ENOMEM));
        if(napi_get_value_string_utf16(e,arg,(char16_t*)path,n+1,&n)==napi_ok && wcslen(path)==n)
            s.file=_wfopen(path,L"rb");
        free(path);
        if(!s.file)return fail(e,"Could not open video",0);
    }
    s.fmt=avformat_alloc_context();
    s.packet=av_packet_alloc();s.decoded=av_frame_alloc();s.linear=av_frame_alloc();
    if(!s.fmt || !s.packet || !s.decoded || !s.linear)return fail(e,"Allocating decoder",AVERROR(ENOMEM));
    uint8_t *buf=av_malloc(65536);
    if(!buf)return fail(e,"Input buffer",AVERROR(ENOMEM));
    s.io=memory ? avio_alloc_context(buf,65536,0,&s,read_buffer,NULL,seek_buffer)
                : avio_alloc_context(buf,65536,0,s.file,read_local,NULL,seek_local);
    if(!s.io){av_free(buf);return fail(e,"Input",AVERROR(ENOMEM));}
    s.fmt->pb=s.io;
    s.fmt->flags|=AVFMT_FLAG_CUSTOM_IO;
    s.fmt->io_open=no_other_files;
    s.fmt->max_streams=32;
    s.fmt->max_analyze_duration=2*AV_TIME_BASE;
    s.fmt->probesize=4<<20;
    TRY(avformat_open_input(&s.fmt,NULL,memory?av_find_input_format("mov"):NULL,NULL),"MP4 / H.264");
    if(memory && (s.fmt->nb_streams!=1 || s.fmt->streams[0]->codecpar->codec_id!=AV_CODEC_ID_H264))
        return fail(e,"Expected one H.264 video track",0);
    TRY(avformat_find_stream_info(s.fmt,NULL),"Stream metadata");
    s.vi=av_find_best_stream(s.fmt,AVMEDIA_TYPE_VIDEO,-1,-1,NULL,0);
    if(s.vi<0)return fail(e,"No video track",s.vi);
    AVStream *v=s.fmt->streams[s.vi];
    if(v->codecpar->codec_id!=AV_CODEC_ID_H264 || !supported(v->codecpar->width,v->codecpar->height) ||
       (v->codecpar->format!=AV_PIX_FMT_YUV420P && v->codecpar->format!=AV_PIX_FMT_YUVJ420P))
        return fail(e,"Expected progressive 8-bit H.264 4:2:0",0);
    s.base=s.fmt->start_time==AV_NOPTS_VALUE?0:s.fmt->start_time;
    AVRational fps=av_guess_frame_rate(s.fmt,v,NULL);
    s.step=fps.num>0 && fps.den>0 ? av_rescale_q(1,av_inv_q(fps),AV_TIME_BASE_Q) : 33333;
    int reused=same_video(s.video,v);
    if(reused) {
        avcodec_flush_buffers(s.video);
    } else {
        avcodec_free_context(&s.video);
        TRY(make_codec(&s.video,s.vi,1),"D3D11VA device / H.264");
    }
    s.ai=av_find_best_stream(s.fmt,AVMEDIA_TYPE_AUDIO,-1,s.vi,NULL,0);
    if(s.ai>=0) {
        if(s.fmt->streams[s.ai]->codecpar->codec_id!=AV_CODEC_ID_AAC)
            return fail(e,"Only AAC audio is supported",0);
        TRY(make_codec(&s.audio,s.ai,0),"AAC");
    }
    JS(napi_create_object(e,&obj));
    JS(number(e,obj,"reused",reused));
    JS(number(e,obj,"audio",s.audio!=NULL));
    JS(number(e,obj,"start",s.base));
    JS(number(e,obj,"duration",s.fmt->duration>0?s.fmt->duration:0));
    JS(number(e,obj,"width",v->codecpar->width));
    JS(number(e,obj,"height",v->codecpar->height));
    return obj;
}
static napi_value open_player(napi_env e,napi_callback_info info) {return open_input(e,info,0);}
static napi_value open_segment(napi_env e,napi_callback_info info) {return open_input(e,info,1);}
static int pull(void) {
    for (;;) {
        if(s.receiving) {
            int ret=avcodec_receive_frame(s.receiving,s.decoded);
            if(!ret)return 1;
            if(ret!=AVERROR(EAGAIN) && ret!=AVERROR_EOF)return ret;
            s.receiving=NULL;
        }
        if (s.drain) {
            if(s.drain>2)return 0;
            s.receiving=s.drain++==1?s.video:s.audio;
            if(!s.receiving)continue;
            int rc=avcodec_send_packet(s.receiving,NULL);
            if(rc<0 && rc!=AVERROR_EOF)return rc;
            continue;
        }
        int rc=av_read_frame(s.fmt,s.packet);
        if(rc==AVERROR_EOF){s.drain=1;continue;}
        if(rc<0)return rc;
        int idx=s.packet->stream_index;
        s.receiving=idx==s.vi?s.video:idx==s.ai?s.audio:NULL;
        if(s.receiving)rc=avcodec_send_packet(s.receiving,s.packet);
        av_packet_unref(s.packet);
        if(rc<0)return rc;
    }
}
static int read_audio(AVFrame *f) {
    if(f->sample_rate<8000 || f->sample_rate>96000 || f->nb_samples<=0 ||
       f->nb_samples>8192 || f->ch_layout.nb_channels<1 || f->ch_layout.nb_channels>8)
        return AVERROR_INVALIDDATA;
    if (!s.swr) {
        AVChannelLayout layout=AV_CHANNEL_LAYOUT_STEREO;
        int rc=swr_alloc_set_opts2(&s.swr,&layout,AV_SAMPLE_FMT_FLTP,f->sample_rate,
            &f->ch_layout,(enum AVSampleFormat)f->format,f->sample_rate,0,NULL);
        if(rc<0)return rc;
        if((rc=swr_init(s.swr))<0)return rc;
    }
    AVFrame *out=s.linear;
    out->format=AV_SAMPLE_FMT_FLTP;
    out->sample_rate=f->sample_rate;
    av_channel_layout_default(&out->ch_layout,2);
    return swr_convert_frame(s.swr,out,f);
}
static napi_value next_frame(napi_env e,napi_callback_info info) {
    (void)info;
    if(!s.video)return fail(e,"No open video",0);
    napi_value obj,data;
    int rc=pull();
    if(rc<0)return fail(e,"FFmpeg decoder",rc);
    if(!rc){s.reusable=1;JS(napi_get_null(e,&obj));return obj;}
    AVFrame *f=s.decoded,*out=s.linear;
    int video=s.receiving==s.video;
    int64_t pts=f->best_effort_timestamp;
    int64_t us=pts==AV_NOPTS_VALUE?s.guessed_time:av_rescale_q(pts,s.receiving->pkt_timebase,AV_TIME_BASE_Q)-s.base;
    JS(napi_create_object(e,&obj));
    JS(number(e,obj,"timestamp",us));
    void *mem=NULL;
    if(video) {
        // Never label a software fallback as hardware. Transfer before releasing
        // this decoder surface, retaining the UV plane at its actual row pitch.
        int native=f->format==AV_PIX_FMT_D3D11VA_VLD;
        if((!native && (f->format!=AV_PIX_FMT_D3D11 || !f->hw_frames_ctx)) ||
            !supported(f->width,f->height) ||
            f->decode_error_flags || (f->flags&(AV_FRAME_FLAG_CORRUPT|AV_FRAME_FLAG_INTERLACED)))
            return fail(e,"Expected a complete progressive D3D11 frame",0);
        if(native) {
            TRY(tegra_readback(f,out),"NVDEC native completion");
        } else {
            TRY(av_hwframe_transfer_data(out,f,0),"D3D11VA NV12 readback");
        }
        JS(number(e,obj,"native",native));
        int w=f->width,h=f->height;
        if(out->format!=AV_PIX_FMT_NV12 || out->width<w || out->height<h ||
           !out->data[0] || !out->data[1] || out->linesize[0]<w || out->linesize[1]<w)
            return fail(e,"Invalid NV12 layout",0);
        int n=av_image_get_buffer_size(AV_PIX_FMT_NV12,w,h,1);
        JS(napi_create_arraybuffer(e,n,&mem,&data));
        int copied=av_image_copy_to_buffer(mem,n,(const uint8_t * const*)out->data,
                out->linesize,AV_PIX_FMT_NV12,w,h,1);
        if(copied!=n)return fail(e,"NV12 copy",copied);
        JS(napi_set_named_property(e,obj,"pixels",data));
        JS(number(e,obj,"width",w));JS(number(e,obj,"height",h));
        JS(number(e,obj,"matrix",f->colorspace));JS(number(e,obj,"range",f->color_range));
        JS(number(e,obj,"transfer",f->color_trc));JS(number(e,obj,"primaries",f->color_primaries));
        s.guessed_time=us+s.step;
    } else {
        TRY(read_audio(f),"AAC to stereo");
        if(out->nb_samples<1 || out->nb_samples>8192)return fail(e,"Invalid AAC frame length",0);
        size_t n=out->nb_samples*sizeof(float);
        JS(napi_create_arraybuffer(e,2*n,&mem,&data));
        memcpy(mem,out->data[0],n);memcpy((uint8_t*)mem+n,out->data[1],n);
        JS(napi_set_named_property(e,obj,"audio",data));
        JS(number(e,obj,"rate",out->sample_rate));
    }
    av_frame_unref(f);av_frame_unref(out);
    return obj;
}
static napi_value seek_player(napi_env e,napi_callback_info info) {
    napi_value arg;
    size_t argc=1;
    int64_t us;
    JS(napi_get_cb_info(e,info,&argc,&arg,NULL,NULL));
    if(!s.video || !argc)return fail(e,"No seekable video",0);
    JS(napi_get_value_int64(e,arg,&us));
    if(us<0 || us>s.fmt->duration || us>86400000000LL)return fail(e,"Invalid seek time",0);
    TRY(av_seek_frame(s.fmt,s.vi,av_rescale_q(us+s.base,AV_TIME_BASE_Q,s.video->pkt_timebase),
                      AVSEEK_FLAG_BACKWARD),"Seek");
    avcodec_flush_buffers(s.video);
    if(s.audio)avcodec_flush_buffers(s.audio);
    swr_free(&s.swr);
    s.receiving=NULL;s.drain=0;s.guessed_time=us;
    return arg;
}
// The page clock is already beyond this fragment and a subsequent
// independent fMP4 segment is buffered. Do not decode stale inter frames.
// Discard all pending output and references before reusing any surfaces.
static napi_value discard_segment(napi_env e,napi_callback_info info) {
    (void)info;
    if(!s.input || !s.video || s.audio || s.reusable)
        return fail(e,"No active video segment",0);
    avcodec_flush_buffers(s.video);
    s.receiving=NULL;
    s.reusable=1;
    s.drain=3;
    napi_value result;
    JS(napi_get_undefined(e,&result));
    return result;
}
static napi_value stop_player(napi_env e,napi_callback_info info) {
    (void)info;
    release(NULL);
    napi_value v;
    JS(napi_get_null(e,&v));return v;
}
NAPI_MODULE_INIT() {
    napi_env e=env;
    av_log_set_level(AV_LOG_ERROR);
    napi_property_descriptor d[]={
        {"open",NULL,open_player,NULL,NULL,NULL,napi_default,NULL},
        {"segment",NULL,open_segment,NULL,NULL,NULL,napi_default,NULL},
        {"next",NULL,next_frame,NULL,NULL,NULL,napi_default,NULL},
        {"seek",NULL,seek_player,NULL,NULL,NULL,napi_default,NULL},
        {"discard",NULL,discard_segment,NULL,NULL,NULL,napi_default,NULL},
        {"close",NULL,stop_player,NULL,NULL,NULL,napi_default,NULL}
    };
    JS(napi_add_env_cleanup_hook(env,release,NULL));
    JS(napi_define_properties(env,exports,sizeof(d)/sizeof(d[0]),d));
    return exports;
}
