/* Strict JSON cursor for the wireless import and system-time bodies.
 * Included once into remote.c (via looks.h / system_time.h) and by the
 * host-side verification harness. Object-shape rules (which keys, ranges)
 * stay with each endpoint; this header only guarantees decoding:
 *  - strings: JSON escapes incl. \uXXXX surrogate pairs, raw bytes must be
 *    valid UTF-8, unescaped control characters and embedded NUL rejected;
 *  - integers: plain decimal only (no fraction/exponent, no leading zeros,
 *    no "-0"), int64 range checked.
 * Decoded strings are malloc'd, NUL-terminated, and reported with their byte
 * length so callers never trust the terminator alone. */
#ifndef NX300M_WIRE_JSON_H
#define NX300M_WIRE_JSON_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct jw_cursor { const char *p,*end; };

static void jw_space(struct jw_cursor *c) {
    while (c->p<c->end && (*c->p==' '||*c->p=='\t'||*c->p=='\n'||*c->p=='\r')) c->p++;
}
static int jw_expect(struct jw_cursor *c,char expected) {
    jw_space(c);
    if (c->p>=c->end || *c->p!=expected) return 0;
    c->p++;return 1;
}
static int jw_at_end(struct jw_cursor *c) {
    jw_space(c);return c->p>=c->end;
}
/* Validate one raw multi-byte UTF-8 sequence starting at *pp (lead >=0x80).
 * On success advances *pp past it and returns its code point. */
static int jw_utf8_next(const char **pp,const char *end,unsigned int *out) {
    const unsigned char *p=(const unsigned char *)*pp;
    unsigned int cp;int extra;
    if (p[0]>=0xc2 && p[0]<=0xdf) { cp=p[0]&0x1f;extra=1; }
    else if (p[0]>=0xe0 && p[0]<=0xef) { cp=p[0]&0x0f;extra=2; }
    else if (p[0]>=0xf0 && p[0]<=0xf4) { cp=p[0]&0x07;extra=3; }
    else return 0;
    if ((size_t)(end-(const char *)p)<(size_t)extra+1) return 0;
    for (int i=1;i<=extra;i++) {
        if ((p[i]&0xc0)!=0x80) return 0;
        cp=(cp<<6)|(p[i]&0x3f);
    }
    if ((extra==1&&cp<0x80)||(extra==2&&cp<0x800)||(extra==3&&cp<0x10000) ||
        cp>0x10ffff || (cp>=0xd800&&cp<=0xdfff)) return 0;
    *pp=(const char *)p+extra+1;*out=cp;return 1;
}
static int jw_putc(char **buf,size_t *len,size_t *cap,char value) {
    if (*len+2>*cap) {
        size_t grown=*cap?*cap*2:64;
        char *next=realloc(*buf,grown);
        if (!next) return 0;
        *buf=next;*cap=grown;
    }
    (*buf)[(*len)++]=value;return 1;
}
static int jw_put_utf8(char **buf,size_t *len,size_t *cap,unsigned int cp) {
    if (cp<0x80) return jw_putc(buf,len,cap,(char)cp);
    if (cp<0x800) return jw_putc(buf,len,cap,(char)(0xc0|(cp>>6))) &&
        jw_putc(buf,len,cap,(char)(0x80|(cp&0x3f)));
    if (cp<0x10000) return jw_putc(buf,len,cap,(char)(0xe0|(cp>>12))) &&
        jw_putc(buf,len,cap,(char)(0x80|((cp>>6)&0x3f))) &&
        jw_putc(buf,len,cap,(char)(0x80|(cp&0x3f)));
    return jw_putc(buf,len,cap,(char)(0xf0|(cp>>18))) &&
        jw_putc(buf,len,cap,(char)(0x80|((cp>>12)&0x3f))) &&
        jw_putc(buf,len,cap,(char)(0x80|((cp>>6)&0x3f))) &&
        jw_putc(buf,len,cap,(char)(0x80|(cp&0x3f)));
}
static int jw_hex4(struct jw_cursor *c,unsigned int *out) {
    if ((size_t)(c->end-c->p)<4) return 0;
    unsigned int value=0;
    for (int i=0;i<4;i++) {
        char ch=c->p[i];unsigned int digit;
        if (ch>='0'&&ch<='9') digit=(unsigned int)(ch-'0');
        else if (ch>='a'&&ch<='f') digit=(unsigned int)(ch-'a'+10);
        else if (ch>='A'&&ch<='F') digit=(unsigned int)(ch-'A'+10);
        else return 0;
        value=(value<<4)|digit;
    }
    c->p+=4;*out=value;return 1;
}
/* Parse a JSON string at the cursor. Decoded length cap is body's own bound
 * (callers pass bodies <=64 KiB); every failure frees the partial buffer. */
static int jw_string(struct jw_cursor *c,char **out,size_t *out_len) {
    *out=NULL;*out_len=0;
    jw_space(c);
    if (c->p>=c->end || *c->p!='"') return 0;
    c->p++;
    char *buf=NULL;size_t len=0,cap=0;
    while (c->p<c->end) {
        unsigned char ch=(unsigned char)*c->p;
        if (ch=='"') {
            c->p++;
            if (!buf) { buf=malloc(1);if (!buf) return 0; }
            buf[len]=0;*out=buf;*out_len=len;return 1;
        }
        if (ch=='\\') {
            c->p++;
            if (c->p>=c->end) goto fail;
            char esc=*c->p++;
            unsigned int cp;
            switch (esc) {
            case '"': cp='"';break;
            case '\\': cp='\\';break;
            case '/': cp='/';break;
            case 'b': cp='\b';break;
            case 'f': cp='\f';break;
            case 'n': cp='\n';break;
            case 'r': cp='\r';break;
            case 't': cp='\t';break;
            case 'u':
                if (!jw_hex4(c,&cp)) goto fail;
                if (cp>=0xd800&&cp<=0xdbff) {
                    unsigned int low;
                    if ((size_t)(c->end-c->p)<2 || c->p[0]!='\\' || c->p[1]!='u') goto fail;
                    c->p+=2;
                    if (!jw_hex4(c,&low) || low<0xdc00 || low>0xdfff) goto fail;
                    cp=0x10000+((cp-0xd800)<<10)+(low-0xdc00);
                } else if (cp>=0xdc00&&cp<=0xdfff) goto fail;
                break;
            default: goto fail;
            }
            if (!cp) goto fail;   /* embedded NUL: text fields stay C strings */
            if (!jw_put_utf8(&buf,&len,&cap,cp)) goto fail;
            continue;
        }
        if (ch<0x20) goto fail;
        if (ch<0x80) {
            c->p++;
            if (!jw_putc(&buf,&len,&cap,(char)ch)) goto fail;
            continue;
        }
        const char *start=c->p;unsigned int cp;
        if (!jw_utf8_next(&c->p,c->end,&cp)) goto fail;
        size_t count=(size_t)(c->p-start);
        for (size_t i=0;i<count;i++) if (!jw_putc(&buf,&len,&cap,start[i])) goto fail;
    }
fail:
    free(buf);return 0;
}
/* Parse one strict JSON integer (optional '-', digits, no leading zero,
 * not "-0", no fraction/exponent). The following delimiter is the caller's. */
static int jw_integer(struct jw_cursor *c,long long *out) {
    jw_space(c);
    const char *p=c->p,*end=c->end;
    int negative=0;
    if (p<end && *p=='-') { negative=1;p++; }
    if (p>=end || *p<'0' || *p>'9') return 0;
    if (*p=='0' && p+1<end && p[1]>='0' && p[1]<='9') return 0;
    unsigned long long magnitude=0;
    while (p<end && *p>='0' && *p<='9') {
        unsigned int digit=(unsigned int)(*p-'0');
        if (magnitude>(18446744073709551615ULL-digit)/10ULL) return 0;
        magnitude=magnitude*10ULL+digit;p++;
    }
    if (negative && magnitude==0) return 0;
    if (p<end && (*p=='.' || *p=='e' || *p=='E')) return 0;
    if (!negative && magnitude>9223372036854775807ULL) return 0;
    if (negative && magnitude>9223372036854775808ULL) return 0;
    *out=negative?(magnitude==9223372036854775808ULL?(-9223372036854775807LL-1):-(long long)magnitude):(long long)magnitude;
    c->p=p;return 1;
}
#endif
