/* Manual lens preset add/delete UI. Keeps the existing lenses.txt layout:
 * key|name|min_focal|max_focal, and uses the card-safe atomic writer. */
#ifndef NXUI_FEATURE_LENSES_H
#define NXUI_FEATURE_LENSES_H
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "nx_atomic_write.h"

static void lut_place(float,float,float,float);
static int lut_button(const char *,int);
static void feature_draw_text(struct nk_command_buffer *canvas,struct nk_rect box,
                              const char *text,const struct nk_user_font *font,
                              struct nk_color color,int right);

enum {
    LENS_MODAL_NONE=0,
    LENS_MODAL_ADD,
    LENS_MODAL_DELETE,
    LENS_MODAL_CS
};
enum {
    LENS_KEY_NONE=0,
    LENS_KEY_NAME,
    LENS_KEY_NUMBER
};

static int lens_modal_mode=LENS_MODAL_NONE;
static int lens_form_focus=0;
static int lens_type=0; /* 0 prime, 1 zoom */
static char lens_name[25];
static char lens_focal1[6]="50",lens_focal2[6]="50";
static char lens_modal_error[64];
static int lens_delete_index=-1;
static char lens_delete_label[128];
static int lens_confirm_yes=0;
static int lens_key_kind=LENS_KEY_NONE;
static int lens_key_field=0;
static int lens_key_focus=0;
static char lens_name_backup[sizeof lens_name];
static char lens_num_backup[sizeof lens_focal1],lens_num_buf[sizeof lens_focal1];

static const char lens_char_list[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./+";

enum {
    LENS_CS_UNKNOWN=0,
    LENS_CS_OFF,
    LENS_CS_PENDING,
    LENS_CS_ON,
    LENS_CS_FAILED
};
enum {
    LENS_CS_ACT_NONE=0,
    LENS_CS_ACT_STATUS,
    LENS_CS_ACT_ON,
    LENS_CS_ACT_OFF
};
static int lens_cs_state=LENS_CS_UNKNOWN;
static int lens_cs_known=0;
static int lens_cs_busy=0;
static int lens_cs_wait_action=LENS_CS_ACT_NONE;
static int lens_cs_need_status=0;
static int lens_cs_was_lens_page=0;
static int lens_cs_focus=0;
static char lens_cs_detail[160];

static void lens_show_page3(void);

static const char *lens_cs_state_text(void) {
    if(lens_cs_busy)
        return lens_cs_wait_action==LENS_CS_ACT_STATUS?"读取中…":"切换中…";
    switch(lens_cs_state) {
        case LENS_CS_OFF:return "关";
        case LENS_CS_PENDING:return "待生效";
        case LENS_CS_ON:return "开";
        case LENS_CS_FAILED:return "失败";
        default:return lens_cs_known?"未知":"读取中…";
    }
}

static void lens_cs_first_line(const char *raw,char *out,size_t cap) {
    if(!out||!cap)return;
    out[0]=0;
    if(!raw)return;
    while(*raw=='\r'||*raw=='\n')raw++;
    const char *end=strchr(raw,'\n');
    size_t n=end?(size_t)(end-raw):strlen(raw);
    while(n>0&&(raw[n-1]=='\r'||raw[n-1]==' '||raw[n-1]=='\t'))n--;
    if(n>=cap)n=cap-1;
    while(n>0&&((unsigned char)raw[n]&0xc0)==0x80)n--;
    memcpy(out,raw,n);out[n]=0;
}

static int lens_cs_parse_state(const char *raw,char *first,size_t cap) {
    if(first&&cap)first[0]=0;
    if(!raw||!*raw)return LENS_CS_UNKNOWN;
    lens_cs_first_line(raw,first,cap);
    int state=LENS_CS_UNKNOWN;
    const char *p=raw;
    while(p&&*p) {
        const char *e=strchr(p,'\n');
        size_t len=e?(size_t)(e-p):strlen(p);
        while(len>0&&(p[len-1]=='\r'||p[len-1]==' '||p[len-1]=='\t'))len--;
        if(len>=9&&!memcmp(p,"CS_STATE=",9)) {
            const char *v=p+9;size_t n=len-9;
            if(n==3&&!memcmp(v,"off",3))state=LENS_CS_OFF;
            else if(n==2&&!memcmp(v,"on",2))state=LENS_CS_ON;
            else if(n==7&&!memcmp(v,"pending",7))state=LENS_CS_PENDING;
            else if(n==6&&!memcmp(v,"failed",6))state=LENS_CS_FAILED;
            else state=LENS_CS_UNKNOWN;
        }
        if(!e)break;
        p=e+1;
    }
    return state;
}

static int lens_cs_start(int action) {
    if(child||lens_cs_busy) {
        message("请等待当前操作完成");
        return 0;
    }
    const char *command=action==LENS_CS_ACT_ON?"lens-cs-on":
        action==LENS_CS_ACT_OFF?"lens-cs-off":"lens-cs-status";
    lens_cs_wait_action=action;
    lens_cs_busy=1;
    lens_cs_need_status=0;
    lens_cs_detail[0]=0;
    start_mfw_action(command);
    if(!child) {
        lens_cs_busy=0;
        lens_cs_wait_action=LENS_CS_ACT_NONE;
        lens_cs_known=1;
        lens_cs_state=LENS_CS_UNKNOWN;
        message(action==LENS_CS_ACT_STATUS?"偏绿修复状态读取失败":"偏绿修复操作启动失败");
        if(mfw_preview==3)lens_show_page3();
        dirty=1;
        return 0;
    }
    if(mfw_preview==3)lens_show_page3();
    dirty=1;
    return 1;
}

static void lens_cs_finish(void) {
    int action=lens_cs_wait_action;
    char first[160];
    const char *raw=output;
    int state=lens_cs_parse_state(raw,first,sizeof first);
    lens_cs_busy=0;
    lens_cs_wait_action=LENS_CS_ACT_NONE;
    lens_cs_known=1;
    lens_cs_state=state;
    snprintf(lens_cs_detail,sizeof lens_cs_detail,"%s",first);
    if(mfw_preview!=3)return;
    lens_show_page3();
    if(state==LENS_CS_FAILED||state==LENS_CS_UNKNOWN) {
        if(first[0])message(first);
        else message(action==LENS_CS_ACT_STATUS?"偏绿修复状态读取失败":"偏绿修复操作失败");
    } else if(action!=LENS_CS_ACT_STATUS&&first[0]) {
        message(first);
    }
    dirty=1;
}

static void lens_cs_tick(void) {
    int lens_page=mfw_services && menu && !mfw_readonly && mfw_preview==3;
    if(lens_page&&!lens_cs_was_lens_page)lens_cs_need_status=1;
    lens_cs_was_lens_page=lens_page;
    if(lens_cs_busy&&lens_cs_wait_action!=LENS_CS_ACT_NONE&&!child)
        lens_cs_finish();
    if(lens_page&&lens_cs_need_status&&!child&&!lens_cs_busy) {
        lens_cs_need_status=0;
        lens_cs_start(LENS_CS_ACT_STATUS);
    }
}

static int feature_lens_modal_active(void) {
    return lens_modal_mode!=LENS_MODAL_NONE;
}

static void lens_set_error(const char *text) {
    snprintf(lens_modal_error,sizeof lens_modal_error,"%s",text?text:"");
    dirty=1;
}

static void lens_modal_close(void) {
    lens_modal_mode=LENS_MODAL_NONE;
    lens_key_kind=LENS_KEY_NONE;
    lens_modal_error[0]=0;
    dirty=1;
}

static void lens_cs_open_modal(void) {
    if(lens_modal_mode!=LENS_MODAL_NONE)return;
    lens_modal_mode=LENS_MODAL_CS;
    lens_cs_focus=(lens_cs_state==LENS_CS_ON)?1:0;
    lens_modal_error[0]=0;
    lens_key_kind=LENS_KEY_NONE;
    lens_cs_need_status=1;
    dirty=1;
}

static void lens_cs_choose(int want_on) {
    if(lens_modal_mode!=LENS_MODAL_CS)return;
    if(child||lens_cs_busy) {
        lens_set_error("请等待当前操作完成");
        return;
    }
    if(!lens_cs_start(want_on?LENS_CS_ACT_ON:LENS_CS_ACT_OFF)) {
        lens_set_error("启动失败");
        return;
    }
    lens_modal_close();
}

static int lens_form_valid_field(int field) {
    if(field==3)return lens_type!=0;
    return field>=0&&field<=5;
}

static int lens_form_move(int cur,int dir) {
    int next=cur;
    for(int i=0;i<8;i++){
        next+=dir;
        if(next<0)next=5;
        else if(next>5)next=0;
        if(lens_form_valid_field(next))return next;
    }
    return cur;
}

static int lens_key_count(void) {
    if(lens_key_kind==LENS_KEY_NAME)return (int)strlen(lens_char_list)+4;
    if(lens_key_kind==LENS_KEY_NUMBER)return 13;
    return 0;
}

static int lens_key_cols(void) {
    return lens_key_kind==LENS_KEY_NAME?12:4;
}

static void lens_key_label(int index,char *out,size_t cap) {
    if(lens_key_kind==LENS_KEY_NAME) {
        int n=(int)strlen(lens_char_list);
        if(index<n)snprintf(out,cap,"%c",lens_char_list[index]);
        else {
            static const char *names[]={"空格","删除","完成","取消"};
            int k=index-n;
            snprintf(out,cap,"%s",(k>=0&&k<4)?names[k]:"");
        }
    } else if(lens_key_kind==LENS_KEY_NUMBER) {
        if(index<10)snprintf(out,cap,"%d",index);
        else {
            static const char *names[]={"删除","完成","取消"};
            int k=index-10;
            snprintf(out,cap,"%s",(k>=0&&k<3)?names[k]:"");
        }
    } else out[0]=0;
}

static void lens_key_open(int kind,int field) {
    lens_key_kind=kind;
    lens_key_field=field;
    lens_key_focus=0;
    lens_modal_error[0]=0;
    if(kind==LENS_KEY_NAME) {
        snprintf(lens_name_backup,sizeof lens_name_backup,"%s",lens_name);
    } else {
        const char *src=field==2?lens_focal1:lens_focal2;
        snprintf(lens_num_backup,sizeof lens_num_backup,"%s",src);
        snprintf(lens_num_buf,sizeof lens_num_buf,"%s",src);
    }
    dirty=1;
}

static void lens_key_commit_number(int keep) {
    if(!keep)snprintf(lens_num_buf,sizeof lens_num_buf,"%s",lens_num_backup);
    char *dst=lens_key_field==2?lens_focal1:lens_focal2;
    snprintf(dst,6,"%s",lens_num_buf);
    lens_key_kind=LENS_KEY_NONE;
    dirty=1;
}

static void lens_key_press(int index) {
    if(lens_key_kind==LENS_KEY_NAME) {
        int n=(int)strlen(lens_char_list);
        size_t len=strlen(lens_name);
        if(index>=0&&index<n) {
            if(len<sizeof lens_name-1){lens_name[len]=lens_char_list[index];lens_name[len+1]=0;}
        } else if(index==n) {
            if(len<sizeof lens_name-1){lens_name[len]=' ';lens_name[len+1]=0;}
        } else if(index==n+1) {
            if(len>0)lens_name[len-1]=0;
        } else if(index==n+2) {
            lens_key_kind=LENS_KEY_NONE;
        } else if(index==n+3) {
            snprintf(lens_name,sizeof lens_name,"%s",lens_name_backup);
            lens_key_kind=LENS_KEY_NONE;
        }
    } else if(lens_key_kind==LENS_KEY_NUMBER) {
        size_t len=strlen(lens_num_buf);
        if(index>=0&&index<10) {
            if(len<sizeof lens_num_buf-1){lens_num_buf[len]=(char)('0'+index);lens_num_buf[len+1]=0;}
        } else if(index==10) {
            if(len>0)lens_num_buf[len-1]=0;
        } else if(index==11) {
            lens_key_commit_number(1);
        } else if(index==12) {
            lens_key_commit_number(0);
        }
    }
    dirty=1;
}

static void lens_key_move(int dx,int dy) {
    int count=lens_key_count();
    if(count<=0)return;
    int cols=lens_key_cols();
    int index=lens_key_focus;
    if(dx) {
        index+=dx;
        if(index<0)index=count-1;
        else if(index>=count)index=0;
    }
    if(dy) {
        index+=dy*cols;
        while(index<0)index+=count;
        while(index>=count)index-=count;
    }
    if(index<0||index>=count)index=0;
    lens_key_focus=index;
    dirty=1;
}

static int lens_name_valid(void) {
    int has_text=0;
    for(const char *p=lens_name;*p;p++) {
        unsigned char c=(unsigned char)*p;
        if(c<' '||c>126||c=='|')return 0;
        if(c!=' ')has_text=1;
    }
    return has_text;
}

static int lens_parse_focal(const char *text,int *out) {
    if(!text||!*text)return 0;
    int v=0,n=0;
    for(const char *p=text;*p;p++) {
        if(*p<'0'||*p>'9'||n>=4)return 0;
        v=v*10+(*p-'0');
        n++;
    }
    if(v<1||v>2000)return 0;
    *out=v;
    return 1;
}

static int lens_read_all(char **out,size_t *out_len) {
    const char *data=nx_ui_data_root();
    char path[NXUI_PATH];
    if(!out||!out_len||!data||!*data)return 0;
    int path_n=snprintf(path,sizeof path,"%s/lenses.txt",data);
    if(path_n<0||path_n>=(int)sizeof path)return 0;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0) {
        if(errno==ENOENT) {
            char *empty=(char *)malloc(1);
            if(!empty)return 0;
            empty[0]=0;
            *out=empty;*out_len=0;
            return 1;
        }
        return 0;
    }
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<0||st.st_size>65535) {
        close(fd);return 0;
    }
    size_t len=(size_t)st.st_size;
    char *buf=(char *)malloc(len+1);
    if(!buf){close(fd);return 0;}
    size_t got=0;
    while(got<len) {
        ssize_t n=read(fd,buf+got,len-got);
        if(n<0&&errno==EINTR)continue;
        if(n<=0)break;
        got+=(size_t)n;
    }
    close(fd);
    if(got!=len){free(buf);return 0;}
    buf[len]=0;
    *out=buf;*out_len=len;
    return 1;
}

static int lens_write_all(const char *text,size_t len) {
    const char *root=nx_ui_data_root();
    if(mfw_readonly||!root||!*root)return 0;
    return nx_atomic_text_write_card(root,"lenses.txt",text,len);
}

static int lens_line_is_data(const char *line,size_t len) {
    size_t i=0;
    while(i<len&&(line[i]==' '||line[i]=='\t'))i++;
    if(i>=len)return 0;
    if(line[i]=='\n'||line[i]=='\r'||line[i]=='#')return 0;
    return 1;
}

static int lens_count_data(const char *buf,size_t len) {
    int count=0;
    size_t i=0;
    while(i<len) {
        size_t start=i;
        while(i<len&&buf[i]!='\n')i++;
        if(i<len)i++;
        if(lens_line_is_data(buf+start,i-start))count++;
    }
    return count;
}

static int lens_key_used(const char *buf,size_t len,const char *key) {
    size_t key_len=strlen(key);
    size_t i=0;
    while(i<len) {
        size_t start=i;
        while(i<len&&buf[i]!='\n')i++;
        if(i<len)i++;
        size_t line_len=i-start;
        if(!lens_line_is_data(buf+start,line_len))continue;
        size_t k=0;
        while(k<line_len&&(buf[start+k]==' '||buf[start+k]=='\t'))k++;
        const char *line=buf+start+k;
        size_t rest=line_len-k;
        const char *bar=(const char *)memchr(line,'|',rest);
        if(bar&&(size_t)(bar-line)==key_len&&!memcmp(line,key,key_len))return 1;
    }
    return 0;
}

static void lens_make_key(const char *buf,size_t len,char *out,size_t cap) {
    for(int n=1;n<10000;n++) {
        snprintf(out,cap,"custom-%d",n);
        if(!lens_key_used(buf,len,out))return;
    }
    snprintf(out,cap,"custom-new");
}

static int lens_remove_line(const char *src,size_t len,int target,char **out,size_t *out_len) {
    char *dst=(char *)malloc(len+1);
    if(!dst)return 0;
    size_t i=0,used=0;
    int removed=0;
    const struct nx_ui_lens *selected=&feature_lenses[target];
    while(i<len) {
        size_t start=i;
        while(i<len&&src[i]!='\n')i++;
        if(i<len)i++;
        size_t line_len=i-start;
        size_t idlen=strlen(selected->id);
        if(line_len>idlen&&src[start+idlen]=='|'&&!memcmp(src+start,selected->id,idlen)) {
            struct nx_ui_lens row;
            if(removed||sscanf(src+start,"%63[^|]|%127[^|]|%d|%d",row.id,row.label,&row.min,&row.max)!=4||
               strcmp(row.label,lens_delete_label)||row.min!=selected->min||row.max!=selected->max) {
                free(dst);return 0;
            }
            removed=1;continue;
        }
        memcpy(dst+used,src+start,line_len);
        used+=line_len;
    }
    if(!removed){free(dst);return 0;}
    dst[used]=0;
    *out=dst;*out_len=used;
    return 1;
}

static void lens_show_page3(void) {
    int row=mfw_selected;
    feature_page(3);
    mfw_selected=row>=0&&row<item_count?row:0;
    dirty=1;
}

static void lens_do_save(void) {
    if(!lens_name_valid()) {
        lens_set_error("请填写名称");
        lens_form_focus=0;
        return;
    }
    int f1=0,f2=0;
    if(!lens_parse_focal(lens_focal1,&f1)) {
        lens_set_error("焦距无效");
        lens_form_focus=2;
        return;
    }
    if(lens_type) {
        if(!lens_parse_focal(lens_focal2,&f2)) {
            lens_set_error("焦距无效");
            lens_form_focus=3;
            return;
        }
        if(f1>f2) {
            lens_set_error("焦距范围无效");
            lens_form_focus=2;
            return;
        }
    } else f2=f1;
    char *buf=NULL;size_t len=0;
    if(!lens_read_all(&buf,&len)) {
        lens_set_error("镜头库读取失败");
        return;
    }
    if(lens_count_data(buf,len)>=64) {
        free(buf);
        lens_set_error("预设已满");
        return;
    }
    char key[32];
    lens_make_key(buf,len,key,sizeof key);
    char line[192];
    int line_n=snprintf(line,sizeof line,"%s|%s|%d|%d\n",key,lens_name,f1,f2);
    if(line_n<=0||line_n>=(int)sizeof line||(size_t)line_n+len+2>65535) {
        free(buf);
        lens_set_error("名称过长");
        return;
    }
    int need_nl=len>0&&buf[len-1]!='\n';
    size_t out_len=len+(size_t)(need_nl?1:0)+(size_t)line_n;
    char *out=(char *)malloc(out_len+1);
    if(!out) {
        free(buf);
        lens_set_error("保存失败");
        return;
    }
    if(len)memcpy(out,buf,len);
    size_t pos=len;
    if(need_nl)out[pos++]='\n';
    memcpy(out+pos,line,(size_t)line_n);
    pos+=(size_t)line_n;
    out[pos]=0;
    int saved=lens_write_all(out,pos);
    free(out);free(buf);
    if(saved==0) {
        lens_set_error("保存失败");
        return;
    }
    lens_modal_close();
    char choice[64];
    snprintf(choice,sizeof choice,"%s %d\n",key,f1);
    int chosen=nx_ui_pref_write("lens-choice",choice);
    lens_show_page3();
    if(!chosen)message("已保存，未选中镜头");
    else if(saved<0)message("已保存，未确认持久化");
    else message("镜头已保存");
}

static void lens_do_delete(void) {
    char *buf=NULL;size_t len=0;
    if(!lens_read_all(&buf,&len)) {
        lens_set_error("镜头库读取失败");
        return;
    }
    char *out=NULL;size_t out_len=0;
    if(!lens_remove_line(buf,len,lens_delete_index,&out,&out_len)) {
        free(buf);
        lens_set_error("镜头库已变化，请刷新");
        return;
    }
    free(buf);
    int saved=lens_write_all(out,out_len);
    free(out);
    if(saved==0) {
        lens_set_error("删除失败");
        return;
    }
    lens_modal_close();
    int cleared=nx_ui_pref_write("lens-choice","none 0\n");
    lens_show_page3();
    if(!cleared)message("已删除，当前选择清除失败");
    else message(saved<0?"已删除，未确认持久化":"镜头已删除");
}

static void lens_form_activate(int field) {
    lens_modal_error[0]=0;
    if(field==0)lens_key_open(LENS_KEY_NAME,0);
    else if(field==1) {
        lens_type=!lens_type;
        dirty=1;
    } else if(field==2)lens_key_open(LENS_KEY_NUMBER,2);
    else if(field==3)lens_key_open(LENS_KEY_NUMBER,3);
    else if(field==4)lens_do_save();
    else if(field==5)lens_modal_close();
}

static void feature_lens_open_add(void) {
    lens_modal_mode=LENS_MODAL_ADD;
    lens_form_focus=0;
    lens_type=0;
    lens_name[0]=0;
    snprintf(lens_focal1,sizeof lens_focal1,"50");
    snprintf(lens_focal2,sizeof lens_focal2,"50");
    lens_modal_error[0]=0;
    lens_key_kind=LENS_KEY_NONE;
    dirty=1;
}

static void feature_lens_open_delete(void) {
    if(feature_lens_selected<0||feature_lens_selected>=feature_lens_count) {
        message("先选择要删除的镜头");
        return;
    }
    lens_modal_mode=LENS_MODAL_DELETE;
    lens_delete_index=feature_lens_selected;
    snprintf(lens_delete_label,sizeof lens_delete_label,"%s",feature_lenses[feature_lens_selected].label);
    lens_confirm_yes=0;
    lens_modal_error[0]=0;
    lens_key_kind=LENS_KEY_NONE;
    dirty=1;
}

static int feature_lens_activate(int index) {
    if(index<0||index>=item_count)return 0;
    const char *command=items[index].command;
    if(!strcmp(command,"cs-fix")) {lens_cs_open_modal();return 1;}
    if(!strcmp(command,"lens-cs-probe")) {start_mfw_action(command);return 1;}
    if(!strcmp(command,"lens-add")) {
        feature_lens_open_add();
        return 1;
    }
    if(!strcmp(command,"lens-delete")) {
        feature_lens_open_delete();
        return 1;
    }
    if(!strcmp(command,"lens-refresh")) {
        lens_show_page3();
        message("镜头列表已刷新");
        return 1;
    }
    return 0;
}

static void feature_lens_modal_cancel(void) {
    if(lens_key_kind!=LENS_KEY_NONE) {
        if(lens_key_kind==LENS_KEY_NAME) {
            snprintf(lens_name,sizeof lens_name,"%s",lens_name_backup);
            lens_key_kind=LENS_KEY_NONE; dirty=1;
        }
        else
            lens_key_commit_number(0);
        return;
    }
    lens_modal_close();
}

static void feature_lens_modal_ok(void) {
    if(lens_key_kind!=LENS_KEY_NONE) {
        lens_key_press(lens_key_focus);
        return;
    }
    if(lens_modal_mode==LENS_MODAL_CS) {
        lens_cs_choose(lens_cs_focus==0);
        return;
    }
    if(lens_modal_mode==LENS_MODAL_DELETE) {
        if(lens_confirm_yes)lens_do_delete();
        else lens_modal_close();
        return;
    }
    if(lens_modal_mode==LENS_MODAL_ADD)lens_form_activate(lens_form_focus);
}

static void feature_lens_modal_step(int delta) {
    if(!feature_lens_modal_active()||delta==0)return;
    int dir=delta>0?1:-1;
    if(lens_key_kind!=LENS_KEY_NONE) {
        lens_key_move(dir,0);
        return;
    }
    if(lens_modal_mode==LENS_MODAL_CS) {
        lens_cs_focus=!lens_cs_focus;
        dirty=1;
        return;
    }
    if(lens_modal_mode==LENS_MODAL_DELETE) {
        lens_confirm_yes=!lens_confirm_yes;
        dirty=1;
        return;
    }
    lens_form_focus=lens_form_move(lens_form_focus,dir);
    dirty=1;
}

static int feature_lens_modal_key(int left,int right,int up,int down,int ok) {
    if(!feature_lens_modal_active())return 0;
    if(lens_key_kind!=LENS_KEY_NONE) {
        if(left)lens_key_move(-1,0);
        if(right)lens_key_move(1,0);
        if(up)lens_key_move(0,-1);
        if(down)lens_key_move(0,1);
        if(ok)lens_key_press(lens_key_focus);
        return 1;
    }
    if(lens_modal_mode==LENS_MODAL_CS) {
        if(left||right||up||down) {
            lens_cs_focus=!lens_cs_focus;
            dirty=1;
        }
        if(ok)feature_lens_modal_ok();
        return 1;
    }
    if(lens_modal_mode==LENS_MODAL_DELETE) {
        if(left||right||up||down) {
            lens_confirm_yes=!lens_confirm_yes;
            dirty=1;
        }
        if(ok)feature_lens_modal_ok();
        return 1;
    }
    if(left||up) {
        lens_form_focus=lens_form_move(lens_form_focus,-1);
        dirty=1;
    } else if(right||down) {
        lens_form_focus=lens_form_move(lens_form_focus,1);
        dirty=1;
    }
    if(ok)feature_lens_modal_ok();
    return 1;
}

static void lens_draw_text(struct nk_command_buffer *canvas,struct nk_rect box,
                           const char *text,const struct nk_user_font *font,
                           struct nk_color color,int right) {
    feature_draw_text(canvas,box,text,font,color,right);
}

static void feature_lens_draw_modal(void) {
    const struct nk_user_font *font=ctx->style.font;
    const struct nk_color ink=nk_rgb(228,236,246),soft=nk_rgb(164,179,196);
    const struct nk_color err=nk_rgb(240,150,140);
    struct nk_style_button saved=ctx->style.button;
    ctx->style.button.rounding=3;
    ctx->style.button.border=0;
    ctx->style.button.text_alignment=NK_TEXT_CENTERED;
    ctx->style.button.normal=nk_style_item_color(nk_rgb(28,32,38));
    ctx->style.button.hover=nk_style_item_color(nk_rgb(43,50,60));
    int act=-1;
    if(nk_begin(ctx,"NXWA",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)) {
        const float area=(float)width-32;
        struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
        nk_layout_space_begin(ctx,NK_STATIC,(float)height-18,80);
        if(lens_key_kind!=LENS_KEY_NONE) {
            const char *title=lens_key_kind==LENS_KEY_NAME?"输入镜头名称":
                (lens_key_field==2?"输入焦距":"输入最长焦距");
            lut_place(4,10,area,38);
            nk_label_colored(ctx,title,NK_TEXT_LEFT,ink);
            char preview[80];
            if(lens_key_kind==LENS_KEY_NAME)snprintf(preview,sizeof preview,"%s_",lens_name);
            else snprintf(preview,sizeof preview,"%s_",lens_num_buf);
            struct nk_rect pbox=nk_layout_space_rect_to_screen(ctx,nk_rect(20,56,area-32,38));
            nk_fill_rect(canvas,pbox,3,nk_rgb(35,41,50));
            lens_draw_text(canvas,nk_rect(pbox.x+10,pbox.y+8,pbox.w-20,24),preview,font,ink,0);
            int count=lens_key_count(),cols=lens_key_cols();
            float cell_w=(area-8-(cols-1)*3)/cols;
            for(int i=0;i<count;i++) {
                int row=i/cols,col=i%cols;
                float x=6+col*(cell_w+3),y=104+row*40;
                lut_place(x,y,cell_w,34);
                char label[12];
                lens_key_label(i,label,sizeof label);
                if(lut_button(label,i==lens_key_focus))act=200+i;
            }
            lut_place(4,436,area,30);
            lens_draw_text(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(8,436,area-8,26)),
                lens_modal_error[0]?lens_modal_error:"方向键选择 · OK 输入",font,
                lens_modal_error[0]?err:soft,0);
        } else if(lens_modal_mode==LENS_MODAL_CS) {
            lut_place(4,12,area,40);
            nk_label_colored(ctx,"偏绿修复",NK_TEXT_LEFT,ink);
            char state_line[80];
            snprintf(state_line,sizeof state_line,"当前：%s",lens_cs_state_text());
            struct nk_rect box=nk_layout_space_rect_to_screen(ctx,nk_rect(20,76,area-32,84));
            nk_fill_rect(canvas,box,4,nk_rgb(30,35,43));
            lens_draw_text(canvas,nk_rect(box.x+14,box.y+14,box.w-28,26),state_line,font,ink,0);
            lens_draw_text(canvas,nk_rect(box.x+14,box.y+46,box.w-28,22),
                lens_cs_busy?"正在处理，请稍候…":"实验功能 · 仅本次相机进程有效",font,soft,0);
            float bw=(area-12)/2;
            lut_place(4,244,bw,48);
            if(lut_button("开启",lens_cs_focus==0))act=400;
            lut_place(4+bw+8,244,bw,48);
            if(lut_button("关闭",lens_cs_focus==1))act=401;
            if(lens_modal_error[0]) {
                struct nk_rect ebox=nk_layout_space_rect_to_screen(ctx,nk_rect(20,310,area-32,30));
                lens_draw_text(canvas,ebox,lens_modal_error,font,err,0);
            } else if(lens_cs_detail[0]) {
                int bad=lens_cs_state==LENS_CS_FAILED||lens_cs_state==LENS_CS_UNKNOWN;
                struct nk_rect dbox=nk_layout_space_rect_to_screen(ctx,nk_rect(20,310,area-32,30));
                lens_draw_text(canvas,dbox,lens_cs_detail,font,bad?err:soft,0);
            }
        } else if(lens_modal_mode==LENS_MODAL_DELETE) {
            lut_place(4,12,area,40);
            nk_label_colored(ctx,"删除镜头",NK_TEXT_LEFT,ink);
            struct nk_rect box=nk_layout_space_rect_to_screen(ctx,nk_rect(20,76,area-32,84));
            nk_fill_rect(canvas,box,4,nk_rgb(30,35,43));
            lens_draw_text(canvas,nk_rect(box.x+14,box.y+14,box.w-28,26),lens_delete_label,font,ink,0);
            lens_draw_text(canvas,nk_rect(box.x+14,box.y+46,box.w-28,22),
                "删除后清除当前选择",font,soft,0);
            float bw=(area-12)/2;
            lut_place(4,244,bw,48);
            if(lut_button("取消",!lens_confirm_yes))act=300;
            lut_place(4+bw+8,244,bw,48);
            if(lut_button("删除",lens_confirm_yes))act=301;
            if(lens_modal_error[0]) {
                struct nk_rect ebox=nk_layout_space_rect_to_screen(ctx,nk_rect(20,310,area-32,30));
                lens_draw_text(canvas,ebox,lens_modal_error,font,err,0);
            }
        } else {
            lut_place(4,10,area,38);
            nk_label_colored(ctx,"新增镜头",NK_TEXT_LEFT,ink);
            int fields[6],count=0;
            fields[count++]=0;fields[count++]=1;fields[count++]=2;
            if(lens_type)fields[count++]=3;
            fields[count++]=4;fields[count++]=5;
            float y=64;
            for(int i=0;i<count;i++) {
                int field=fields[i];
                if(field==4||field==5)y+=10;
                const char *caption=field==0?"名称":field==1?"类型":
                    field==2?(lens_type?"最短焦距":"焦距"):field==3?"最长焦距":
                    field==4?"保存":"取消";
                char value[80];
                if(field==0)snprintf(value,sizeof value,"%s",lens_name[0]?lens_name:"未填写");
                else if(field==1)snprintf(value,sizeof value,"%s",lens_type?"变焦":"定焦");
                else if(field==2)snprintf(value,sizeof value,"%s mm",lens_focal1);
                else if(field==3)snprintf(value,sizeof value,"%s mm",lens_focal2);
                else value[0]=0;
                lut_place(4,y,area,field==4||field==5?48:42);
                struct nk_rect bounds=nk_widget_bounds(ctx);
                int clicked=lut_button("",field==lens_form_focus);
                if(clicked)act=100+field;
                if(field==4||field==5) {
                    struct nk_rect text=nk_rect(bounds.x+10,bounds.y+(bounds.h-font->height)/2,
                        bounds.w-20,font->height);
                    lens_draw_text(canvas,text,caption,font,ink,1);
                } else {
                    struct nk_rect cap=nk_rect(bounds.x+12,bounds.y+7,bounds.w*0.45f,22);
                    struct nk_rect val=nk_rect(bounds.x+bounds.w*0.48f,bounds.y+7,
                        bounds.w*0.48f,22);
                    lens_draw_text(canvas,cap,caption,font,ink,0);
                    lens_draw_text(canvas,val,value,font,soft,1);
                }
                y+=(field==4||field==5?52:46);
            }
            if(lens_modal_error[0]) {
                struct nk_rect ebox=nk_layout_space_rect_to_screen(ctx,nk_rect(20,410,area-32,28));
                lens_draw_text(canvas,ebox,lens_modal_error,font,err,0);
            } else {
                struct nk_rect hint=nk_layout_space_rect_to_screen(ctx,nk_rect(8,414,area-16,26));
                lens_draw_text(canvas,hint,"方向键选择 · OK 确认 · MENU 返回",font,soft,0);
            }
        }
        nk_layout_space_end(ctx);
    }
    nk_end(ctx);
    ctx->style.button=saved;
    nk_xlib_render(window,nk_rgb(23,24,26));
    nx_cpu_flush(display);
    if(act==400) {
        lens_cs_choose(1);
    } else if(act==401) {
        lens_cs_choose(0);
    } else if(act>=200&&act<300) {
        lens_key_press(act-200);
    } else if(act>=100&&act<200) {
        lens_form_activate(act-100);
    } else if(act==300||act==301) {
        if(act==301) {
            lens_confirm_yes=1;
            lens_do_delete();
        } else lens_modal_close();
    }
}

static void feature_lens_add_manage_rows(void) {
    feature_add("新增镜头","lens-add","",1);
    feature_add("删除当前镜头","lens-delete",feature_lens_selected<0?"未选择":"",feature_lens_selected>=0);
    feature_add("采集镜头状态","lens-cs-probe","",1);
    feature_add("偏绿修复","cs-fix",lens_cs_state_text(),1);
    feature_add("刷新列表","lens-refresh","",1);
}
#endif
