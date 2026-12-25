/* Optional camera-local HTTP Basic credentials. This switch is deliberately
 * independent of the Wi-Fi hotspot security mode: an open AP still enforces a
 * configured HTTP login, and a WPA2 AP still permits the legacy no-auth mode.
 * An explicit remote-auth.enabled=0 keeps the legacy open API; an explicit 1
 * with its generated key enforces Basic auth. A fresh/unconfigured install
 * (missing .state or missing enabled file) is not silently open to the LAN:
 * only loopback clients and the public discovery/auth-status pairing entry
 * stay reachable until the user configures auth on the camera. A damaged
 * existing configuration still fails closed until locally fixed. */
#ifndef NX_REMOTE_HTTP_AUTH_H
#define NX_REMOTE_HTTP_AUTH_H
#include "../nx_atomic_write.h"
#include <netinet/in.h>
#include <sys/socket.h>
#define NX_AUTH_KEY_BYTES 16
enum { NX_AUTH_MODE_OFF=0,NX_AUTH_MODE_ON=1,NX_AUTH_MODE_PAIRING=2,NX_AUTH_MODE_LOCKED=3 };
static int nx_http_auth_mode=NX_AUTH_MODE_PAIRING;
static int nx_http_auth_enabled;
static int nx_http_auth_in_daemon;
static char nx_http_auth_expected[80];
static volatile sig_atomic_t nx_http_auth_reload;
static int nx_auth_report_enabled(void) {
    return nx_http_auth_mode==NX_AUTH_MODE_ON||nx_http_auth_mode==NX_AUTH_MODE_LOCKED;
}
static int nx_auth_pairing_required(void) { return nx_http_auth_mode==NX_AUTH_MODE_PAIRING; }

static int nx_auth_directory(char *path,size_t size,int create) {
    const char *root=getenv("NX300M_MOD_SOURCE_ROOT");
    if(!root||!*root)root=getenv("NX300M_MOD_ROOT");
    if(!root||!*root)root=getenv("NX_MOD_ROOT");
    if(!root||!*root)root="/mnt/mmc/nx300m-mod";
    if(*root!='/'||snprintf(path,size,"%s/.state",root)>=(int)size)return 0;
    if(create&&mkdir(path,0700)&&errno!=EEXIST)return 0;
    struct stat st;
    if(lstat(path,&st))return !create&&errno==ENOENT?2:0;
    return S_ISDIR(st.st_mode)?1:0;
}
/* Strict bounded reads also reject FIFOs, directories and symbolic links. */
static int nx_auth_read(const char *directory,const char *name,char *out,size_t capacity) {
    char path[PATH_MAX];
    if(snprintf(path,sizeof path,"%s/%s",directory,name)>=(int)sizeof path)return -1;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return errno==ENOENT?0:-1;
    struct stat st;int ok=!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_size>0&&st.st_size<(off_t)capacity;
    size_t used=0;
    while(ok&&used<capacity-1) {
        ssize_t n=read(fd,out+used,capacity-1-used);
        if(n<0&&errno==EINTR)continue;
        if(n<0){ok=0;break;}if(!n)break;used+=(size_t)n;
    }
    close(fd);out[used]=0;
    return ok&&(off_t)used==st.st_size?1:-1;
}
static int nx_auth_key_valid(const char *key) {
    if(strlen(key)!=NX_AUTH_KEY_BYTES+1||key[NX_AUTH_KEY_BYTES]!='\n')return 0;
    for(int i=0;i<NX_AUTH_KEY_BYTES;i++)if(!strchr("0123456789abcdef",key[i]))return 0;
    return 1;
}
static int nx_auth_key(const char *directory,char key[NX_AUTH_KEY_BYTES+2],int create) {
    int found=nx_auth_read(directory,"remote-auth.key",key,NX_AUTH_KEY_BYTES+2);
    if(found)return found>0&&nx_auth_key_valid(key);
    if(!create)return 0;
    unsigned char random[NX_AUTH_KEY_BYTES/2];
    int fd=open("/dev/urandom",O_RDONLY|O_CLOEXEC);if(fd<0)return 0;
    size_t used=0;
    while(used<sizeof random){ssize_t n=read(fd,random+used,sizeof random-used);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){close(fd);return 0;}
        used+=(size_t)n;}
    close(fd);
    for(size_t i=0;i<sizeof random;i++){key[2*i]="0123456789abcdef"[random[i]>>4];key[2*i+1]="0123456789abcdef"[random[i]&15];}
    key[NX_AUTH_KEY_BYTES]='\n';key[NX_AUTH_KEY_BYTES+1]=0;
    /* The key is immutable once created. O_EXCL prevents concurrent local
     * enables from replacing a credential another process already loaded. */
    char path[PATH_MAX];if(snprintf(path,sizeof path,"%s/remote-auth.key",directory)>=(int)sizeof path)return 0;
    fd=open(path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return errno==EEXIST&&nx_auth_key(directory,key,0);
    used=0;int ok=1;
    while(used<NX_AUTH_KEY_BYTES+1){ssize_t n=write(fd,key+used,NX_AUTH_KEY_BYTES+1-used);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){ok=0;break;}
        used+=(size_t)n;}
    if(fsync(fd))ok=0;
    if(close(fd))ok=0;
    int dir=open(directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(dir<0)return 0;
    if(fsync(dir))ok=0;
    if(close(dir))ok=0;
    return ok;
}
static void nx_auth_publish_status(void) {
    if(!nx_http_auth_in_daemon)return;
    const char *state=getenv("NX_STATE_DIR");
    if(state&&*state) {
        const char *value=nx_http_auth_mode==NX_AUTH_MODE_ON?"on\n":
            nx_http_auth_mode==NX_AUTH_MODE_OFF?"off\n":
            nx_http_auth_mode==NX_AUTH_MODE_PAIRING?"pairing\n":"failed\n";
        if(nx_atomic_text_write(state,"remote-auth.status",value,strlen(value))!=1)
            fputs("NX_REMOTE_AUTH status publication failed\n",stderr);
    }
}
static int nx_auth_load(void) {
    /* Only remote-auth.* is consulted here. The hotspot SSID, password seed
     * and open-AP marker must never gate HTTP authentication. */
    char directory[PATH_MAX],mode[8],key[NX_AUTH_KEY_BYTES+2];
    nx_http_auth_mode=NX_AUTH_MODE_LOCKED;nx_http_auth_enabled=0;nx_http_auth_expected[0]=0;
    int directory_state=nx_auth_directory(directory,sizeof directory,0);
    if(!directory_state){nx_auth_publish_status();return 0;}
    if(directory_state==2){
        /* Fresh/unconfigured card: allow only loopback and pairing entry. */
        nx_http_auth_mode=NX_AUTH_MODE_PAIRING;nx_http_auth_enabled=1;
        nx_auth_publish_status();return 1;
    }
    int found=nx_auth_read(directory,"remote-auth.enabled",mode,sizeof mode);
    if(found==0){
        nx_http_auth_mode=NX_AUTH_MODE_PAIRING;nx_http_auth_enabled=1;
        nx_auth_publish_status();return 1;
    }
    if(found>0&&!strcmp(mode,"0\n")){
        nx_http_auth_mode=NX_AUTH_MODE_OFF;nx_auth_publish_status();return 1;
    }
    if(found<0||strcmp(mode,"1\n")||!nx_auth_key(directory,key,0)){
        nx_http_auth_mode=NX_AUTH_MODE_LOCKED;nx_http_auth_enabled=1;
        nx_auth_publish_status();return 0;
    }
    key[NX_AUTH_KEY_BYTES]=0;char plain[32],encoded[64];
    snprintf(plain,sizeof plain,"nxmod:%s",key);
    mg_base64_encode((const unsigned char *)plain,(int)strlen(plain),encoded);
    snprintf(nx_http_auth_expected,sizeof nx_http_auth_expected,"Basic %s",encoded);
    nx_http_auth_mode=NX_AUTH_MODE_ON;nx_http_auth_enabled=1;
    nx_auth_publish_status();return 1;
}
static int nx_auth_configure(const char *operation) {
    char directory[PATH_MAX],key[NX_AUTH_KEY_BYTES+2];
    if(!strcmp(operation,"status")) {
        if(!nx_auth_load()){fputs("HTTP 连接鉴权配置异常\n",stderr);return 1;}
    }else{
        if(strcmp(operation,"on")&&strcmp(operation,"off"))return 64;
        if(nx_auth_directory(directory,sizeof directory,1)!=1)return 1;
        if(!strcmp(operation,"on")&&!nx_auth_key(directory,key,1))return 1;
        const char *mode=!strcmp(operation,"on")?"1\n":"0\n";
        /* Reject abnormal targets instead of renaming over them: a symlinked
         * or non-regular remote-auth.enabled stays untouched and the operator
         * sees the failure rather than a silent replacement. */
        char path[PATH_MAX];
        if(snprintf(path,sizeof path,"%s/remote-auth.enabled",directory)>=(int)sizeof path)return 1;
        struct stat target;
        if(!lstat(path,&target)&&!S_ISREG(target.st_mode))return 1;
        int saved=nx_atomic_text_write_card(directory,"remote-auth.enabled",mode,2);
        if(saved==0)return 1;
        /* -1 means the new content is already live but directory durability
         * is unconfirmed: keep going and let the runtime confirmation via
         * remote-auth.status tell the panel, instead of claiming a plain
         * success or a failure. */
        if(saved<0)fputs("HTTP 连接鉴权：已写入，耐久未确认\n",stderr);
        if(!nx_auth_load())return 1;
    }
    if(nx_http_auth_mode==NX_AUTH_MODE_ON) {
        printf("HTTP 连接鉴权：开\n");
        if(nx_auth_directory(directory,sizeof directory,0)!=1||!nx_auth_key(directory,key,0))return 1;
        key[NX_AUTH_KEY_BYTES]=0;
        /* nxui redacts password= fields from its backend logs. */
        printf("账户 nxmod\n连接密钥 password=%s\n",key);
    } else if(nx_http_auth_mode==NX_AUTH_MODE_PAIRING) {
        printf("HTTP 连接鉴权：未配对（仅本机或配对入口）\n");
    } else if(nx_http_auth_mode==NX_AUTH_MODE_OFF) {
        printf("HTTP 连接鉴权：关（兼容旧版）\n");
    } else {
        fputs("HTTP 连接鉴权配置异常\n",stderr);return 1;
    }
    return 0;
}
static void nx_auth_hup(int number) {(void)number;nx_http_auth_reload=1;}
static int nx_auth_public(const struct http_message *h) {
    return !mg_vcmp(&h->method,"GET")&&(!mg_vcmp(&h->uri,"/api/v1/health")||
        !mg_vcmp(&h->uri,"/api/v1/camera/info"));
}
static int nx_auth_status_uri(const struct http_message *h) {
    return !mg_vcmp(&h->method,"GET")&&!mg_vcmp(&h->uri,"/api/v1/auth/status");
}
/* Endpoints that stay protected even when the global HTTP-auth switch is
 * off: the wireless look import, its card baseline table and clock sync.
 * The handler routes on the URL-decoded URI, so the gate must decode too;
 * an encoded spelling (looks%2fimport) is the same route there. A decoded
 * buffer of 128 bytes only has to cover encodings of these short URIs.
 * Every other route keeps the legacy switch semantics unchanged. */
static int nx_auth_forced_uri(const struct http_message *h) {
    if(!mg_vcmp(&h->uri,"/api/v1/looks/baseline")||!mg_vcmp(&h->uri,"/api/v1/looks/import")||
       !mg_vcmp(&h->uri,"/api/v1/system/time"))return 1;
    char decoded[128];
    if(mg_url_decode(h->uri.p,(int)h->uri.len,decoded,sizeof decoded,0)<0)return 0;
    return !strcmp(decoded,"/api/v1/looks/baseline")||!strcmp(decoded,"/api/v1/looks/import")||
        !strcmp(decoded,"/api/v1/system/time");
}
static int nx_auth_local_peer(const struct mg_connection *c) {
    if(!c)return 0;
    struct sockaddr_storage peer; socklen_t length=sizeof peer;
    if((int)c->sock>=0 && getpeername(c->sock,(struct sockaddr *)&peer,&length)==0) {
        if(peer.ss_family==AF_INET)
            return (ntohl(((const struct sockaddr_in *)&peer)->sin_addr.s_addr)>>24)==127;
#ifdef AF_INET6
        if(peer.ss_family==AF_INET6) {
            const struct in6_addr *address=&((const struct sockaddr_in6 *)&peer)->sin6_addr;
            if(IN6_IS_ADDR_LOOPBACK(address))return 1;
            if(IN6_IS_ADDR_V4MAPPED(address))return address->s6_addr[12]==127;
        }
#endif
        return 0;
    }
    if(c->sa.sa.sa_family==AF_INET)
        return (ntohl(c->sa.sin.sin_addr.s_addr)>>24)==127;
    return 0;
}
static int nx_auth_request(struct mg_connection *c,struct http_message *h) {
    if(nx_http_auth_mode==NX_AUTH_MODE_OFF) {
        if(!nx_auth_forced_uri(h))return 1;
        const char *body="{\"error\":\"auth_required\"}";
        mg_send_head(c,403,strlen(body),"Content-Type: application/json\r\nCache-Control: no-store");mg_send(c,body,strlen(body));return 0;
    }
    if(nx_http_auth_mode==NX_AUTH_MODE_PAIRING) {
        if(nx_auth_local_peer(c)||nx_auth_public(h)||nx_auth_status_uri(h))return 1;
        const char *body="{\"error\":\"camera pairing required\",\"code\":\"pairing_required\"}";
        mg_send_head(c,403,strlen(body),"Content-Type: application/json\r\nCache-Control: no-store");mg_send(c,body,strlen(body));return 0;
    }
    if(nx_http_auth_mode==NX_AUTH_MODE_LOCKED) {
        if(nx_auth_public(h))return 1;
        const char *body="{\"error\":\"camera authentication required\",\"code\":\"auth_required\"}";
        mg_send_head(c,401,strlen(body),"Content-Type: application/json\r\nCache-Control: no-store\r\nWWW-Authenticate: Basic realm=\"NX300M\"");
        mg_send(c,body,strlen(body));return 0;
    }
    if(nx_auth_public(h))return 1;
    struct mg_str *given=mg_get_http_header(h,"Authorization");
    size_t length=strlen(nx_http_auth_expected);unsigned difference=0;
    if(given&&length&&given->len==length) {
        for(size_t i=0;i<length;i++)difference|=(unsigned char)given->p[i]^(unsigned char)nx_http_auth_expected[i];
        if(!difference) {
            /* Browsers attach cached Basic credentials automatically. Apply
             * Origin checks to all private routes, including GET controls. */
            struct mg_str *origin=mg_get_http_header(h,"Origin"),*host=mg_get_http_header(h,"Host");
            if(!origin||(host&&origin->len==host->len+7&&!memcmp(origin->p,"http://",7)&&!memcmp(origin->p+7,host->p,host->len)))return 1;
            const char *body="{\"error\":\"origin mismatch\"}";
            mg_send_head(c,403,strlen(body),"Content-Type: application/json\r\nCache-Control: no-store");mg_send(c,body,strlen(body));return 0;
        }
    }
    const char *body="{\"error\":\"camera authentication required\",\"code\":\"auth_required\"}";
    mg_send_head(c,401,strlen(body),"Content-Type: application/json\r\nCache-Control: no-store\r\nWWW-Authenticate: Basic realm=\"NX300M\"");
    mg_send(c,body,strlen(body));return 0;
}
#endif
