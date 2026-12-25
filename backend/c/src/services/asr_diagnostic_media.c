#define _POSIX_C_SOURCE 200809L
#include "videoroll/asr_diagnostic_media.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#if defined(VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libavutil/error.h>
static void le16(uint8_t *p,uint16_t n){p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8U);}
static void le32(uint8_t *p,uint32_t n){
    for(unsigned i=0;i<4U;++i)p[i]=(uint8_t)(n>>(8U*i));
}
static int64_t monotonic(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
#define FLAC_LIMIT (128U*1024U)
typedef struct {uint8_t *data;size_t n;const atomic_bool *cancel;int64_t deadline;} sink;
static bool active(const sink *b){
    int64_t now=monotonic();return now>=0&&now<b->deadline&&(!b->cancel||!atomic_load(b->cancel));
}
static int write_packet(void *opaque,const uint8_t *data,int n){
    sink *s=opaque;
    if(n<0||!active(s)||(size_t)n>FLAC_LIMIT-s->n)return AVERROR(ENOSPC);
    memcpy(s->data+s->n,data,(size_t)n);s->n+=(size_t)n;return n;
}
static bool drain(AVCodecContext *codec,AVFormatContext *format,AVStream *stream,
    AVPacket *pkt,sink *b,bool flushing){
    for(;;){
        if(!active(b))return false;
        int rc=avcodec_receive_packet(codec,pkt);
        if(rc==AVERROR(EAGAIN))return !flushing;
        if(rc==AVERROR_EOF)return flushing;
        if(rc<0)return false;
        av_packet_rescale_ts(pkt,codec->time_base,stream->time_base);
        pkt->stream_index=stream->index;
        rc=av_interleaved_write_frame(format,pkt);av_packet_unref(pkt);
        if(rc<0)return false;
    }
}
#endif
bool vr_asr_silence_wav(uint8_t out[VR_ASR_WAV_BYTES]){
#if !defined(VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)out;return false;
#else
    if(!out)return false;
    memset(out,0,VR_ASR_WAV_BYTES);memcpy(out,"RIFF",4);le32(out+4,32036U);
    memcpy(out+8,"WAVEfmt ",8);le32(out+16,16U);le16(out+20,1U);le16(out+22,1U);
    le32(out+24,16000U);le32(out+28,32000U);le16(out+32,2U);le16(out+34,16U);
    memcpy(out+36,"data",4);le32(out+40,32000U);return true;
#endif
}
bool vr_asr_silence_flac(const atomic_bool *cancel,uint8_t **out,size_t *length){
    if(!out||!length)return false;
    *out=NULL;*length=0;
#if !defined(VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)cancel;return false;
#else
    /* In-process official FLAC codec, fixed 16000 zero samples. No file,
     * external ffmpeg executable, arbitrary codec or device. */
    int64_t now=monotonic();if(now<0)return false;
    sink b={.data=malloc(FLAC_LIMIT),.cancel=cancel,.deadline=now+20000};
    AVFormatContext *format=NULL;AVCodecContext *codec=NULL;AVIOContext *io=NULL;
    AVFrame *frame=NULL;AVPacket *pkt=NULL;unsigned char *io_buf=NULL;bool ok=false;
    const AVCodec *encoder=avcodec_find_encoder_by_name("flac");
    if(!b.data||!encoder||encoder->id!=AV_CODEC_ID_FLAC||!active(&b)||
       avformat_alloc_output_context2(&format,NULL,"flac",NULL)<0||!format)goto done;
    codec=avcodec_alloc_context3(encoder);if(!codec)goto done;
    codec->sample_rate=16000;codec->sample_fmt=AV_SAMPLE_FMT_S16;
    av_channel_layout_default(&codec->ch_layout,1);
    codec->time_base=(AVRational){1,16000};codec->thread_count=1;
    if(format->oformat->flags&AVFMT_GLOBALHEADER)codec->flags|=AV_CODEC_FLAG_GLOBAL_HEADER;
    if(avcodec_open2(codec,encoder,NULL)<0||codec->frame_size<=0||codec->frame_size>16000)goto done;
    AVStream *stream=avformat_new_stream(format,NULL);if(!stream)goto done;
    stream->time_base=codec->time_base;
    if(avcodec_parameters_from_context(stream->codecpar,codec)<0)goto done;
    io_buf=av_malloc(4096U);if(!io_buf)goto done;
    io=avio_alloc_context(io_buf,4096,1,&b,NULL,write_packet,NULL);if(!io)goto done;
    io_buf=NULL;format->pb=io;format->flags|=AVFMT_FLAG_CUSTOM_IO;io->seekable=0;
    if(avformat_write_header(format,NULL)<0)goto done;
    pkt=av_packet_alloc();if(!pkt)goto done;
    for(int at=0;at<16000;){
        int count=codec->frame_size;if(count>16000-at)count=16000-at;
        if(count!=codec->frame_size&&!(encoder->capabilities&AV_CODEC_CAP_SMALL_LAST_FRAME))goto done;
        if(!active(&b))goto done;
        frame=av_frame_alloc();if(!frame)goto done;
        frame->nb_samples=count;frame->format=codec->sample_fmt;frame->sample_rate=16000;frame->pts=at;
        if(av_channel_layout_copy(&frame->ch_layout,&codec->ch_layout)<0||
           av_frame_get_buffer(frame,0)<0||!frame->data[0])goto done;
        memset(frame->data[0],0,(size_t)count*2U);
        if(avcodec_send_frame(codec,frame)<0||!drain(codec,format,stream,pkt,&b,false))goto done;
        av_frame_free(&frame);at+=count;
    }
    if(!active(&b)||avcodec_send_frame(codec,NULL)<0||!drain(codec,format,stream,pkt,&b,true)||
       av_write_trailer(format)<0)goto done;
    avio_flush(io);
    if(io->error<0||!active(&b)||b.n<4U||memcmp(b.data,"fLaC",4))goto done;
    *out=b.data;*length=b.n;b.data=NULL;ok=true;
done:
    av_frame_free(&frame);av_packet_free(&pkt);avcodec_free_context(&codec);
    if(format)format->pb=NULL;
    if(io){av_freep(&io->buffer);avio_context_free(&io);}
    av_free(io_buf);if(format)avformat_free_context(format);free(b.data);return ok;
#endif
}
