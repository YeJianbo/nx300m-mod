/* Wireless single-look import (W01 protocol, W02 camera publish).
 *
 * Depends only on lut_engine_shared.h (catalogue, engine lock helpers and
 * the exFAT-safe publish machinery) so the host verification harness can
 * link the same code against a temporary card root. The HTTP glue that maps
 * results to status codes lives in looks.h (lk_import_request).
 *
 * Protocol (POST /api/v1/looks/import, authenticated by the global gate):
 *   {"version":"<16 hex order_version>",
 *    "id":"<nx_lut_id_valid, not nx-blend-/nx-tune-/base>",
 *    "label":"<1..191 bytes, no control/'|' (nx_lut_manage_label)>",
 *    "table_base64":"<canonical base64, decodes to 4380 B>",
 *    "composed_table_base64":"<canonical base64, decodes to 4380 B>",
 *    "look_json":"<optional file content, <=16384 B, JSON object text>",
 *    "baseline_crc32":"<8 lower hex CRC32 of the card baseline table>"}
 * Both tables must satisfy the on-card d4lut rules (2190 little-endian u16,
 * each <=1023, per-channel pad word zero). Source .cube is not transferred
 * in v1; the two tables are authoritative. When look_json is absent the
 * camera writes a minimal deterministic look.json, so an identical retry
 * compares equal byte for byte.
 *
 * Idempotency: an id that already exists with byte-identical tables and
 * look.json (and the same catalogue label) is a success without any write,
 * even when the caller's version predates the first import. The same id
 * with different content is refused, never overwritten. A complete look
 * directory left by a crash between directory rename and catalogue publish
 * is adopted by an identical retry, unless the catalogue is already full:
 * adoption then refuses like any other new row (LK_IMPORT_ERR_CATALOG_FULL)
 * and keeps the directory for a later retry. The baseline CRC is compared under the
 * engine lock against looks/nx300-adjust-base/table-stock3d.d4lut before
 * anything is written: a mismatch is refused, an unavailable or invalid
 * baseline is an explicit error, never a silent pass. A successful new
 * publish rewrites /var/run/nx300m-lut-catalog.changed with the new
 * order_version (best effort; its failure never rolls the publish back).
 * Directory-entry durability follows nx_lut_pub_publish: when fsync of
 * the looks directory cannot be confirmed after the staging rename (or
 * before adopting an orphan directory), looks.txt is not published and
 * the complete directory is kept for the adoption retry. */
#ifndef NX300M_LOOK_IMPORT_H
#define NX300M_LOOK_IMPORT_H
#include <sys/statvfs.h>
#include "wire_json.h"
#include "../lut_engine_shared.h"

#define LK_IMPORT_BODY_MAX 65536
#define LK_IMPORT_LOOK_JSON_MAX 16384
enum lk_import_parse_code {
    LK_IMPORT_PARSE_OK=0,LK_IMPORT_PARSE_BODY,LK_IMPORT_PARSE_ID,
    LK_IMPORT_PARSE_LABEL,LK_IMPORT_PARSE_VERSION,LK_IMPORT_PARSE_TABLE,
    LK_IMPORT_PARSE_BASELINE
};
enum lk_import_result {
    LK_IMPORT_DONE_NEW=0,LK_IMPORT_DONE_EXISTING,LK_IMPORT_ERR_VERSION_MISMATCH,
    LK_IMPORT_ERR_ID_EXISTS,LK_IMPORT_ERR_CATALOG_INVALID,LK_IMPORT_ERR_CATALOG_FULL,
    LK_IMPORT_ERR_TABLE_INVALID,LK_IMPORT_ERR_NO_SPACE,LK_IMPORT_ERR_WRITE_FAILED,
    LK_IMPORT_ERR_DURABILITY_UNCONFIRMED,LK_IMPORT_ERR_BUSY,
    LK_IMPORT_ERR_BASELINE_MISMATCH,LK_IMPORT_ERR_BASELINE_UNAVAILABLE
};
struct lk_import_request {
    char version[17],id[64],label[192],baseline_crc32[9];
    unsigned char table[NX_LUT_TABLE_BYTES],composed[NX_LUT_TABLE_BYTES];
    char *look_json;size_t look_json_len;int has_look_json;
};
static void lk_import_request_dispose(struct lk_import_request *req) {
    free(req->look_json);req->look_json=NULL;req->look_json_len=0;req->has_look_json=0;
}
static int lk_import_version_valid(const char *value) {
    if (strlen(value)!=16) return 0;
    for (int i=0;i<16;i++) if (!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f'))) return 0;
    return 1;
}
static int lk_import_crc32_hex_valid(const char *value) {
    if (strlen(value)!=8) return 0;
    for (int i=0;i<8;i++) if (!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f'))) return 0;
    return 1;
}
/* Standard CRC-32 (IEEE 802.3, reflected) as used by the baseline query. */
static unsigned int lk_import_crc32(const unsigned char *data,size_t len) {
    unsigned int crc=0xffffffffU;
    for (size_t i=0;i<len;i++) {
        crc^=data[i];
        for (int k=0;k<8;k++) crc=(crc>>1)^((crc&1)?0xedb88320U:0U);
    }
    return crc^0xffffffffU;
}
static int lk_import_id_reserved(const char *id) {
    return !strcmp(id,NX_LUT_BASE_ID) ||
        !strncmp(id,"nx-blend-",9) || !strncmp(id,"nx-tune-",8);
}
/* The on-card rules, on raw bytes: little-endian u16 words, 10-bit range,
 * each channel's pad word zero. Identical verdict to nx_lut_table_valid()
 * on the little-endian camera and on a little-endian host. */
static int lk_import_table_bytes_valid(const unsigned char *data,size_t size) {
    if (size!=(size_t)NX_LUT_TABLE_BYTES) return 0;
    for (unsigned i=0;i<NX_LUT_TABLE_WORDS;i++) {
        unsigned int word=(unsigned int)data[2*i]|((unsigned int)data[2*i+1]<<8);
        if (word>1023 || (i%NX_LUT_CHANNEL_WORDS==NX_LUT_CHANNEL_WORDS-1 && word)) return 0;
    }
    return 1;
}
static int lk_import_b64_value(char ch) {
    if (ch>='A'&&ch<='Z') return ch-'A';
    if (ch>='a'&&ch<='z') return ch-'a'+26;
    if (ch>='0'&&ch<='9') return ch-'0'+52;
    if (ch=='+') return 62;
    if (ch=='/') return 63;
    return -1;
}
/* Canonical base64 only: exact encoded length for the expected byte count,
 * padding (0..2) only as the final characters, unused tail bits zero. */
static int lk_import_b64_decode(const char *text,size_t text_len,unsigned char *out,size_t expect_len) {
    size_t groups=(expect_len+2)/3,encoded=groups*4;
    if (text_len!=encoded) return 0;
    size_t padding=expect_len%3==0?0:3-(expect_len%3);
    for (size_t i=0;i<encoded;i++) {
        char ch=text[i];int tail_pad=i>=encoded-padding;
        if (tail_pad) { if (ch!='=') return 0;continue; }
        if (lk_import_b64_value(ch)<0) return 0;
    }
    if (padding==1 && (lk_import_b64_value(text[encoded-2])&3)) return 0;
    if (padding==2 && (lk_import_b64_value(text[encoded-3])&15)) return 0;
    size_t produced=0;
    for (size_t g=0;g<groups;g++) {
        const char *q=text+g*4;
        unsigned int triple=0;
        for (int i=0;i<4;i++) triple=(triple<<6)|(q[i]=='='?0:(unsigned int)lk_import_b64_value(q[i]));
        unsigned char bytes[3]={(unsigned char)(triple>>16),(unsigned char)(triple>>8),(unsigned char)triple};
        size_t take=g==groups-1?expect_len-produced:3;
        if (take>3) return 0;
        memcpy(out+produced,bytes,take);produced+=take;
    }
    return produced==expect_len;
}
/* Canonical base64 with padding and no line breaks. */
static int lk_import_b64_encode(const unsigned char *data,size_t len,char *out,size_t cap) {
    static const char chars[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (cap<((len+2)/3)*4+1) return 0;
    size_t produced=0;
    for (size_t i=0;i<len;i+=3) {
        unsigned int a=data[i],b=i+1<len?data[i+1]:0,c=i+2<len?data[i+2]:0;
        unsigned int triple=(a<<16)|(b<<8)|c;
        out[produced++]=chars[(triple>>18)&63];
        out[produced++]=chars[(triple>>12)&63];
        out[produced++]=i+1<len?chars[(triple>>6)&63]:'=';
        out[produced++]=i+2<len?chars[triple&63]:'=';
    }
    out[produced]=0;return 1;
}
static int lk_import_look_json_shape(const char *text,size_t len) {
    if (len<2 || len>LK_IMPORT_LOOK_JSON_MAX) return 0;
    size_t first=0,last=len;
    while (first<len && (text[first]==' '||text[first]=='\t'||text[first]=='\r'||text[first]=='\n')) first++;
    while (last>first && (text[last-1]==' '||text[last-1]=='\t'||text[last-1]=='\r'||text[last-1]=='\n')) last--;
    if (last-first<2 || text[first]!='{' || text[last-1]!='}') return 0;
    for (size_t i=0;i<len;i++) {
        unsigned char ch=(unsigned char)text[i];
        if (!ch || (ch<32 && ch!='\t' && ch!='\n' && ch!='\r')) return 0;
    }
    return 1;
}
/* Strict body parse. On failure req may hold a look_json allocation only
 * when the failure came after it; lk_import_request_dispose clears it. */
static int lk_import_parse(const char *body,size_t len,struct lk_import_request *req) {
    memset(req,0,sizeof *req);
    if (!body || len<2 || len>LK_IMPORT_BODY_MAX) return LK_IMPORT_PARSE_BODY;
    struct jw_cursor c={body,body+len};
    unsigned seen=0;int code=LK_IMPORT_PARSE_BODY;
    if (!jw_expect(&c,'{')) return code;
    jw_space(&c);
    if (c.p<c.end && *c.p=='}') return code;
    for (;;) {
        char *key=NULL;size_t key_len=0;
        if (!jw_string(&c,&key,&key_len)) goto done;
        int field=!strcmp(key,"version")?0:!strcmp(key,"id")?1:!strcmp(key,"label")?2:
            !strcmp(key,"table_base64")?3:!strcmp(key,"composed_table_base64")?4:
            !strcmp(key,"look_json")?5:!strcmp(key,"baseline_crc32")?6:-1;
        if (field<0 || !jw_expect(&c,':')) { free(key);goto done; }
        free(key);
        if (field==0) {
            char *value=NULL;size_t vlen=0;
            if ((seen&1U) || !jw_string(&c,&value,&vlen)) { free(value);code=LK_IMPORT_PARSE_BODY;goto done; }
            if (vlen!=16 || !lk_import_version_valid(value)) { free(value);code=LK_IMPORT_PARSE_VERSION;goto done; }
            memcpy(req->version,value,17);free(value);seen|=1U;
        } else if (field==1) {
            char *value=NULL;size_t vlen=0;
            if ((seen&2U) || !jw_string(&c,&value,&vlen)) { free(value);code=LK_IMPORT_PARSE_BODY;goto done; }
            if (vlen>=sizeof req->id || !nx_lut_id_valid(value) || lk_import_id_reserved(value)) {
                free(value);code=LK_IMPORT_PARSE_ID;goto done;
            }
            strcpy(req->id,value);free(value);seen|=2U;
        } else if (field==2) {
            char *value=NULL;size_t vlen=0;
            if ((seen&4U) || !jw_string(&c,&value,&vlen)) { free(value);code=LK_IMPORT_PARSE_BODY;goto done; }
            if (vlen>=sizeof req->label || !nx_lut_manage_label(value)) {
                free(value);code=LK_IMPORT_PARSE_LABEL;goto done;
            }
            strcpy(req->label,value);free(value);seen|=4U;
        } else if (field==3 || field==4) {
            int composed=field==4;
            unsigned bit=composed?16U:8U;
            char *value=NULL;size_t vlen=0;
            if ((seen&bit) || !jw_string(&c,&value,&vlen)) { free(value);code=LK_IMPORT_PARSE_BODY;goto done; }
            unsigned char *dst=composed?req->composed:req->table;
            int ok=lk_import_b64_decode(value,vlen,dst,NX_LUT_TABLE_BYTES) &&
                lk_import_table_bytes_valid(dst,NX_LUT_TABLE_BYTES);
            free(value);
            if (!ok) { code=LK_IMPORT_PARSE_TABLE;goto done; }
            seen|=bit;
        } else if (field==5) {
            char *value=NULL;size_t vlen=0;
            if ((seen&32U) || !jw_string(&c,&value,&vlen)) { free(value);code=LK_IMPORT_PARSE_BODY;goto done; }
            if (!lk_import_look_json_shape(value,vlen)) { free(value);code=LK_IMPORT_PARSE_BODY;goto done; }
            req->look_json=value;req->look_json_len=vlen;req->has_look_json=1;seen|=32U;
        } else if (field==6) {
            char *value=NULL;size_t vlen=0;
            if ((seen&64U) || !jw_string(&c,&value,&vlen)) { free(value);code=LK_IMPORT_PARSE_BODY;goto done; }
            if (vlen!=8 || !lk_import_crc32_hex_valid(value)) {
                free(value);code=LK_IMPORT_PARSE_BASELINE;goto done;
            }
            memcpy(req->baseline_crc32,value,9);free(value);seen|=64U;
        }
        jw_space(&c);
        if (c.p<c.end && *c.p=='}') { c.p++;break; }
        if (!jw_expect(&c,',')) goto done;
    }
    if ((seen&95U)!=95U || !jw_at_end(&c)) goto done;
    return LK_IMPORT_PARSE_OK;
done:
    return code;
}
/* Deterministic minimal metadata for imports without look_json. Fixed field
 * order and escaping keep an identical retry byte-identical on disk. */
static int lk_import_synthesize_look_json(const char *id,const char *label,char *out,size_t cap,size_t *out_len) {
    char escaped[768];size_t used=0;
    for (const unsigned char *p=(const unsigned char *)label;*p;p++) {
        char piece[8];
        if (*p=='"' || *p=='\\') snprintf(piece,sizeof piece,"\\%c",*p);
        else if (*p<32) snprintf(piece,sizeof piece,"\\u%04x",*p);
        else piece[0]=(char)*p,piece[1]=0;
        size_t plen=strlen(piece);
        if (used+plen+1>sizeof escaped) return 0;
        memcpy(escaped+used,piece,plen);used+=plen;
    }
    escaped[used]=0;
    int n=snprintf(out,cap,"{\"id\":\"%s\",\"label\":\"%s\",\"source_kind\":\"wireless-import\","
        "\"input_space\":\"srgb\",\"output_space\":\"srgb\","
        "\"native_table\":\"table.d4lut\",\"native_stock_3d_table\":\"table-stock3d.d4lut\","
        "\"native_format\":{\"grid\":9,\"channels\":3,\"bits\":10,\"bytes\":%d}}\n",
        id,escaped,NX_LUT_TABLE_BYTES);
    if (n<0 || (size_t)n>=cap) return 0;
    *out_len=(size_t)n;return 1;
}
static const char *lk_import_expected_look_json(const struct lk_import_request *req,
        char synthesized[1024],size_t *len) {
    if (req->has_look_json) { *len=req->look_json_len;return req->look_json; }
    *len=0;
    return lk_import_synthesize_look_json(req->id,req->label,synthesized,1024,len)?synthesized:NULL;
}
static int lk_import_write_new(const char *path,const unsigned char *data,size_t len,int *err) {
    *err=0;
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0644);
    if (fd<0) { *err=errno;return 0; }
    size_t done=0;int ok=1;
    while (done<len) {
        ssize_t wrote=write(fd,data+done,len-done);
        if (wrote<0) { if (errno==EINTR) continue;*err=errno;ok=0;break; }
        if (!wrote) { *err=EIO;ok=0;break; }
        done+=(size_t)wrote;
    }
    if (ok && fsync(fd)) { *err=errno;ok=0; }
    if (close(fd) && ok) { *err=errno;ok=0; }
    if (!ok) unlink(path);
    return ok;
}
static int lk_import_read_file(const char *path,unsigned char **out,size_t *len,size_t max_len) {
    *out=NULL;*len=0;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return 0;
    struct stat state;int ok=!fstat(fd,&state)&&S_ISREG(state.st_mode)&&
        state.st_size>=0&&(unsigned long long)state.st_size<=(unsigned long long)max_len;
    unsigned char *buffer=NULL;size_t used=0;
    if (ok) {
        buffer=malloc((size_t)state.st_size? (size_t)state.st_size:1);
        ok=buffer!=NULL;
    }
    while (ok && used<(size_t)state.st_size) {
        ssize_t got=read(fd,buffer+used,(size_t)state.st_size-used);
        if (got<0) { if (errno==EINTR) continue;ok=0;break; }
        if (!got) { ok=0;break; }
        used+=(size_t)got;
    }
    close(fd);
    if (!ok) { free(buffer);return 0; }
    *out=buffer;*len=used;return 1;
}
/* Fixed card baseline: looks/nx300-adjust-base/table-stock3d.d4lut. No
 * caller-supplied name ever reaches this path. nx_lut_file requires the
 * realpath to be exactly this file under the configured root and
 * lk_import_read_file opens with O_NOFOLLOW, so a symlink in place of the
 * file (or of any component) is unavailable, never followed. The bytes
 * must satisfy the same on-card d4lut rules as an imported table. */
static int lk_import_baseline_load(const char *root,unsigned char out_table[NX_LUT_TABLE_BYTES],char crc_hex[9]) {
    char path[256],expected[PATH_MAX];
    const char *relative="looks/" NX_LUT_BASE_ID "/table-stock3d.d4lut";
    if (snprintf(expected,sizeof expected,"%s/%s",root,relative)>=(int)sizeof expected) return 0;
    if (!nx_lut_file(relative,path) || strcmp(path,expected)) return 0;
    unsigned char *data=NULL;size_t len=0;
    if (!lk_import_read_file(path,&data,&len,NX_LUT_TABLE_BYTES)) return 0;
    int ok=len==(size_t)NX_LUT_TABLE_BYTES && lk_import_table_bytes_valid(data,len);
    if (ok) {
        memcpy(out_table,data,len);
        snprintf(crc_hex,9,"%08x",lk_import_crc32(data,len));
    }
    free(data);return ok;
}
/* GET /api/v1/looks/baseline body. Fails closed (0) instead of answering
 * with a substitute or partial table when the baseline is unavailable. */
static int lk_import_baseline_json(const char *root,char *out,size_t cap) {
    unsigned char table[NX_LUT_TABLE_BYTES];char crc_hex[9];
    char encoded[((NX_LUT_TABLE_BYTES+2)/3)*4+1];
    if (!lk_import_baseline_load(root,table,crc_hex)) return 0;
    if (!lk_import_b64_encode(table,NX_LUT_TABLE_BYTES,encoded,sizeof encoded)) return 0;
    int n=snprintf(out,cap,"{\"table_base64\":\"%s\",\"baseline_crc32\":\"%s\"}",encoded,crc_hex);
    return n>0 && (size_t)n<cap;
}
#define LK_IMPORT_CATALOG_CHANGED_PATH "/var/run/nx300m-lut-catalog.changed"
/* Refresh signal for an already-open nxui panel: the new order_version and
 * a newline on the volatile run directory, swapped in with a same-directory
 * rename so a polling reader never sees a truncated file. (This is
 * /var/run, not the exFAT card; the card paths keep their never-rename-over
 * rule.) Best effort by contract -- a failed signal never rolls a committed
 * publish back, it is only logged. */
static void lk_import_notify_catalog_changed(const char new_version[17]) {
    char text[18];int len=snprintf(text,sizeof text,"%s\n",new_version);
    char temp[sizeof(LK_IMPORT_CATALOG_CHANGED_PATH)+32];
    if (snprintf(temp,sizeof temp,"%s.tmp.%ld",LK_IMPORT_CATALOG_CHANGED_PATH,(long)getpid())>=(int)sizeof temp) return;
    int fd=open(temp,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0644);
    if (fd<0) {
        fprintf(stderr,"LUT_IMPORT warning catalog-changed signal failed version=%s errno=%d\n",new_version,errno);
        return;
    }
    int ok=len==17;int error=0;size_t done=0;
    while (ok && done<(size_t)len) {
        ssize_t wrote=write(fd,text+done,(size_t)len-done);
        if (wrote<0) { if (errno==EINTR) continue;error=errno;ok=0;break; }
        if (!wrote) { error=EIO;ok=0;break; }
        done+=(size_t)wrote;
    }
    if (close(fd) && ok) { error=errno;ok=0; }
    if (ok && rename(temp,LK_IMPORT_CATALOG_CHANGED_PATH)) { error=errno;ok=0; }
    if (!ok) {
        unlink(temp);
        fprintf(stderr,"LUT_IMPORT warning catalog-changed signal failed version=%s errno=%d\n",new_version,error);
    }
}
static int lk_import_fsync_dir(const char *dir) {
    int fd=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return 0;
    int ok=!fsync(fd);close(fd);return ok;
}
/* Remove exactly the three files this import writes, then the directory.
 * Only ever called on a staging directory this request created. */
static void lk_import_remove_staging_dir(const char *path) {
    static const char *const names[]={"table.d4lut","table-stock3d.d4lut","look.json"};
    for (int i=0;i<3;i++) {
        char file[1280];
        if (snprintf(file,sizeof file,"%s/%s",path,names[i])<(int)sizeof file) unlink(file);
    }
    rmdir(path);
}
static int lk_import_dir_matches(const char *dir,const struct lk_import_request *req,
                                 const char *expected_json,size_t expected_len) {
    static const struct { const char *name;const unsigned char *data;size_t len; } tables[]={
        {"table.d4lut",NULL,0},{"table-stock3d.d4lut",NULL,0}
    };
    const unsigned char *want[2]={req->table,req->composed};
    for (int i=0;i<2;i++) {
        char path[1280];
        if (snprintf(path,sizeof path,"%s/%s",dir,tables[i].name)>=(int)sizeof path) return 0;
        unsigned char *data=NULL;size_t len=0;
        if (!lk_import_read_file(path,&data,&len,NX_LUT_TABLE_BYTES)) return 0;
        int same=len==(size_t)NX_LUT_TABLE_BYTES && !memcmp(data,want[i],len);
        free(data);
        if (!same) return 0;
    }
    char path[1280];
    if (snprintf(path,sizeof path,"%s/look.json",dir)>=(int)sizeof path) return 0;
    unsigned char *data=NULL;size_t len=0;
    if (!lk_import_read_file(path,&data,&len,LK_IMPORT_LOOK_JSON_MAX)) return 0;
    int same=len==expected_len && !memcmp(data,expected_json,len);
    free(data);
    return same;
}
static int lk_import_space_available(const char *root,size_t needed) {
    struct statvfs info;
    if (statvfs(root,&info) || !info.f_frsize) return 1;   /* write path still fails safely */
    unsigned long long available=(unsigned long long)info.f_bavail*(unsigned long long)info.f_frsize;
    return available>=(unsigned long long)needed+65536ULL;
}
/* Caller holds nx_lut_lock(1,1) and has run nx_lut_pub_recover_all(). */
static int lk_import_apply_locked(const struct lk_import_request *req) {
    if (!nx_lut_id_valid(req->id) || lk_import_id_reserved(req->id)) return LK_IMPORT_ERR_ID_EXISTS;
    if (!nx_lut_manage_label(req->label)) return LK_IMPORT_ERR_CATALOG_INVALID;
    if (!lk_import_table_bytes_valid(req->table,sizeof req->table) ||
        !lk_import_table_bytes_valid(req->composed,sizeof req->composed)) return LK_IMPORT_ERR_TABLE_INVALID;
    char synthesized[1024];size_t expected_len=0;
    const char *expected_json=lk_import_expected_look_json(req,synthesized,&expected_len);
    if (!expected_json) return LK_IMPORT_ERR_WRITE_FAILED;
    char root[PATH_MAX];
    if (!nx_lut_root(root)) return LK_IMPORT_ERR_CATALOG_INVALID;
    char catalog[256];
    if (!nx_lut_file("looks.txt",catalog)) return LK_IMPORT_ERR_CATALOG_INVALID;
    unsigned char *raw=NULL;size_t raw_size=0;
    if (!nx_lut_order_read(catalog,&raw,&raw_size)) return LK_IMPORT_ERR_CATALOG_INVALID;
    int result=LK_IMPORT_ERR_CATALOG_INVALID;
    unsigned char *parse_copy=NULL;
    struct nx_lut_order_row *rows=NULL;
    unsigned char *catalog_out=NULL;
    char current[17];unsigned count=0;long found=-1;
    parse_copy=malloc(raw_size+1);
    rows=calloc(NX_LUT_MAX_LOOKS,sizeof *rows);
    if (!parse_copy || !rows) { result=LK_IMPORT_ERR_WRITE_FAILED;goto done; }
    /* Baseline gate, under the caller's engine lock and before any
     * idempotency shortcut or write: the composed table in this request
     * was built from the card baseline the caller fetched, so a changed
     * or unreadable card baseline must refuse rather than publish built
     * on a different stock table. */
    {
        char baseline_crc[9];unsigned char baseline_table[NX_LUT_TABLE_BYTES];
        if (!lk_import_baseline_load(root,baseline_table,baseline_crc)) {
            result=LK_IMPORT_ERR_BASELINE_UNAVAILABLE;goto done;
        }
        if (strcmp(req->baseline_crc32,baseline_crc)) {
            result=LK_IMPORT_ERR_BASELINE_MISMATCH;goto done;
        }
    }
    memcpy(parse_copy,raw,raw_size);parse_copy[raw_size]=0;
    if (!nx_lut_order_parse(parse_copy,raw_size,rows,&count)) goto done;
    nx_lut_order_hash(raw,raw_size,current);
    for (unsigned i=0;i<count;i++) if (!strcmp(rows[i].fields[0],req->id)) { found=(long)i;break; }
    char final_dir[1024],looks_dir[768];
    if (snprintf(final_dir,sizeof final_dir,"%s/looks/%s",root,req->id)>=(int)sizeof final_dir ||
        snprintf(looks_dir,sizeof looks_dir,"%s/looks",root)>=(int)sizeof looks_dir) {
        result=LK_IMPORT_ERR_WRITE_FAILED;goto done;
    }
    struct stat dir_state;
    int dir_exists=!lstat(final_dir,&dir_state);
    int adopt=0;
    if (dir_exists) {
        if (!S_ISDIR(dir_state.st_mode) ||
            !lk_import_dir_matches(final_dir,req,expected_json,expected_len)) {
            result=LK_IMPORT_ERR_ID_EXISTS;goto done;
        }
        if (found>=0 && strcmp(rows[found].fields[1],req->label)) {
            result=LK_IMPORT_ERR_ID_EXISTS;goto done;
        }
        if (found>=0) { result=LK_IMPORT_DONE_EXISTING;goto done; }
        /* Adoption appends a catalogue row just like a fresh import, so the
         * full-catalogue refusal applies here too: an identical published
         * retry still succeeds above, but an unpublished orphan must never
         * become the 257th row. The directory is kept untouched so a retry
         * after a slot frees up converges through this same path. */
        if (count>=NX_LUT_MAX_LOOKS) { result=LK_IMPORT_ERR_CATALOG_FULL;goto done; }
        adopt=1;   /* crash between directory rename and catalogue publish */
    } else {
        if (errno!=ENOENT) { result=LK_IMPORT_ERR_WRITE_FAILED;goto done; }
        if (strcmp(req->version,current)) { result=LK_IMPORT_ERR_VERSION_MISMATCH;goto done; }
        if (count>=NX_LUT_MAX_LOOKS) { result=LK_IMPORT_ERR_CATALOG_FULL;goto done; }
    }
    {
        char row[288];
        int row_len=snprintf(row,sizeof row,"%s|%s|0|0|0|0|0|0|0\n",req->id,req->label);
        if (row_len<0 || row_len>=(int)sizeof row) { result=LK_IMPORT_ERR_WRITE_FAILED;goto done; }
        size_t tail=(raw_size && raw[raw_size-1]!='\n')?1:0;
        size_t new_size=raw_size+tail+(size_t)row_len;
        if (new_size>NX_LUT_ORDER_MAX_BYTES) { result=LK_IMPORT_ERR_CATALOG_FULL;goto done; }
        if (!lk_import_space_available(root,new_size+2*(size_t)NX_LUT_TABLE_BYTES+expected_len)) {
            result=LK_IMPORT_ERR_NO_SPACE;goto done;
        }
        catalog_out=malloc(new_size+1);
        if (!catalog_out) { result=LK_IMPORT_ERR_WRITE_FAILED;goto done; }
        memcpy(catalog_out,raw,raw_size);
        if (tail) catalog_out[raw_size]='\n';
        memcpy(catalog_out+raw_size+tail,row,(size_t)row_len);
        catalog_out[new_size]=0;
        char staging[1024]="";
        if (!adopt) {
            struct stat looks_state;
            if (lstat(looks_dir,&looks_state) || !S_ISDIR(looks_state.st_mode)) {
                result=LK_IMPORT_ERR_CATALOG_INVALID;goto done;
            }
            unsigned long serial=nx_lut_pub_serial();
            int placed=0;
            for (int attempt=0;attempt<8 && !placed;attempt++) {
                int n=snprintf(staging,sizeof staging,"%s/.lk-import-%s-%ld-%lu",
                    looks_dir,req->id,(long)getpid(),serial+(unsigned long)attempt);
                if (n<0 || n>=(int)sizeof staging) break;
                struct stat probe;
                if (lstat(staging,&probe) && errno==ENOENT) placed=1;
            }
            if (!placed) { result=LK_IMPORT_ERR_WRITE_FAILED;goto done; }
            if (mkdir(staging,0755)) { result=errno==ENOSPC?LK_IMPORT_ERR_NO_SPACE:LK_IMPORT_ERR_WRITE_FAILED;goto done; }
            int err=0;
            char file[1280];
            int ok=snprintf(file,sizeof file,"%s/table.d4lut",staging)<(int)sizeof file &&
                lk_import_write_new(file,req->table,NX_LUT_TABLE_BYTES,&err) &&
                snprintf(file,sizeof file,"%s/table-stock3d.d4lut",staging)<(int)sizeof file &&
                lk_import_write_new(file,req->composed,NX_LUT_TABLE_BYTES,&err);
            if (ok) {
                ok=snprintf(file,sizeof file,"%s/look.json",staging)<(int)sizeof file &&
                    lk_import_write_new(file,(const unsigned char *)expected_json,expected_len,&err);
            }
            if (ok) ok=lk_import_fsync_dir(staging);
            if (!ok) {
                lk_import_remove_staging_dir(staging);
                result=err==ENOSPC?LK_IMPORT_ERR_NO_SPACE:LK_IMPORT_ERR_WRITE_FAILED;
                goto done;
            }
            struct stat probe;
            if (!lstat(final_dir,&probe)) {   /* appeared meanwhile: never overwrite */
                lk_import_remove_staging_dir(staging);
                result=LK_IMPORT_ERR_ID_EXISTS;goto done;
            }
            if (errno!=ENOENT) {
                lk_import_remove_staging_dir(staging);
                result=LK_IMPORT_ERR_WRITE_FAILED;goto done;
            }
            if (rename(staging,final_dir)) {
                lk_import_remove_staging_dir(staging);
                result=errno==EEXIST||errno==ENOTEMPTY?LK_IMPORT_ERR_ID_EXISTS:
                    errno==ENOSPC?LK_IMPORT_ERR_NO_SPACE:LK_IMPORT_ERR_WRITE_FAILED;
                goto done;
            }
            if (!lk_import_fsync_dir(looks_dir)) {
                /* Same durability rule as nx_lut_pub_publish -1: the new
                 * directory entry is not confirmed durable, so publishing
                 * looks.txt now could reference a look a power cut drops.
                 * Refuse the publish, keep the complete directory under
                 * its final name, and let an identical retry adopt it
                 * (which re-confirms this fsync before publishing). */
                fprintf(stderr,"LUT_IMPORT durability unconfirmed looks-dir fsync failed id=%s; directory retained for adoption\n",req->id);
                result=LK_IMPORT_ERR_DURABILITY_UNCONFIRMED;goto done;
            }
            char published_path[256];int composed=0;
            if (!nx_lut_validate_look(req->id,published_path,&composed) || !composed) {
                rename(final_dir,staging);
                lk_import_remove_staging_dir(staging);
                result=LK_IMPORT_ERR_WRITE_FAILED;goto done;
            }
        } else if (!lk_import_fsync_dir(looks_dir)) {
            /* Adoption retry: the orphan directory's entry in looks/ was
             * never confirmed durable (that is how it survived here), so
             * confirm the parent directory now, before looks.txt may
             * reference it. On failure nothing is published and the
             * directory stays for the next retry. */
            fprintf(stderr,"LUT_IMPORT durability unconfirmed adoption looks-dir fsync failed id=%s; directory retained\n",req->id);
            result=LK_IMPORT_ERR_DURABILITY_UNCONFIRMED;goto done;
        }
        char pub_dir[256];
        struct nx_lut_pub pub;
        memset(&pub,0,sizeof pub);
        if (!nx_lut_pub_dir(pub_dir,sizeof pub_dir,1)) {
            result=LK_IMPORT_ERR_WRITE_FAILED;goto publish_done;
        }
        if (!nx_lut_pub_begin(pub_dir)) { result=LK_IMPORT_ERR_BUSY;goto publish_done; }
        int published=nx_lut_pub_publish(&pub,pub_dir,catalog,catalog_out,new_size);
        if (published<=0) {
            if (published<0) nx_lut_pub_rollback(&pub,pub_dir);
            result=published<0?LK_IMPORT_ERR_DURABILITY_UNCONFIRMED:LK_IMPORT_ERR_WRITE_FAILED;
            goto publish_end;
        }
        {
            unsigned char *check=NULL;size_t check_size=0;
            int verified=nx_lut_order_read(catalog,&check,&check_size) &&
                check_size==new_size && !memcmp(check,catalog_out,new_size);
            free(check);
            if (verified) {
                unsigned char *copy=malloc(new_size+1);
                struct nx_lut_order_row *check_rows=calloc(NX_LUT_MAX_LOOKS,sizeof *check_rows);
                unsigned check_count=0;int row_ok=0;
                if (copy && check_rows) {
                    memcpy(copy,catalog_out,new_size);copy[new_size]=0;
                    if (nx_lut_order_parse(copy,new_size,check_rows,&check_count))
                        for (unsigned i=0;i<check_count;i++)
                            if (!strcmp(check_rows[i].fields[0],req->id))
                                row_ok=!strcmp(check_rows[i].fields[1],req->label);
                }
                free(copy);free(check_rows);
                verified=row_ok;
            }
            if (!verified) {
                nx_lut_pub_rollback(&pub,pub_dir);
                result=LK_IMPORT_ERR_WRITE_FAILED;
                goto publish_end;
            }
        }
        nx_lut_pub_commit(&pub);
        {
            char new_version[17];
            nx_lut_order_hash(catalog_out,new_size,new_version);
            lk_import_notify_catalog_changed(new_version);
        }
        result=LK_IMPORT_DONE_NEW;
publish_end:
        nx_lut_pub_end(pub_dir);
publish_done:
        if (result!=LK_IMPORT_DONE_NEW && !adopt) {
            /* Best effort: move the new directory back to staging and remove
             * only the files this request wrote. If that fails, the orphan
             * directory still converges through the adoption path on retry. */
            char staging_back[1024];
            if (snprintf(staging_back,sizeof staging_back,"%s/.lk-import-%s-%ld-%lu",
                    looks_dir,req->id,(long)getpid(),nx_lut_pub_serial())<(int)sizeof staging_back &&
                rename(final_dir,staging_back)==0)
                lk_import_remove_staging_dir(staging_back);
            else
                fprintf(stderr,"LUT_IMPORT warning orphan dir retained id=%s\n",req->id);
        }
        goto done;
    }
done:
    free(raw);free(parse_copy);free(rows);free(catalog_out);
    return result;
}
#endif
