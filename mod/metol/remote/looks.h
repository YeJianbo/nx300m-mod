/* Native LUT catalogue and staging. Included after exposure.h to share the
 * current-camera identity verifier; no child process or second HTTP backend. */
#include "../lut_engine_shared.h"
#include "wire_json.h"
struct lk_observed {
    unsigned int generation,mask,strength;int active,pid;
    char stage[64],composition[64],root[161],path[256];
};
static int lk_hook(int *camera_pid,int *root_matches) {
    *camera_pid=0;*root_matches=0;
    FILE *file=fopen("/var/run/nx300m-lut-hook","r");if (!file) return 0;
    int guest=0;char root[161],extra;int fields=fscanf(file,"%d %160s %c",&guest,root,&extra);fclose(file);
    const char *configured=nx_lut_data_root();
    if (fields!=2 || !nx_mod_root_valid(root) || !configured) return 0;
    *root_matches=!strcmp(root,configured);
    int host=0;if (!ex_ready_pid(guest,&host)) return 0;
    *camera_pid=guest;return *root_matches && nx_lut_hook_binding_ready(guest,host,configured);
}
static int lk_library_available(void) { return nx_lut_catalog_available(); }
static int lk_ready(void) { int pid,root_matches;return lk_hook(&pid,&root_matches); }
/* The verified camera hook can belong to an older adapter. Only its matching
 * version marker establishes that selections below full strength are honored. */
static int lk_strength_ready(int camera_pid) {
    if (camera_pid<=0) return 0;
    FILE *file=fopen("/var/run/nx300m-lut-strength","r");if (!file) return 0;
    int pid=0;char root[161],version[32],extra;
    int fields=fscanf(file,"%d %160s %31s %c",&pid,root,version,&extra);fclose(file);
    unsigned int protocol=0;const char *configured=nx_lut_data_root();
    return fields==3 && pid==camera_pid && configured && !strcmp(root,configured) &&
        nx_lut_uint(version,&protocol) && protocol==1;
}
static int lk_strength_allowed(int camera_pid,unsigned int strength) {
    return strength==100 || lk_strength_ready(camera_pid);
}
static int lk_uint(const char *value,unsigned int *out) {
    if (*value<'0' || *value>'9') return 0;
    char *end;errno=0;unsigned long n=strtoul(value,&end,10);
    if (errno || *end || n>UINT_MAX) return 0;
    *out=(unsigned int)n;return 1;
}
static int lk_observe(struct lk_observed *out,int camera_pid) {
    memset(out,0,sizeof *out);out->strength=100;
    FILE *file=fopen("/var/run/nx300m-lut-status.json","r");if (!file) return 0;
    char body[2048];size_t bytes=fread(body,1,sizeof body-1,file);int extra=fgetc(file),failed=ferror(file);fclose(file);
    if (extra!=EOF || failed || !bytes) return 0;
    body[bytes]=0;if (strlen(body)!=bytes) return 0;
    const char *p=body;ex_space(&p);if (*p++!='{') return 0;
    unsigned int seen=0;
    for (;;) {
        char key[64],value[256];int quoted;
        if (!ex_token(&p,key,sizeof key,&quoted) || !quoted) return 0;
        ex_space(&p);if (*p++!=':') return 0;ex_space(&p);
        if (*p=='"' && p[1]=='"') { value[0]=0;quoted=1;p+=2; }
        else if (!ex_token(&p,value,sizeof value,&quoted)) return 0;
        const char *names[]={"generation","active","forwarded_mask","stage","composition","guest_pid","root","selection_path","strength"};
        int index=-1;for (int i=0;i<9;i++) if (!strcmp(key,names[i])) { index=i;break; }
        if (index>=0) {
            if (seen&(1U<<index)) return 0;
            seen|=1U<<index;
            unsigned int number=0;
            if (index==0 || index==1 || index==2 || index==5 || index==8) {
                if (quoted || !lk_uint(value,&number)) return 0;
                if (index==0) out->generation=number;
                else if (index==1) { if (number>1) return 0;out->active=(int)number; }
                else if (index==2) { if (number>7) return 0;out->mask=number; }
                else if (index==8) { if (number>100) return 0;out->strength=number; }
                else { if (number>INT_MAX) return 0;out->pid=(int)number; }
            } else {
                if (!quoted) return 0;
                if (index==3) { if (strlen(value)>=sizeof out->stage) return 0;strcpy(out->stage,value); }
                else if (index==4) { if (strlen(value)>=sizeof out->composition) return 0;strcpy(out->composition,value); }
                else if (index==6) { if (!nx_mod_root_valid(value)) return 0;strcpy(out->root,value); }
                else strcpy(out->path,value);
            }
        }
        ex_space(&p);if (*p=='}') { p++;break; }if (*p++!=',') return 0;
    }
    ex_space(&p);const char *root=nx_lut_data_root();
    return !*p && (seen&255U)==255U && camera_pid>0 && out->pid==camera_pid && root && !strcmp(out->root,root);
}
static void lk_response(struct mg_connection *c,int code,struct nx_lut_look *looks,int count,const char *operation) {
    const char *configured=nx_lut_data_root();
    if (!configured) { reply(c,503,"{\"error\":\"LUT source directory is unavailable or its identity changed\"}");return; }
    int pid=0,root_matches=0,ready=lk_hook(&pid,&root_matches);
    unsigned int generation=0,strength=100;char selected_path[256]="";
    int exists=access(NX_LUT_SELECTION,F_OK)==0;
    int parsed=exists && nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,selected_path,&strength) && generation;
    int selected=-1;
    char selected_id[64]="";struct nx_lut_tune tune={{0}};
    int identified=parsed && nx_lut_selection_id(selected_path,selected_id,&tune);
    if (parsed) for (int i=0;i<count;i++) {
        if (identified && !strcmp(selected_id,looks[i].id)) { selected=i;break; }
    }
    int selection_valid=!exists || (selected>=0 && looks[selected].table_valid && nx_lut_table_valid(selected_path));
    struct lk_observed observed;int observed_valid=ready && lk_observe(&observed,pid);
    int matches=observed_valid && (exists?(parsed && observed.generation==generation && observed.strength==strength && !strcmp(observed.path,selected_path)):(!observed.active && !*observed.path));
    const char *stage=!ready?"hook-unavailable":!selection_valid?"invalid-selection":!exists?(matches && !strcmp(observed.stage,"stock")?"stock":"stock-restore-awaiting-stock-call"):matches?observed.stage:"staged-awaiting-stock-call";
    int forwarded=selection_valid && exists && matches && observed.active && observed.mask==7 && !strcmp(observed.stage,"forwarded-to-stock-api");
    mg_printf(c,"HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\nTransfer-Encoding: chunked\r\nCache-Control: no-store\r\n\r\n",code,code==202?"Accepted":"OK");
    char order_version[17];
    mg_printf_http_chunk(c,"{\"native_service\":true,\"manage_supported\":true,\"base_id\":\"" NX_LUT_BASE_ID "\",\"order_supported\":true,\"order_version\":");
    if (nx_lut_order_version(order_version)) json_string(c,order_version);
    else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,",\"strength_supported\":%s,\"tune_supported\":true,\"persistence_supported\":true,\"persistent\":%s,\"image_verified\":false,\"operation\":",ready && lk_strength_ready(pid)?"true":"false",nx_lut_selection_persisted()?"true":"false");json_string(c,operation);
    mg_printf_http_chunk(c,",\"root\":");json_string(c,configured);
    mg_printf_http_chunk(c,",\"hook\":{\"ready\":%s,\"root_matches\":%s,\"camera_pid\":",ready?"true":"false",root_matches?"true":"false");
    if (pid) mg_printf_http_chunk(c,"%d",pid);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,"},\"looks\":[");
    for (int i=0;i<count;i++) {
        if (i) mg_printf_http_chunk(c,",");
        mg_printf_http_chunk(c,"{\"id\":");json_string(c,looks[i].id);mg_printf_http_chunk(c,",\"label\":");json_string(c,looks[i].label);
        mg_printf_http_chunk(c,",\"table_valid\":%s,\"composed_table_available\":%s,\"selectable\":%s}",looks[i].table_valid?"true":"false",looks[i].composed_available?"true":"false",ready && looks[i].table_valid?"true":"false");
    }
    mg_printf_http_chunk(c,"],\"selection\":{\"stock\":%s,\"valid\":%s,\"id\":",exists?"false":"true",selection_valid?"true":"false");
    if (selected>=0) json_string(c,looks[selected].id);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,",\"generation\":");if (parsed) mg_printf_http_chunk(c,"%u",generation);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,",\"strength\":");if (parsed || !exists) mg_printf_http_chunk(c,"%u",strength);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,",\"tune\":{");
    {
        static const char *const tune_keys[NX_TUNE_FIELDS]={
            "brightness","contrast","saturation","temperature","tint","shadows","highlights"
        };
        for (int i=0;i<NX_TUNE_FIELDS;i++) {
            if (i) mg_printf_http_chunk(c,",");
            mg_printf_http_chunk(c,"\"%s\":%d",tune_keys[i],(selected>=0 && identified)?tune.value[i]:0);
        }
    }
    mg_printf_http_chunk(c,"}},\"status\":{\"stage\":");json_string(c,stage);
    mg_printf_http_chunk(c,",\"current_camera\":%s,\"selection_matches\":%s,\"forwarded\":%s,\"forwarded_mask\":",observed_valid?"true":"false",matches?"true":"false",forwarded?"true":"false");
    if (observed_valid) mg_printf_http_chunk(c,"%u",observed.mask);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,",\"observed_stage\":");if (observed_valid) json_string(c,observed.stage);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,",\"observed_strength\":");if (observed_valid) mg_printf_http_chunk(c,"%u",observed.strength);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,",\"composition\":");if (observed_valid) json_string(c,observed.composition);else mg_printf_http_chunk(c,"null");
    mg_printf_http_chunk(c,"}}");mg_send_http_chunk(c,"",0);
}
static const char *const lk_tune_keys[NX_TUNE_FIELDS]={
    "brightness","contrast","saturation","temperature","tint","shadows","highlights"
};
static int lk_parse_tune_object(const char **p,struct nx_lut_tune *tune,unsigned int *mask) {
    ex_space(p);if (**p!='{') return 0;(*p)++;
    ex_space(p);if (**p=='}') { (*p)++;return 1; }
    for (;;) {
        char key[32],val[32];int quoted=0,number=0;
        if (!ex_token(p,key,sizeof key,&quoted) || !quoted) return 0;
        ex_space(p);if (**p!=':') return 0;(*p)++;ex_space(p);
        int idx=-1;for (int i=0;i<NX_TUNE_FIELDS;i++) if (!strcmp(key,lk_tune_keys[i])) { idx=i;break; }
        if (idx<0 || (*mask&(1U<<idx))) return 0;
        if (!ex_token(p,val,sizeof val,&quoted) || quoted) return 0;
        if (val[0]=='-' && val[1]=='0') return 0;
        if (!ex_integer(val,-10,10,&number)) return 0;
        tune->value[idx]=number;*mask|=(1U<<idx);
        ex_space(p);if (**p=='}') { (*p)++;return 1; }
        if (**p!=',') return 0;(*p)++;
    }
}
static int lk_select_id(struct http_message *h,char *id,unsigned int *strength,
        struct nx_lut_tune *tune,unsigned int *tune_mask,int *tune_seen) {
    if (!h->body.len || h->body.len>=1024) return 0;
    char body[1024],key[32];memcpy(body,h->body.p,h->body.len);body[h->body.len]=0;
    if (strlen(body)!=h->body.len) return 0;
    const char *p=body;int quoted;unsigned int seen=0;*strength=100;
    memset(tune,0,sizeof *tune);*tune_mask=0;*tune_seen=0;
    ex_space(&p);if (*p++!='{') return 0;
    for (;;) {
        if (!ex_token(&p,key,sizeof key,&quoted) || !quoted) return 0;
        ex_space(&p);if (*p++!=':') return 0;ex_space(&p);
        if (!strcmp(key,"id")) {
            if ((seen&1U) || !ex_token(&p,id,64,&quoted) || !quoted || !nx_lut_id_valid(id)) return 0;
            seen|=1U;
        } else if (!strcmp(key,"strength")) {
            char value[32];
            if ((seen&2U) || !ex_token(&p,value,sizeof value,&quoted) || quoted ||
                !nx_lut_strength(value,strength) || (value[0]=='0' && value[1])) return 0;
            seen|=2U;
        } else if (!strcmp(key,"tune")) {
            if ((seen&4U) || !lk_parse_tune_object(&p,tune,tune_mask)) return 0;
            seen|=4U;*tune_seen=1;
        } else return 0;
        ex_space(&p);if (*p=='}') { p++;break; }if (*p++!=',') return 0;
    }
    ex_space(&p);return (seen&1U) && !*p;
}
/* Strict body for /api/v1/looks/tune POST:
 * {"id"?: "<look>", "strength"?: 0..100, "reset"?: bool, "tune"?: {<7 fields in -10..10>}} */
static int lk_tune_body(struct http_message *h,char *id,int *has_id,unsigned int *strength,int *has_strength,
        struct nx_lut_tune *tune,unsigned int *tune_mask,int *reset_flag) {
    if (!h->body.len || h->body.len>=1024) return 0;
    char body[1024],key[32];memcpy(body,h->body.p,h->body.len);body[h->body.len]=0;
    if (strlen(body)!=h->body.len) return 0;
    const char *p=body;int quoted;unsigned int seen=0;
    id[0]=0;*has_id=0;*strength=100;*has_strength=0;
    memset(tune,0,sizeof *tune);*tune_mask=0;*reset_flag=0;
    ex_space(&p);if (*p++!='{') return 0;
    ex_space(&p);if (*p=='}') return 0;
    for (;;) {
        if (!ex_token(&p,key,sizeof key,&quoted) || !quoted) return 0;
        ex_space(&p);if (*p++!=':') return 0;ex_space(&p);
        if (!strcmp(key,"id")) {
            if ((seen&1U) || !ex_token(&p,id,64,&quoted) || !quoted || !nx_lut_id_valid(id)) return 0;
            seen|=1U;*has_id=1;
        } else if (!strcmp(key,"strength")) {
            char value[32];
            if ((seen&2U) || !ex_token(&p,value,sizeof value,&quoted) || quoted ||
                !nx_lut_strength(value,strength) || (value[0]=='0' && value[1])) return 0;
            seen|=2U;*has_strength=1;
        } else if (!strcmp(key,"reset")) {
            char value[16];
            if ((seen&4U) || !ex_token(&p,value,sizeof value,&quoted) || quoted) return 0;
            if (!strcmp(value,"true")) *reset_flag=1;
            else if (!strcmp(value,"false")) *reset_flag=0;
            else return 0;
            seen|=4U;
        } else if (!strcmp(key,"tune")) {
            if ((seen&8U) || !lk_parse_tune_object(&p,tune,tune_mask)) return 0;
            seen|=8U;
        } else return 0;
        ex_space(&p);if (*p=='}') { p++;break; }if (*p++!=',') return 0;
    }
    ex_space(&p);
    return !*p && (*reset_flag || ((seen&8U) && *tune_mask!=0));
}
static int lk_order_version_valid(const char *value) {
    if (strlen(value)!=16) return 0;
    for (int i=0;i<16;i++) if (!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f'))) return 0;
    return 1;
}
/* Strict body for the bounded order write: {"version":"<16 hex>","order":["id",...]} */
static int lk_order_body(struct http_message *h,char version[17],char ids[NX_LUT_MAX_LOOKS][64],unsigned *count) {
    if (!h->body.len||h->body.len>=32768) return 0;
    char *body=malloc(h->body.len+1);
    if (!body) return 0;
    memcpy(body,h->body.p,h->body.len);body[h->body.len]=0;
    if (strlen(body)!=h->body.len) {free(body);return 0;}
    const char *p=body;int quoted,ok=0;unsigned seen=0;*count=0;
    ex_space(&p);if (*p++!='{') goto done;
    for (;;) {
        char key[32];
        if (!ex_token(&p,key,sizeof key,&quoted)||!quoted) goto done;
        ex_space(&p);if (*p++!=':') goto done;ex_space(&p);
        if (!strcmp(key,"version")) {
            char value[32];
            if ((seen&1U)||!ex_token(&p,value,sizeof value,&quoted)||!quoted||!lk_order_version_valid(value)) goto done;
            memcpy(version,value,17);version[16]=0;seen|=1U;
        } else if (!strcmp(key,"order")) {
            if ((seen&2U)||*p++!='[') goto done;
            ex_space(&p);
            if (*p==']') p++;
            else for (;;) {
                char id[64];
                if (*count>=NX_LUT_MAX_LOOKS) goto done;
                if (!ex_token(&p,id,sizeof id,&quoted)||!quoted||!nx_lut_id_valid(id)) goto done;
                strcpy(ids[(*count)++],id);
                ex_space(&p);
                if (*p==']') {p++;break;}
                if (*p++!=',') goto done;
                ex_space(&p);
            }
            seen|=2U;
        } else goto done;
        ex_space(&p);if (*p=='}') {p++;break;}if (*p++!=',') goto done;
    }
    ex_space(&p);ok=(seen==3U)&&!*p&&*count>0;
done:
    free(body);return ok;
}
/* Strict body for the bounded management writes:
 * {"version":"<16 hex>","id":"<look>","label":"<name>"} (label only for rename). */
static int lk_manage_body(struct http_message *h,char version[17],char id[64],char label[192],int want_label) {
    if (!h->body.len||h->body.len>=32768) return 0;
    struct jw_cursor c={(const char *)h->body.p,(const char *)h->body.p+h->body.len};
    int ok=0;unsigned seen=0;
    id[0]=0;label[0]=0;version[0]=0;
    if (!jw_expect(&c,'{')) return 0;
    jw_space(&c);
    if (c.p<c.end && *c.p=='}') return 0;
    for (;;) {
        char *key=NULL;size_t key_len=0;
        if (!jw_string(&c,&key,&key_len)) {free(key);goto done;}
        unsigned field=!strcmp(key,"version")?1U:!strcmp(key,"id")?2U:!strcmp(key,"label")?4U:0U;
        free(key);
        if (!field||(seen&field)||!jw_expect(&c,':')) goto done;
        char *value=NULL;size_t vlen=0;
        if (!jw_string(&c,&value,&vlen)) {free(value);goto done;}
        if (field==1U) {
            if (vlen!=16||!lk_order_version_valid(value)) {free(value);goto done;}
            memcpy(version,value,17);version[16]=0;seen|=1U;
        } else if (field==2U) {
            if (vlen>=sizeof id||!nx_lut_id_valid(value)) {free(value);goto done;}
            memcpy(id,value,vlen+1);seen|=2U;
        } else {
            if (vlen>=192||!nx_lut_manage_label(value)) {free(value);goto done;}
            memcpy(label,value,vlen+1);seen|=4U;
        }
        free(value);
        jw_space(&c);
        if (c.p<c.end && *c.p=='}') {c.p++;break;}
        if (!jw_expect(&c,',')) goto done;
    }
    jw_space(&c);
    ok=(seen&3U)==3U && c.p>=c.end && (want_label?(seen&4U)==4U:!(seen&4U)&&!label[0]);
done:
    return ok;
}
static int lk_empty_body(struct http_message *h) {
    if (!h->body.len) return 1;
    if (h->body.len>=64) return 0;
    char body[64];memcpy(body,h->body.p,h->body.len);body[h->body.len]=0;if (strlen(body)!=h->body.len) return 0;
    const char *p=body;ex_space(&p);if (*p++!='{') return 0;ex_space(&p);if (*p++!='}') return 0;ex_space(&p);return !*p;
}
static void lk_import_notify_catalog_changed(const char new_version[17]);
static void lk_notify_catalog_version(void) {
    char version[17];
    if (nx_lut_order_version(version)) lk_import_notify_catalog_changed(version);
}
static void lk_request(struct mg_connection *c,struct http_message *h,int action) {
    int tune_get=action==6 && !mg_vcmp(&h->method,"GET");
    int tune_post=action==6 && !mg_vcmp(&h->method,"POST");
    if (action==6) {
        if (!tune_get && !tune_post) { reply(c,405,"{\"error\":\"unsupported LUT tune method\"}");return; }
    } else if ((action && mg_vcmp(&h->method,"POST")) || (!action && mg_vcmp(&h->method,"GET"))) {
        reply(c,405,"{\"error\":\"unsupported LUT method\"}");return;
    }
    static char order_ids[NX_LUT_MAX_LOOKS][64];
    char order_version[17]="";unsigned int order_count=0;
    char manage_id[64]="",manage_label[192]="";
    char id[64]="";unsigned int strength=100;
    struct nx_lut_tune req_tune={{0}};unsigned int req_tune_mask=0;
    int req_tune_seen=0,req_has_id=0,req_has_strength=0,req_reset=0;
    if ((action==1 && !lk_select_id(h,id,&strength,&req_tune,&req_tune_mask,&req_tune_seen)) ||
        (action==2 && !lk_empty_body(h)) ||
        (action==3 && !lk_order_body(h,order_version,order_ids,&order_count)) ||
        (action==4 && !lk_manage_body(h,order_version,manage_id,manage_label,1)) ||
        (action==5 && !lk_manage_body(h,order_version,manage_id,manage_label,0)) ||
        (tune_post && !lk_tune_body(h,id,&req_has_id,&strength,&req_has_strength,&req_tune,&req_tune_mask,&req_reset))) {
        reply(c,400,"{\"error\":\"provide a valid id and optional integer strength from 0 to 100, valid 7-field tune (-10..10), a separate stock action, or a complete order list with its version\"}");return;
    }
    char query_id[64]="";int query_len=-1;
    if (tune_get) {
        query_len=mg_get_http_var(&h->query_string,"id",query_id,sizeof query_id);
        if (query_len==0 || (query_len>0 && !nx_lut_id_valid(query_id))) {
            reply(c,400,"{\"error\":\"invalid look id query parameter\"}");return;
        }
    }
    char root[PATH_MAX];if (!nx_lut_root(root)) { reply(c,503,"{\"error\":\"configured LUT root is invalid or unavailable\"}");return; }
    /* The first read after startup may restore a saved selection. */
    int lock=nx_lut_lock(1,1);
    if (lock<0) { reply(c,errno==EWOULDBLOCK || errno==EAGAIN?409:500,"{\"error\":\"LUT engine lock unavailable\"}");return; }
    /* Finish or roll back a publish a power cut interrupted. No-op when every
     * target exists, and safe under the same lock as all writers. */
    nx_lut_pub_recover_all();
    struct nx_lut_look looks[NX_LUT_MAX_LOOKS];int count=0,result=nx_lut_catalog(looks,&count);
    if (result) { close(lock);reply(c,503,"{\"error\":\"deployed looks.txt is missing or invalid\"}");return; }
    int request_pid=0,root_matches=0;
    if (action && action!=3 && action!=4 && action!=5 && !tune_get && !lk_hook(&request_pid,&root_matches)) { close(lock);reply(c,503,"{\"error\":\"current camera has no matching LUT hook and root\"}");return; }
    if (action==3) {
        char reason[64]="lut_order_write_failed";
        const char *order[NX_LUT_MAX_LOOKS];
        for (unsigned i=0;i<order_count;i++) order[i]=order_ids[i];
        if (!nx_lut_reorder_catalog(order_version,order,order_count,reason,sizeof reason)) {
            close(lock);
            int conflict=!strcmp(reason,"lut_order_version_mismatch")||!strcmp(reason,"lut_order_not_a_permutation")||
                !strcmp(reason,"lut_order_busy");
            int invalid=!strcmp(reason,"lut_order_catalog_invalid")||!strcmp(reason,"lut_order_cycle_invalid");
            char body[128];snprintf(body,sizeof body,"{\"error\":\"%s\"}",reason);
            reply(c,conflict?409:invalid?422:500,body);
            return;
        }
        lk_notify_catalog_version();
        result=nx_lut_catalog(looks,&count);
        if (result) { close(lock);reply(c,503,"{\"error\":\"deployed looks.txt is missing or invalid\"}");return; }
        lk_response(c,202,looks,count,"order");close(lock);return;
    }
    if (action==4||action==5) {
        char reason[64]="lut_manage_write_failed";
        int ok=action==4?
            nx_lut_rename_look(order_version,manage_id,manage_label,reason,sizeof reason):
            nx_lut_delete_look(order_version,manage_id,reason,sizeof reason,"deleted");
        if (!ok) {
            close(lock);
            int conflict=!strcmp(reason,"lut_manage_version_mismatch")||!strcmp(reason,"lut_manage_not_found")||
                !strcmp(reason,"lut_manage_selected")||!strcmp(reason,"lut_manage_blend_referenced")||
                !strcmp(reason,"lut_manage_protected")||!strcmp(reason,"lut_manage_busy");
            int invalid=!strcmp(reason,"lut_manage_label_invalid")||!strcmp(reason,"lut_manage_catalog_invalid")||
                !strcmp(reason,"lut_manage_cycle_invalid");
            char body[160];snprintf(body,sizeof body,"{\"error\":\"%s\"}",reason);
            reply(c,conflict?409:invalid?422:500,body);
            return;
        }
        lk_notify_catalog_version();
        result=nx_lut_catalog(looks,&count);
        if (result) { close(lock);reply(c,503,"{\"error\":\"deployed looks.txt is missing or invalid\"}");return; }
        lk_response(c,202,looks,count,action==4?"rename":"delete");close(lock);return;
    }
    if ((!action || tune_get) && lk_ready()) {
        int restored=nx_lut_restore_selection();
        if (restored) fprintf(stderr,"LUT saved selection not restored: %d\n",restored);
    }
    if (tune_get) {
        if (query_len>0) {
            int index=-1;for (int i=0;i<count;i++) if (!strcmp(query_id,looks[i].id)) { index=i;break; }
            if (index<0) { close(lock);reply(c,404,"{\"error\":\"id is not in deployed looks.txt\"}");return; }
            struct nx_lut_tune qt={{0}};unsigned int qs=100;
            int has_saved=nx_tune_load(root,query_id,&qt,&qs);
            mg_printf(c,"HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nTransfer-Encoding: chunked\r\nCache-Control: no-store\r\n\r\n");
            mg_printf_http_chunk(c,"{\"tune_supported\":true,\"id\":");json_string(c,query_id);
            mg_printf_http_chunk(c,",\"saved\":%s,\"strength\":%u,\"tune\":{",has_saved?"true":"false",qs);
            for (int i=0;i<NX_TUNE_FIELDS;i++) {
                if (i) mg_printf_http_chunk(c,",");
                mg_printf_http_chunk(c,"\"%s\":%d",lk_tune_keys[i],qt.value[i]);
            }
            mg_printf_http_chunk(c,"}}");mg_send_http_chunk(c,"",0);
            close(lock);return;
        }
        lk_response(c,200,looks,count,"tune_read");close(lock);return;
    }
    if (action==1) {
        if (!lk_strength_allowed(request_pid,strength)) { close(lock);reply(c,409,"{\"error\":\"current camera LUT hook does not support adjustable strength\"}");return; }
        int index=-1;for (int i=0;i<count;i++) if (!strcmp(id,looks[i].id)) { index=i;break; }
        if (index<0) { close(lock);reply(c,404,"{\"error\":\"id is not in deployed looks.txt\"}");return; }
        char path[256];int composed;
        if (!looks[index].table_valid || !nx_lut_validate_look(id,path,&composed)) { close(lock);reply(c,422,"{\"error\":\"look table is missing, outside root, or invalid\"}");return; }
        struct nx_lut_tune tune={{0}};nx_tune_load(root,id,&tune,NULL);
        if (req_tune_seen) {
            for (int i=0;i<NX_TUNE_FIELDS;i++) if (req_tune_mask&(1U<<i)) tune.value[i]=req_tune.value[i];
        }
        result=nx_tune_cache(id,&tune,strength,path);
        if (!result) result=nx_lut_stage_with_strength(path,strength,NULL);
        /* rc 6 means the selection is already persisted and only preview sync
         * was deferred/uncertain; tune still has to land on the card. */
        if ((!result||result==6) && req_tune_seen) {
            int saved=nx_tune_save(id,&tune,strength);
            if (!saved) { close(lock);reply(c,500,"{\"error\":\"lut_tune_save_failed\",\"mutation_may_have_been_applied\":true}");return; }
            if (saved<0) fprintf(stderr,"PERSIST-UNCONFIRMED per-look tuning written for %s\n",id);
        }
    } else if (action==2) result=nx_lut_stock();
    else if (tune_post) {
        unsigned int cur_gen=0,cur_strength=100;char cur_path[256]="",cur_id[64]="";
        struct nx_lut_tune cur_tune={{0}};
        int cur_exists=access(NX_LUT_SELECTION,F_OK)==0;
        int cur_parsed=cur_exists && nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&cur_gen,cur_path,&cur_strength) && cur_gen;
        int cur_identified=cur_parsed && nx_lut_selection_id(cur_path,cur_id,&cur_tune);
        if (!req_has_id) {
            if (!cur_exists || !cur_identified || !*cur_id) {
                close(lock);reply(c,409,"{\"error\":\"no active LUT selected; select a LUT first\"}");return;
            }
            strcpy(id,cur_id);
        }
        int index=-1;for (int i=0;i<count;i++) if (!strcmp(id,looks[i].id)) { index=i;break; }
        if (index<0) { close(lock);reply(c,404,"{\"error\":\"id is not in deployed looks.txt\"}");return; }
        char path[256];int composed;
        if (!looks[index].table_valid || !nx_lut_validate_look(id,path,&composed)) { close(lock);reply(c,422,"{\"error\":\"look table is missing, outside root, or invalid\"}");return; }
        struct nx_lut_tune tune={{0}};unsigned int saved_strength=100;
        int has_saved=nx_tune_load(root,id,&tune,&saved_strength);
        if (!req_has_strength) {
            if (cur_identified && !strcmp(cur_id,id)) strength=cur_strength;
            else if (has_saved && saved_strength<=100) strength=saved_strength;
            else strength=100;
        }
        if (!lk_strength_allowed(request_pid,strength)) { close(lock);reply(c,409,"{\"error\":\"current camera LUT hook does not support adjustable strength\"}");return; }
        if (req_reset) memset(&tune,0,sizeof tune);
        for (int i=0;i<NX_TUNE_FIELDS;i++) if (req_tune_mask&(1U<<i)) tune.value[i]=req_tune.value[i];
        result=nx_tune_cache(id,&tune,strength,path);
        if (!result) result=nx_lut_stage_with_strength(path,strength,NULL);
        if (!result||result==6) {
            int saved=nx_tune_save(id,&tune,strength);
            if (!saved) { close(lock);reply(c,500,"{\"error\":\"lut_tune_save_failed\",\"mutation_may_have_been_applied\":true}");return; }
            if (saved<0) fprintf(stderr,"PERSIST-UNCONFIRMED per-look tuning written for %s\n",id);
        }
    }
    if (result&&result!=6) { close(lock);reply(c,500,"{\"error\":\"could not stage LUT selection\",\"mutation_may_have_been_applied\":true}");return; }
    if (action) {
        int after_pid=0;
        if (!lk_hook(&after_pid,&root_matches) || after_pid!=request_pid) { close(lock);reply(c,503,"{\"error\":\"camera LUT hook changed while staging\",\"mutation_may_have_been_applied\":true}");return; }
    }
    lk_response(c,action?202:200,looks,count,action==1?"select":action==2?"stock":tune_post?"tune":"read");close(lock);
}
#include "look_import.h"
/* GET /api/v1/looks/baseline. Fixed read-only card path (no filename
 * input), forced-auth like import/time (see http_auth.h). Answers the
 * stock 3D baseline table and its CRC32 so the caller can verify the
 * composed table it uploads was built from this card's baseline. An
 * unavailable or invalid baseline is an explicit 503, never a substitute. */
static void lk_baseline_request(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"GET")) { reply(c,405,"{\"error\":\"unsupported LUT baseline method\"}");return; }
    char root[PATH_MAX];
    if (!nx_lut_root(root)) { reply(c,503,"{\"error\":\"lut_baseline_unavailable\"}");return; }
    char body[6144];
    if (!lk_import_baseline_json(root,body,sizeof body)) { reply(c,503,"{\"error\":\"lut_baseline_unavailable\"}");return; }
    reply(c,200,body);
}
/* POST /api/v1/looks/import. Auth is forced by the handler gate (this route
 * is not in nx_auth_public and stays closed when the global switch is off).
 * Success answers with the refreshed catalogue and its new order_version,
 * exactly like order/rename/delete. */
static void lk_import_request(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"POST")) { reply(c,405,"{\"error\":\"unsupported LUT import method\"}");return; }
    struct lk_import_request req;
    int parsed=lk_import_parse(h->body.p,h->body.len,&req);
    if (parsed) {
        int code=parsed==LK_IMPORT_PARSE_LABEL||parsed==LK_IMPORT_PARSE_TABLE?422:400;
        const char *token=parsed==LK_IMPORT_PARSE_ID?"lut_import_id_invalid":
            parsed==LK_IMPORT_PARSE_LABEL?"lut_import_label_invalid":
            parsed==LK_IMPORT_PARSE_VERSION?"lut_import_version_invalid":
            parsed==LK_IMPORT_PARSE_TABLE?"lut_import_table_invalid":
            parsed==LK_IMPORT_PARSE_BASELINE?"lut_import_baseline_invalid":"lut_import_invalid_body";
        char body[96];snprintf(body,sizeof body,"{\"error\":\"%s\"}",token);
        lk_import_request_dispose(&req);
        reply(c,code,body);return;
    }
    char root[PATH_MAX];
    if (!nx_lut_root(root)) { lk_import_request_dispose(&req);reply(c,503,"{\"error\":\"configured LUT root is invalid or unavailable\"}");return; }
    int lock=nx_lut_lock(1,1);
    if (lock<0) {
        int busy=errno==EWOULDBLOCK||errno==EAGAIN;
        lk_import_request_dispose(&req);
        reply(c,busy?409:500,busy?"{\"error\":\"lut_import_busy\"}":"{\"error\":\"LUT engine lock unavailable\"}");return;
    }
    nx_lut_pub_recover_all();
    int imported=lk_import_apply_locked(&req);
    lk_import_request_dispose(&req);
    if (imported==LK_IMPORT_DONE_NEW || imported==LK_IMPORT_DONE_EXISTING) {
        struct nx_lut_look looks[NX_LUT_MAX_LOOKS];int count=0;
        if (nx_lut_catalog(looks,&count)) { close(lock);reply(c,503,"{\"error\":\"deployed looks.txt is missing or invalid\"}");return; }
        lk_response(c,imported==LK_IMPORT_DONE_NEW?202:200,looks,count,
                    imported==LK_IMPORT_DONE_NEW?"import":"import-existing");
        close(lock);return;
    }
    close(lock);
    int code;const char *token;
    switch (imported) {
    case LK_IMPORT_ERR_VERSION_MISMATCH: code=409;token="lut_import_version_mismatch";break;
    case LK_IMPORT_ERR_ID_EXISTS: code=409;token="lut_import_id_exists";break;
    case LK_IMPORT_ERR_CATALOG_FULL: code=409;token="lut_import_catalog_full";break;
    case LK_IMPORT_ERR_BUSY: code=409;token="lut_import_busy";break;
    case LK_IMPORT_ERR_CATALOG_INVALID: code=422;token="lut_import_catalog_invalid";break;
    case LK_IMPORT_ERR_TABLE_INVALID: code=422;token="lut_import_table_invalid";break;
    case LK_IMPORT_ERR_NO_SPACE: code=507;token="lut_import_no_space";break;
    case LK_IMPORT_ERR_DURABILITY_UNCONFIRMED: code=500;token="lut_import_durability_unconfirmed";break;
    case LK_IMPORT_ERR_BASELINE_MISMATCH: code=409;token="lut_import_baseline_mismatch";break;
    case LK_IMPORT_ERR_BASELINE_UNAVAILABLE: code=503;token="lut_import_baseline_unavailable";break;
    default: code=500;token="lut_import_write_failed";break;
    }
    char body[96];snprintf(body,sizeof body,"{\"error\":\"%s\"}",token);reply(c,code,body);
}
