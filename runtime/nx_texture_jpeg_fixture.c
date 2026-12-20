/* Standalone ARM fixture for nx_texture_jpeg_recode. It builds its own
 * synthetic stock-quant JPEGs through nx300m_jpeg_cpu_encode (its own
 * producer and token mappings, like jpeg_encode_probe.c), then exercises
 * the real decode -> texture -> encode re-save entry and the plane-level
 * entry. It never touches a camera buffer, physical address, or card. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "jpeg_cpu_adapter.h"
#include "nx_texture.h"
#include "nx_texture_jpeg.h"
extern int __lxstat64(int,const char *,struct stat64 *);

enum { W=64,H=48,P=80,CAP=262144 };
static unsigned char ybuf[P*H+16],uvbuf[P*H+16],outbuf[CAP+16];
static struct { uint32_t token;unsigned char *data;uint32_t bytes;int writable; } entries[3];
#define TOK_Y 0x10000000u
#define TOK_UV 0x20000000u
#define TOK_OUT 0x30000000u
static void *fix_map(uint32_t a,uint32_t n,int writable) {
    for(unsigned i=0;i<3;i++)
        if(a>=entries[i].token && a-entries[i].token<=entries[i].bytes &&
                n<=entries[i].bytes-(a-entries[i].token) &&
                (!writable || entries[i].writable))
            return entries[i].data+(a-entries[i].token);
    return NULL;
}
static int fix_ready(const struct nx300m_jpeg_task *t) {
    return t && t->y_even==TOK_Y && t->pack_type==0 ? NX_JPEG_INPUT_CBCR : 0;
}
static size_t make_source(unsigned subsample_y, unsigned char *dst, size_t cap) {
    (void)cap;
    memset(ybuf,0xa5,sizeof ybuf);memset(uvbuf,0xa5,sizeof uvbuf);
    memset(outbuf,0xa5,sizeof outbuf);
    unsigned uv_rows=H/subsample_y;
    for(unsigned row=0;row<H;row++)
        for(unsigned x=0;x<W;x++) ybuf[row*P+x]=(unsigned char)(32+(x*3+row*5)%192);
    for(unsigned row=0;row<uv_rows;row++)
        for(unsigned x=0;x<W/2;x++) {
            uvbuf[row*P+2*x]=(unsigned char)(64+(x*3+row*7)%128);
            uvbuf[row*P+2*x+1]=(unsigned char)(64+(x*7+row*3)%128);
        }
    entries[0]=(typeof(entries[0])){TOK_Y,ybuf,P*H,0};
    entries[1]=(typeof(entries[0])){TOK_UV,uvbuf,P*uv_rows,0};
    entries[2]=(typeof(entries[0])){TOK_OUT,outbuf,CAP,1};
    struct nx300m_jpeg_task t;
    memset(&t,0,sizeof t);
    t.width=W;t.height=H;t.y_even=TOK_Y;t.cb_even=TOK_UV;
    t.stride_y=P;t.stride_c=P;t.output=TOK_OUT;
    t.ycc_type=subsample_y==2?1:0;t.pack_type=0;t.quality=1;t.timeout=2000;
    struct nx300m_jpeg_memory_ops ops={fix_map,fix_ready};
    struct nx300m_jpeg_cpu_result result;
    if(nx300m_jpeg_cpu_encode(&t,CAP,&ops,0,&result)) return 0;
    memcpy(dst,outbuf,t.size);
    return t.size;
}
static unsigned sof_sampling(const unsigned char *jpg,size_t len) {
    /* Return comp0 sampling byte (H<<4|V) from the first SOF0/SOF1. */
    size_t at=2;
    while(at+4<=len) {
        if(jpg[at]!=0xff) return 0;
        unsigned marker=jpg[at+1];
        uint32_t length=((uint32_t)jpg[at+2]<<8)|jpg[at+3];
        if(marker==0xc0 || marker==0xc1) return length>=11?jpg[at+11]:0;
        if(length<2 || at+2+length>len) return 0;
        at+=2+length;
    }
    return 0;
}
static int has_marker(const unsigned char *jpg,size_t len,unsigned marker) {
    size_t at=2;
    while(at+4<=len) {
        if(jpg[at]!=0xff) return 0;
        if(jpg[at+1]==marker) return 1;
        if(jpg[at+1]==0xda) return 0;
        uint32_t length=((uint32_t)jpg[at+2]<<8)|jpg[at+3];
        if(length<2 || at+2+length>len) return 0;
        at+=2+length;
    }
    return 0;
}
int main(int argc,char **argv) {
    if(argc!=2) return 2;
    const char *dir=argv[1];
    /* fx: white soft=2, strength 5, grain 2, size mid=1, halo 1, sharp +5 (field 10) */
    const unsigned fx=2u|(5u<<2)|(2u<<6)|(1u<<8)|(1u<<10)|(10u<<12);
    if(!nx_tex_valid(fx) || !nx_tex_active(fx)) return 10;
    static unsigned char source[CAP],with_app[CAP+64];
    unsigned char *out=NULL;size_t out_len=0;
    for(unsigned sub=1;sub<=2;sub++) {
        size_t src_len=make_source(sub,source,sizeof source);
        if(!src_len || source[0]!=0xff || source[1]!=0xd8) return 11;
        unsigned want_sampling=sub==2?0x22:0x21;
        if(sof_sampling(source,src_len)!=want_sampling) return 12;
        /* Active recode at stock quality 1: must differ and stay valid. */
        if(nx_texture_jpeg_recode(source,src_len,fx,12345u,1u,0,&out,&out_len)) return 13;
        if(!out || out_len<4 || out[0]!=0xff || out[1]!=0xd8 ||
                out[out_len-2]!=0xff || out[out_len-1]!=0xd9) return 14;
        if(out_len==src_len && !memcmp(out,source,src_len)) return 15;
        if(sof_sampling(out,out_len)!=want_sampling) return 16;
        free(out);out=NULL;out_len=0;
        /* IJG quality path. */
        if(nx_texture_jpeg_recode(source,src_len,fx,999u,90u,0,&out,&out_len)) return 17;
        if(!out || out_len<4) return 18;
        free(out);out=NULL;out_len=0;
        /* Inactive fx=0: byte-identical copy. */
        if(nx_texture_jpeg_recode(source,src_len,0,1u,1u,0,&out,&out_len)) return 19;
        if(!out || out_len!=src_len || memcmp(out,source,src_len)) return 20;
        free(out);out=NULL;out_len=0;
    }
    /* Invalid fx (strength field 15): rejected, outputs cleared. */
    size_t src_len=make_source(2,source,sizeof source);
    if(!src_len) return 21;
    unsigned char sentinel=0x77;out=&sentinel;out_len=77;
    if(nx_texture_jpeg_recode(source,src_len,15u<<2,1u,1u,0,&out,&out_len)!=-22) return 22;
    if(out!=NULL || out_len!=0) return 23;
    /* Corrupt SOI: rejected. */
    source[1]=0x00;
    if(nx_texture_jpeg_recode(source,src_len,fx,1u,1u,0,&out,&out_len)==0) return 24;
    if(out!=NULL || out_len!=0) return 25;
    source[1]=0xd8;
    /* APP1 insertion only when requested. */
    memcpy(with_app,source,2);
    memcpy(with_app+2,"\xff\xe1\x00\x10" "Exif\x00\x00FIXTURE!",18);
    memcpy(with_app+20,source+2,src_len-2);
    if(nx_texture_jpeg_recode(with_app,src_len+18,fx,7u,1u,0,&out,&out_len)) return 26;
    if(has_marker(out,out_len,0xe1)) return 27;
    free(out);out=NULL;out_len=0;
    if(nx_texture_jpeg_recode(with_app,src_len+18,fx,7u,1u,
                              NX_TEXTURE_JPEG_COPY_APP,&out,&out_len)) return 28;
    if(!has_marker(out,out_len,0xe1)) return 29;
    free(out);out=NULL;out_len=0;
    /* Plane-level entry: padding untouched, rejects leave planes untouched. */
    enum { PW=32,PH=32,PS=48 };
    static unsigned char py[PS*PH],puv[PS*PH],before[PS*PH];
    memset(py,0xa5,sizeof py);memset(puv,0xa5,sizeof puv);
    for(unsigned r=0;r<PH;r++) for(unsigned x=0;x<PW;x++) {
        py[r*PS+x]=(unsigned char)(40+x*4+r*3);
        puv[r*PS+x]=(unsigned char)(70+x*2+r);
    }
    if(nx_texture_jpeg_apply_yuv(fx,py,puv,PW,PH,PS,2,4242u)) return 30;
    for(unsigned r=0;r<PH;r++)
        for(unsigned x=PW;x<PS;x++)
            if(py[r*PS+x]!=0xa5 || puv[r*PS+x]!=0xa5) return 31;
    memcpy(before,py,sizeof py);
    if(nx_texture_jpeg_apply_yuv(fx,py,puv,PW,PH,PS,3,1u)!=-95) return 32;
    if(memcmp(before,py,sizeof py)) return 33;
    if(nx_texture_jpeg_apply_yuv(fx,py,puv,PW+1,PH,PS,2,1u)!=-22) return 34;
    if(memcmp(before,py,sizeof py)) return 35;
    /* File entry: same-path rejection + a real round trip in the out dir. */
    char in_path[512],out_path[512];
    snprintf(in_path,sizeof in_path,"%s/texture-jpeg-in.jpg",dir);
    snprintf(out_path,sizeof out_path,"%s/texture-jpeg-out.jpg",dir);
    FILE *f=fopen(in_path,"wb");
    if(!f || fwrite(source,1,src_len,f)!=src_len || fclose(f)!=0) return 40;
    remove(out_path); /* prior probe runs leave the output behind */
    if(nx_texture_jpeg_recode_file(in_path,in_path,fx,5u,1u,0)!=-22) return 41;
    if(nx_texture_jpeg_recode_file(in_path,out_path,fx,5u,1u,0)) return 42;
    if(nx_texture_jpeg_recode_file(in_path,out_path,fx,5u,1u,0)!=-17) return 45;
    /* Existing sentinel file: rejected and content untouched. */
    char victim_path[512],link_path[512],fresh_path[512];
    snprintf(victim_path,sizeof victim_path,"%s/texture-jpeg-victim.jpg",dir);
    snprintf(link_path,sizeof link_path,"%s/texture-jpeg-link.jpg",dir);
    snprintf(fresh_path,sizeof fresh_path,"%s/texture-jpeg-fresh.jpg",dir);
    f=fopen(victim_path,"wb");
    if(!f || fwrite("KEEP",1,4,f)!=4 || fclose(f)!=0) return 46;
    if(nx_texture_jpeg_recode_file(in_path,victim_path,fx,5u,1u,0)!=-17) return 47;
    f=fopen(victim_path,"rb");
    if(!f) return 48;
    { char keep[5]={0,0,0,0,0};
      if(fread(keep,1,4,f)!=4 || memcmp(keep,"KEEP",4)) return 49; }
    fclose(f);
    /* Dangling symlink at the target name: O_EXCL|O_NOFOLLOW must refuse
     * it (-17) without creating the target or replacing the link. */
    remove(link_path);
    if(symlink("no-such-target-xyz",link_path)) return 50;
    if(nx_texture_jpeg_recode_file(in_path,link_path,fx,5u,1u,0)!=-17) return 51;
    { struct stat64 st;
      if(__lxstat64(3,link_path,&st) || !S_ISLNK(st.st_mode)) return 52; }
    if(access(link_path,0)==0) return 53;
    /* A failure before creation leaves no output file behind. */
    remove(fresh_path);
    if(nx_texture_jpeg_recode_file(in_path,fresh_path,15u<<2,5u,1u,0)!=-22) return 54;
    { struct stat64 st;
      if(__lxstat64(3,fresh_path,&st)==0) return 55; }
    f=fopen(out_path,"rb");
    if(!f) return 43;
    unsigned char head[2];
    if(fread(head,1,2,f)!=2 || head[0]!=0xff || head[1]!=0xd8) return 44;
    fclose(f);
    printf("{\"recode_420\":true,\"recode_422\":true,\"ijg_quality\":true,"
           "\"inactive_identity_copy\":true,\"invalid_fx_rejected\":true,"
           "\"corrupt_rejected\":true,\"app_copy_flag\":true,"
           "\"apply_yuv_padding_untouched\":true,\"apply_yuv_rejects_untouched\":true,"
           "\"file_round_trip\":true,\"existing_target_rejected\":true,"
           "\"existing_content_preserved\":true,\"dangling_symlink_rejected\":true,"
           "\"failure_leaves_no_output\":true}\n");
    return 0;
}
