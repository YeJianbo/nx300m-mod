/* Fullscreen carousel LUT pages: live viewfinder instrument and group/style
 * catalogue. Layout 2 selects this presentation; selection, draft, preview
 * and commit transactions stay the same as the classic and floating panels. */
#define LUT_FULL_GROUPS_VISIBLE 7
#define LUT_FULL_ROWS_VISIBLE 6
#define LUT_FULL_LEFT_X 24.0f
#define LUT_FULL_LEFT_W 208.0f
#define LUT_FULL_RIGHT_X 256.0f
#define LUT_FULL_RIGHT_GUTTER 27.0f
#define LUT_FULL_INSET 12.0f
#define LUT_FULL_FOOTER_Y 424.0f
#define LUT_FULL_GROUP_ROW_H 52.0f
#define LUT_FULL_ROW_H 53.0f
static const struct nk_color lut_full_text_color={242,237,226,255};
static const struct nk_color lut_full_row_text={232,238,238,255};
static const struct nk_color lut_full_row_sub={168,180,184,255};
static const struct nk_color lut_full_dim={176,186,188,255};
static const struct nk_color lut_full_accent={142,207,224,255};
static const struct nk_color lut_full_focus_bg={56,182,255,255};
static const struct nk_color lut_full_focus_text={7,21,29,255};
static const struct nk_color lut_full_focus_sub={12,50,68,255};
static const struct nk_color lut_full_sel_bg={24,82,104,255};
static const struct nk_color lut_full_sel_sub={172,226,242,255};
static const struct nk_color lut_full_key_edge={148,160,168,190};
static const struct nk_color lut_full_line={255,255,255,28};
static const struct nk_color lut_full_bg={12,15,18,246};
static const struct nk_color lut_full_card={15,19,22,150};
static const struct nk_color lut_full_shadow={0,0,0,150};
static const struct nk_user_font *lut_full_small_font(void) {
    static XFont *font;
    if(!font&&panel_font_source)font=nx_cpu_font_sized(panel_font_source,17);
    return font?&font->handle:panel_hint_font();
}
static int lut_full_row_cursor,lut_full_column;

static int lut_full_group_array(int *groups) {
    int ng=0;
    for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)if(lut_category_available(g))groups[ng++]=g;
    return ng;
}
static int lut_full_selected_row(void) {
    lut_ensure_filtered();
    for(int i=0;i<lut_filtered_count;i++)if(lut_filtered[i]==selected)return i;
    return 0;
}
static void lut_full_clamp_scroll(int *scroll,int cursor,int count,int visible) {
    if(cursor<*scroll)*scroll=cursor;
    if(cursor>=*scroll+visible)*scroll=cursor-visible+1;
    if(*scroll>count-visible)*scroll=count>visible?count-visible:0;
    if(*scroll<0)*scroll=0;
}
static void lut_full_sync_catalog(void) {
    int groups[NX_LUT_CATEGORY_COUNT],ng=lut_full_group_array(groups);
    lut_full_group_cursor=0;
    for(int i=0;i<ng;i++)if(groups[i]==lut_category){lut_full_group_cursor=i;break;}
    lut_full_clamp_scroll(&lut_full_group_scroll,lut_full_group_cursor,ng,LUT_FULL_GROUPS_VISIBLE);
    int row=selected>0?lut_full_selected_row():-1;
    lut_full_row_cursor=row;
    if(row>=0)lut_full_clamp_scroll(&lut_full_list_scroll,row,lut_filtered_count,LUT_FULL_ROWS_VISIBLE);
    else lut_full_list_scroll=0;
}
static void lut_full_set_group(int group) {
    if(group==lut_category||!lut_category_available(group))return;
    if(!lut_draft_stash())return;
    lut_category=group;lut_filtered_category=-1;lut_category_focus=0;lut_toolbar_focus=-1;
    lut_edit=0;lut_tab_start=-1;lut_nav_dirty=1;
    lut_full_row_cursor=0;lut_full_list_scroll=0;lut_list_cursor=0;
    dirty=1;
}
static void lut_full_open_catalog(void) {
    lut_full_catalog=1;lut_full_param_focus=0;lut_full_column=1;
    if(selected&&!lut_in_group(selected)){
        int group=lut_brand[selected];
        if(lut_category_available(group))lut_category=group;
    }
    lut_full_sync_catalog();dirty=1;
}
static void lut_full_back_instrument(void) {
    lut_full_catalog=0;lut_full_param_focus=0;lut_edit=0;dirty=1;
}
static void lut_full_browse_changed(void) {
    lut_hud_schedule_preview();dirty=1;
}
static void lut_full_pick(int index) {
    if(queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7))return;
    choose(index);lut_full_browse_changed();lut_full_back_instrument();
}
static void lut_full_param_skip(int direction) {
    int start=lut_field;
    int fields=8+TEX_FIELDS;
    if(start<0||start>=fields)start=direction>0?fields-1:0;
    for(int i=1;i<=fields;i++){
        int field=(start+direction*i+fields)%fields;
        if(lut_field_supported(field)){lut_field=field;return;}
    }
}
static void lut_full_enter_params(void) {
    if(selected<=0)return;
    if(lut_field<0||lut_field>=8+TEX_FIELDS||!lut_field_supported(lut_field))lut_field=7;
    if(!lut_field_supported(lut_field))lut_full_param_skip(1);
    lut_full_param_focus=1;lut_edit=1;dirty=1;
}
static void lut_full_param_adjust(int delta) {
    if(!lut_field_supported(lut_field))return;
    lut_adjust(delta);lut_full_browse_changed();
}
static void lut_full_step_lut(int direction) {
    if(queue.commit_requested||queue.close_requested)return;
    if(child&&busy_kind!=6&&busy_kind!=7)return;
    int next=selected;
    for(int i=0;i<count;i++){
        next=(next+direction+count)%count;
        if(lut_in_group(next)){choose(next);break;}
    }
    lut_full_browse_changed();
}
static void lut_full_leave(int target) {
    if(!child){lut_request_leave(target);return;}
    if(busy_kind!=6&&busy_kind!=7){lut_request_leave(target);return;}
    if(lut_has_changes()){
        lut_leave_dialog=1;lut_leave_target=target;lut_leave_option=2;dirty=1;return;
    }
    lut_save_navigation();
    if(target==2){lut_hud_request_menu_restore();mfw_return_requested=dirty=1;}
    else queue.close_requested=1;
}
static void lut_full_menu_action(void) {
    if(lut_full_param_focus){lut_full_param_focus=0;lut_edit=0;dirty=1;return;}
    lut_full_leave(mfw_menu_root?2:1);
}
static void lut_full_off(void) {
    if(queue.commit_requested||queue.close_requested)return;
    choose(0);lut_hud_schedule_preview();confirm_lut(1);
}
static void lut_full_key(KeySym key) {
    int up=key==XK_Up||key==XK_KP_Up,down=key==XK_Down||key==XK_KP_Down;
    int plain_left=key==XK_Left||key==XK_KP_Left,plain_right=key==XK_Right||key==XK_KP_Right;
    int wheel_up=key==XF86XK_ScrollUp,wheel_down=key==XF86XK_ScrollDown;
    int ok=key==XK_Return||key==XK_KP_Enter||key==XK_KP_Delete;
    int fn=key==XF86XK_HomePage,menu=key==XK_Menu||key==XK_Escape;
    if(lut_full_catalog){
        if(fn||menu){lut_full_back_instrument();return;}
        int groups[NX_LUT_CATEGORY_COUNT],ng=lut_full_group_array(groups);
        if(lut_full_column==0){
            if(ng&&(up||down||wheel_up||wheel_down)){
                lut_full_group_cursor=(lut_full_group_cursor+((up||wheel_up)?ng-1:1))%ng;
                lut_full_clamp_scroll(&lut_full_group_scroll,lut_full_group_cursor,ng,LUT_FULL_GROUPS_VISIBLE);
                dirty=1;
            }else if(plain_right){
                if(ng){
                    lut_full_set_group(groups[lut_full_group_cursor]);
                    int row=lut_full_selected_row();
                    lut_full_row_cursor=row;
                    lut_full_list_scroll=0;
                    lut_full_clamp_scroll(&lut_full_list_scroll,row,lut_filtered_count,LUT_FULL_ROWS_VISIBLE);
                }
                lut_full_column=1;dirty=1;
            }
            if(ok&&ng){
                lut_full_set_group(groups[lut_full_group_cursor]);
                int row=lut_full_selected_row();
                lut_full_row_cursor=row;
                lut_full_clamp_scroll(&lut_full_list_scroll,row,lut_filtered_count,LUT_FULL_ROWS_VISIBLE);
                lut_full_column=1;dirty=1;
            }
            return;
        }
        if(up||down||wheel_up||wheel_down){
            int total=lut_filtered_count,choices=total+1;
            int pos=lut_full_row_cursor+1;
            if(pos<0)pos=0;
            if(pos>=choices)pos=choices-1;
            pos=(pos+((up||wheel_up)?choices-1:1))%choices;
            lut_full_row_cursor=pos-1;
            if(lut_full_row_cursor>=0)
                lut_full_clamp_scroll(&lut_full_list_scroll,lut_full_row_cursor,total,LUT_FULL_ROWS_VISIBLE);
            else lut_full_list_scroll=0;
            lut_full_column=1;dirty=1;
            return;
        }
        if(plain_left){lut_full_column=0;dirty=1;return;}
        if(ok){
            if(lut_full_row_cursor<0)lut_full_pick(0);
            else if(lut_filtered_count)lut_full_pick(lut_filtered[lut_full_row_cursor]);
        }
        return;
    }
    /* Instrument: the wheel changes LUT by default. Up/down enters parameter
     * focus; left/right selects a field and the wheel edits it. OK always
     * saves the displayed look. */
    if(fn){lut_full_open_catalog();return;}
    if(menu){lut_full_menu_action();return;}
    if(ok){confirm_lut(1);return;}
    if(lut_full_param_focus){
        if(plain_left)lut_full_param_skip(-1);
        if(plain_right)lut_full_param_skip(1);
        if(up||wheel_up)lut_full_param_adjust(1);
        if(down||wheel_down)lut_full_param_adjust(-1);
        dirty=1;return;
    }
    if(up||down){lut_full_enter_params();return;}
    if(wheel_up||plain_right){lut_full_step_lut(1);return;}
    if(wheel_down||plain_left){lut_full_step_lut(-1);return;}
}
static void lut_full_text(struct nk_command_buffer *canvas,float x,float y,float w,float h,
    const char *label,const struct nk_user_font *font,struct nk_color color) {
    if(!*label)return;
    nk_draw_text(canvas,nk_rect(x,y+(h-font->height)*.5f,w,font->height),label,(int)strlen(label),
        font,nk_rgba(0,0,0,0),color);
}
static void lut_full_text_right(struct nk_command_buffer *canvas,float x,float y,float w,float h,
    const char *label,const struct nk_user_font *font,struct nk_color color) {
    if(!*label)return;
    int len=(int)strlen(label);
    float extent=lut_text_width(font,label,len);
    if(extent>w)x+=(w-extent);
    else x+=w-extent;
    nk_draw_text(canvas,nk_rect(x,y+(h-font->height)*.5f,extent,font->height),label,len,
        font,nk_rgba(0,0,0,0),color);
}
static void lut_full_text_shadow(struct nk_command_buffer *canvas,float x,float y,float w,float h,
    const char *label,const struct nk_user_font *font,struct nk_color color) {
    lut_full_text(canvas,x+1,y+1,w,h,label,font,lut_full_shadow);
    lut_full_text(canvas,x,y,w,h,label,font,color);
}
static void lut_full_text_center(struct nk_command_buffer *canvas,float x,float y,float w,float h,
    const char *label,const struct nk_user_font *font,struct nk_color color) {
    lut_hud_center_ink(canvas,nk_rect(x,y,w,h),label,font,color);
}
/* NXMOD settings keycap: one thin box around the physical key, the action on
 * the same baseline after it. Returns the full clickable width. */
static float lut_full_key_action(struct nk_command_buffer *canvas,float x,float y,
    const char *key,const char *action,const struct nk_user_font *font,
    struct nk_color ink,struct nk_color action_ink) {
    float key_w=lut_text_width(font,key,(int)strlen(key));
    float cap_w=key_w+16.0f;
    float action_w=*action?lut_text_width(font,action,(int)strlen(action)):0.0f;
    struct nk_rect cap=nk_rect(x,y,cap_w,24.0f);
    nk_stroke_rect(canvas,cap,3,1,lut_full_key_edge);
    /* Key and action share one draw top, so their baselines match exactly. */
    lut_full_text(canvas,cap.x+(cap.w-key_w)*.5f,y,key_w+1.0f,cap.h,key,font,ink);
    if(action_w>0)lut_full_text(canvas,cap.x+cap.w+8.0f,y,action_w+1.0f,cap.h,action,font,action_ink);
    return cap.w+(action_w>0?8.0f+action_w:0.0f);
}
static void lut_full_footer_rule(struct nk_command_buffer *canvas) {
    nk_fill_rect(canvas,nk_rect(0,LUT_FULL_FOOTER_Y,(float)width,1),0,nk_rgba(255,255,255,40));
}
static void lut_full_scrollbar(struct nk_command_buffer *canvas,float x,float y,float h,
    int total,int visible,int scroll) {
    if(total<=visible)return;
    float thumb=h*(float)visible/(float)total;
    if(thumb<18)thumb=18;
    float span=h-thumb;
    float pos=span*(float)scroll/(float)(total-visible);
    nk_fill_rect(canvas,nk_rect(x,y,2,h),1,nk_rgba(255,255,255,18));
    nk_fill_rect(canvas,nk_rect(x,y+pos,2,thumb),1,nk_rgba(142,207,224,120));
}
static int lut_full_hit(float x,float y,float w,float h) {
    struct nk_style_button saved=ctx->style.button;
    ctx->style.button.normal=ctx->style.button.hover=ctx->style.button.active=
        nk_style_item_color(nk_rgba(0,0,0,0));
    ctx->style.button.border=0;
    lut_place(x,y,w,h);
    int hit=nk_button_label(ctx,"");
    ctx->style.button=saved;
    return hit;
}
static const char *lut_full_param_name(int field) {
    static const char *names[]={"亮度","对比","饱和","色温","色调","阴影","高光","强度"};
    return field>=8?tex_labels[field-8]:names[field];
}
static void lut_full_draw_param(struct nk_command_buffer *canvas,float x,float y,float w,float h,
    int field,const struct nk_user_font *main_font,const struct nk_user_font *small) {
    char value[24];
    struct nk_rect box=nk_rect(x,y,w,h);
    int supported=lut_field_supported(field),focused=lut_full_param_focus&&lut_field==field;
    nk_fill_rect(canvas,box,5,focused?nk_rgba(22,60,76,232):lut_full_card);
    nk_stroke_rect(canvas,box,5,focused?2:1,focused?lut_full_accent:nk_rgba(255,255,255,34));
    if(!selected)snprintf(value,sizeof value,"—");
    else lut_hud_field_value_shooting(NULL,field,value,sizeof value);
    lut_full_text_center(canvas,x,y+6,w,16,lut_full_param_name(field),small,
        supported?(focused?lut_full_accent:lut_full_dim):nk_rgb(104,110,112));
    lut_label_fit(value,sizeof value,(int)w-6,main_font);
    lut_full_text_center(canvas,x,y+23,w,h-25,value,main_font,
        supported?(focused?lut_full_accent:lut_full_text_color):nk_rgb(104,110,112));
    if(supported&&lut_full_hit(x,y,w,h)){lut_full_param_focus=1;lut_field=field;lut_edit=1;dirty=1;}
}
static void lut_full_draw_instrument(struct nk_command_buffer *canvas,
    const struct nk_user_font *main_font,const struct nk_user_font *hint) {
    char name[192],line[96],status[96],position[48];
    const struct nk_color transparent={9,12,15,0},mid={9,12,15,155},bottom={9,12,15,230};
    const struct nk_user_font *small=lut_full_small_font();
    int group=0,pos=0,total=0;
    /* The index is measured inside the selected look's own group. The
     * catalogue can be left on another group, so neither lut_category nor
     * lut_filtered_count may be used here. */
    if(selected>0){
        group=lut_brand[selected];
        if(lut_item_in_category(selected,group))
            for(int i=1;i<count;i++)if(lut_item_in_category(i,group)){
                total++;
                if(i==selected)pos=total;
            }
        if(!pos)total=0;
    }
    /* Keep the top of the frame untouched: the overlay only develops under
     * the name/parameters, so the viewfinder remains the primary surface. */
    nk_fill_rect_multi_color(canvas,nk_rect(0,292,(float)width,58),transparent,transparent,mid,mid);
    nk_fill_rect_multi_color(canvas,nk_rect(0,350,(float)width,(float)height-350),mid,mid,bottom,bottom);
    lut_full_footer_rule(canvas);
    snprintf(name,sizeof name,"%s",selected?recipes[selected].label:"原厂直出");
    lut_label_fit(name,sizeof name,(int)((float)width-320.0f),main_font);
    lut_full_text_shadow(canvas,24,296,(float)width-320,34,name,main_font,lut_full_text_color);
    float plate_x=(float)width-278.0f;
    int tex_on=0,texture=0;
    if(selected>0){
        snprintf(status,sizeof status,"%s",!live?"预览不可用":nx_preview_label(lut_preview_shown));
        lut_full_text_shadow(canvas,24,329,360,20,status,small,lut_full_dim);
        nk_fill_rect(canvas,nk_rect(plate_x,296,254,30),4,nk_rgba(7,11,14,176));
        snprintf(line,sizeof line,"%s",lut_category_label(group));
        lut_label_fit(line,sizeof line,120,small);
        lut_full_text(canvas,plate_x+10,296,120,30,line,small,lut_full_text_color);
        if(pos>0){
            snprintf(position,sizeof position,"%d / %d",pos,total);
            lut_full_text_right(canvas,plate_x+132,296,112,30,position,small,lut_full_accent);
        }
        float left=24.0f,right=(float)width-24.0f,gap=8.0f;
        tex_on=nx_tex_enabled(nx_ui_data_root());
        texture=tex_on&&lut_field>=8;
        if(!tex_on&&lut_field>=8)lut_field=0;
        int chips=texture?TEX_FIELDS:8;
        float chip_w=(right-left-(chips-1)*gap)/chips;
        for(int i=0;i<chips;i++)
            lut_full_draw_param(canvas,left+i*(chip_w+gap),356.0f,chip_w,58.0f,i+(texture?8:0),main_font,small);
    }
    float action_y=(float)height-42.0f;
    float fx=LUT_FULL_LEFT_X;
    float fn_w=lut_full_key_action(canvas,fx,action_y,"Fn","列表",small,
        lut_full_text_color,lut_full_dim);
    if(lut_full_hit(fx,action_y-4,fn_w+8.0f,32))lut_full_open_catalog();
    fx+=fn_w+30.0f;
    float off_w=lut_text_width(small,"关 LUT",(int)strlen("关 LUT"));
    if(selected>0){
        lut_full_text(canvas,fx,action_y,off_w+2,24,"关 LUT",small,lut_full_dim);
        if(lut_full_hit(fx-14,action_y-4,off_w+28,32))lut_full_off();
    }
    if(selected>0&&tex_on){
        float tx=fx+off_w+32.0f;
        lut_full_text(canvas,tx,action_y,96,24,texture?"色彩调节":"质感调节",small,lut_full_accent);
        if(lut_full_hit(tx-8,action_y-4,110,32)){
            lut_field=texture?0:8;
            lut_full_enter_params();
        }
    }
    float ok_w=lut_text_width(small,"OK",2)+16.0f+8.0f+lut_text_width(small,"保存",(int)strlen("保存"));
    float menu_w=lut_text_width(small,"MENU",4)+16.0f+8.0f+lut_text_width(small,"返回",(int)strlen("返回"));
    float ok_x=(float)width-24.0f-ok_w;
    float menu_x=ok_x-26.0f-menu_w;
    lut_full_key_action(canvas,menu_x,action_y,"MENU","返回",small,lut_full_text_color,lut_full_dim);
    if(lut_full_hit(menu_x-10,action_y-4,menu_w+20,32))lut_full_menu_action();
    lut_full_key_action(canvas,ok_x,action_y,"OK","保存",small,lut_full_text_color,lut_full_accent);
    if(lut_full_hit(ok_x-8,action_y-4,ok_w+8,32))confirm_lut(1);
    (void)hint;
}
static void lut_full_look_meta(char *out,size_t cap,int look) {
    int strength=100,has_values=0;
    const struct nx_lut_tune *tune=NULL;
    /* The selected look's live values are the loaded card values plus any
     * draft, so a saved LUT reports its real strength/tune here. Other rows
     * have only their per-look draft available without touching the card. */
    if(look==selected){
        strength=lut_strength;tune=&lut_tune;has_values=1;
    }else{
        int slot=lut_draft_slot(recipes[look].key);
        if(slot>=0){
            strength=lut_look_drafts[slot].strength;
            tune=&lut_look_drafts[slot].tune;has_values=1;
        }
    }
    snprintf(out,cap,"%s",lut_category_label(lut_brand[look]));
    size_t used=strlen(out);
    if(has_values&&strength!=100&&used<cap)
        used+=snprintf(out+used,cap-used," · 强度 %d%%",strength);
    if(tune)for(int i=0,shown=0;i<7&&shown<2&&used<cap;i++){
        if(!tune->value[i])continue;
        if(look==selected&&!lut_field_supported(i))continue;
        used+=snprintf(out+used,cap-used," · %s %+d",lut_full_param_name(i),tune->value[i]);
        shown++;
    }
}
static void lut_full_draw_catalog(struct nk_command_buffer *canvas,
    const struct nk_user_font *main_font,const struct nk_user_font *hint) {
    char line[256],meta[160],position[48];
    const struct nk_user_font *small=lut_full_small_font();
    const float right_w=(float)width-LUT_FULL_RIGHT_GUTTER-LUT_FULL_RIGHT_X;
    const float right_edge=LUT_FULL_RIGHT_X+right_w;
    int groups[NX_LUT_CATEGORY_COUNT],ng=lut_full_group_array(groups);
    lut_ensure_filtered();
    int total=lut_filtered_count,row=lut_full_row_cursor;
    if(total==0)row=-1;
    else if(row>=total)row=total-1;
    if(row<-1)row=-1;
    lut_full_row_cursor=row;
    if(row>=0)lut_full_clamp_scroll(&lut_full_list_scroll,row,total,LUT_FULL_ROWS_VISIBLE);
    nk_fill_rect(canvas,nk_rect(0,0,(float)width,(float)height),0,lut_full_bg);
    nk_fill_rect(canvas,nk_rect(0,LUT_FULL_FOOTER_Y+1,(float)width,(float)height-LUT_FULL_FOOTER_Y-1),0,nk_rgba(8,10,12,150));
    nk_fill_rect(canvas,nk_rect(LUT_FULL_LEFT_X,44.0f,(float)width-2*LUT_FULL_LEFT_X,1),0,lut_full_line);
    nk_fill_rect(canvas,nk_rect(240,8,1,LUT_FULL_FOOTER_Y-8),0,lut_full_line);
    lut_full_footer_rule(canvas);
    lut_full_text(canvas,LUT_FULL_LEFT_X+LUT_FULL_INSET,12,180,24,"分组",hint,
        lut_full_column==0?lut_full_text_color:lut_full_dim);
    if(lut_full_column==0)nk_fill_rect(canvas,nk_rect(16,18,3,18),1,lut_full_accent);
    snprintf(line,sizeof line,"%s",lut_category_label(lut_category));
    lut_label_fit(line,sizeof line,(int)right_w-140,main_font);
    lut_full_text(canvas,LUT_FULL_RIGHT_X+LUT_FULL_INSET,8,right_w-140,32,line,main_font,lut_full_text_color);
    snprintf(position,sizeof position,"%d 项",total);
    lut_full_text_right(canvas,right_edge-108,12,96,24,position,hint,lut_full_dim);
    for(int slot=0;slot<LUT_FULL_GROUPS_VISIBLE&&lut_full_group_scroll+slot<ng;slot++){
        int index=lut_full_group_scroll+slot,group=groups[index];
        float y=52.0f+slot*LUT_FULL_GROUP_ROW_H;
        int group_selected=lut_category==group;
        int group_focused=lut_full_column==0&&lut_full_group_cursor==index;
        struct nk_rect box=nk_rect(LUT_FULL_LEFT_X,y,LUT_FULL_LEFT_W,44);
        if(group_focused)nk_fill_rect(canvas,box,4,nk_rgba(20,54,68,220));
        else if(group_selected)nk_fill_rect(canvas,box,4,nk_rgba(14,38,48,200));
        if(group_focused){
            nk_stroke_rect(canvas,box,4,1,lut_full_accent);
            nk_fill_rect(canvas,nk_rect(16,y+9,3,26),1,lut_full_accent);
        }else if(group_selected)nk_stroke_rect(canvas,box,4,1,nk_rgba(142,207,224,120));
        snprintf(line,sizeof line,"%s",lut_category_label(group));
        lut_label_fit(line,sizeof line,(int)LUT_FULL_LEFT_W-88,hint);
        lut_full_text(canvas,LUT_FULL_LEFT_X+LUT_FULL_INSET,y,(int)LUT_FULL_LEFT_W-88,44,line,hint,
            group_focused||group_selected?lut_full_text_color:lut_full_row_text);
        int styles=lut_category_count[group]-(group==0?1:0);
        snprintf(line,sizeof line,"%d",styles);
        lut_full_text_right(canvas,LUT_FULL_LEFT_X+LUT_FULL_LEFT_W-LUT_FULL_INSET-56,y,56,44,line,hint,
            group_selected?lut_full_accent:lut_full_row_sub);
        if(lut_full_hit(LUT_FULL_LEFT_X,y,LUT_FULL_LEFT_W,44)){
            lut_full_group_cursor=index;lut_full_set_group(group);
            lut_full_column=1;lut_full_sync_catalog();dirty=1;
        }
    }
    lut_full_scrollbar(canvas,234,52,(float)(LUT_FULL_GROUPS_VISIBLE*LUT_FULL_GROUP_ROW_H),ng,
        LUT_FULL_GROUPS_VISIBLE,lut_full_group_scroll);
    int stock_selected=selected==0,stock_focused=lut_full_column==1&&row<0;
    struct nk_rect stock=nk_rect(LUT_FULL_RIGHT_X,52,right_w,40);
    if(stock_focused)nk_fill_rect(canvas,stock,4,lut_full_focus_bg);
    else if(stock_selected)nk_fill_rect(canvas,stock,4,lut_full_sel_bg);
    if(stock_focused)nk_fill_rect(canvas,nk_rect(LUT_FULL_RIGHT_X+1,58,3,28),1,lut_full_focus_text);
    lut_full_text(canvas,LUT_FULL_RIGHT_X+LUT_FULL_INSET,52,right_w-140,40,"原厂直出",hint,
        stock_focused?lut_full_focus_text:stock_selected?lut_full_text_color:lut_full_row_text);
    lut_full_text_right(canvas,right_edge-LUT_FULL_INSET-104,52,104,40,"关闭 LUT",small,
        stock_focused?lut_full_focus_sub:lut_full_row_sub);
    nk_fill_rect(canvas,nk_rect(LUT_FULL_RIGHT_X,94,right_w,1),0,lut_full_line);
    if(lut_full_hit(LUT_FULL_RIGHT_X,52,right_w,40)){
        lut_full_row_cursor=-1;lut_full_column=1;lut_full_pick(0);return;
    }
    lut_full_scrollbar(canvas,(float)width-16.0f,98,(float)(LUT_FULL_ROWS_VISIBLE*LUT_FULL_ROW_H),total,
        LUT_FULL_ROWS_VISIBLE,lut_full_list_scroll);
    for(int slot=0;slot<LUT_FULL_ROWS_VISIBLE&&lut_full_list_scroll+slot<total;slot++){
        int index=lut_full_list_scroll+slot,look=lut_filtered[index];
        float y=98.0f+slot*LUT_FULL_ROW_H;
        int focused=lut_full_column==1&&index==row;
        int current=selected==look;
        struct nk_rect box=nk_rect(LUT_FULL_RIGHT_X,y,right_w,50);
        if(focused)nk_fill_rect(canvas,box,4,lut_full_focus_bg);
        else if(current)nk_fill_rect(canvas,box,4,lut_full_sel_bg);
        if(focused)nk_fill_rect(canvas,nk_rect(LUT_FULL_RIGHT_X+1,y+8,3,34),1,lut_full_focus_text);
        int name_budget=(int)right_w-2*(int)LUT_FULL_INSET-(lut_favorite[look]?28:0);
        snprintf(line,sizeof line,"%s",lut_hud_carousel_name(look));
        lut_label_fit(line,sizeof line,name_budget,hint);
        lut_full_text(canvas,LUT_FULL_RIGHT_X+LUT_FULL_INSET,y+1,name_budget,28,line,hint,
            focused?lut_full_focus_text:current?lut_full_text_color:lut_full_row_text);
        lut_full_look_meta(meta,sizeof meta,look);
        int meta_budget=(int)right_w-2*(int)LUT_FULL_INSET-(lut_origin_selected==look?112:0);
        lut_label_fit(meta,sizeof meta,meta_budget,small);
        lut_full_text(canvas,LUT_FULL_RIGHT_X+LUT_FULL_INSET,y+30,meta_budget,21,meta,small,
            focused?lut_full_focus_sub:current?lut_full_sel_sub:lut_full_row_sub);
        if(lut_origin_selected==look)lut_full_text_right(canvas,right_edge-LUT_FULL_INSET-108,y+30,84,21,"已用",small,
            focused?lut_full_focus_text:lut_full_accent);
        if(lut_favorite[look])lut_full_text_right(canvas,right_edge-LUT_FULL_INSET-18,y+3,18,26,"★",hint,
            focused?lut_full_focus_text:lut_full_accent);
        if(lut_full_hit(LUT_FULL_RIGHT_X,y,right_w,50)){lut_full_pick(look);return;}
    }
    if(!total){
        const char *empty=lut_category==1?"暂无收藏":"本组暂无风格";
        lut_full_text(canvas,LUT_FULL_RIGHT_X+LUT_FULL_INSET,154,300,24,empty,hint,lut_full_dim);
    }
    float action_y=(float)height-42.0f;
    float star_w=lut_text_width(small,"★ 收藏",(int)strlen("★ 收藏"));
    lut_full_text(canvas,LUT_FULL_LEFT_X+LUT_FULL_INSET,action_y,star_w+2,24,"★ 收藏",small,lut_full_row_sub);
    if(lut_full_hit(LUT_FULL_LEFT_X+LUT_FULL_INSET-6,action_y-4,star_w+12,32))lut_toggle_favorite();
    float ok_w=lut_text_width(small,"OK",2)+16.0f+8.0f+lut_text_width(small,"选择",(int)strlen("选择"));
    float menu_w=lut_text_width(small,"MENU",4)+16.0f+8.0f+lut_text_width(small,"返回",(int)strlen("返回"));
    float ok_x=(float)width-24.0f-ok_w;
    float menu_x=ok_x-26.0f-menu_w;
    lut_full_key_action(canvas,menu_x,action_y,"MENU","返回",small,lut_full_text_color,lut_full_dim);
    if(lut_full_hit(menu_x-10,action_y-4,menu_w+20,32))lut_full_back_instrument();
    lut_full_key_action(canvas,ok_x,action_y,"OK","选择",small,lut_full_text_color,lut_full_accent);
    if(lut_full_hit(ok_x-8,action_y-4,ok_w+8,32)){
        if(lut_full_row_cursor<0)lut_full_pick(0);
        else if(lut_filtered_count)lut_full_pick(lut_filtered[lut_full_row_cursor]);
    }
}
static void draw_lut_full_minimal(void) {
    if(queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7)){
        if(nk_begin(ctx,"LUT-applying",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)){
            nk_layout_row_dynamic(ctx,(float)height*.42f,1);
            nk_label_colored(ctx,"正在处理",NK_TEXT_CENTERED,nk_rgb(226,235,236));
            nk_layout_row_dynamic(ctx,34,1);
            nk_label(ctx,busy_kind==5?nx_preview_label(lut_preview_shown):
                (selected?recipes[selected].label:"关闭 LUT"),NK_TEXT_CENTERED);
        }
        nk_end(ctx);nk_xlib_render(window,nk_rgba(0,0,0,0));nx_cpu_flush(display);return;
    }
    struct nk_style_button saved_button=ctx->style.button;
    struct nk_vec2 saved_padding=ctx->style.window.padding;
    struct nk_vec2 saved_group_padding=ctx->style.window.group_padding;
    const struct nk_user_font *main_font=ctx->style.font;
    const struct nk_user_font *hint=panel_hint_font();
    ctx->style.window.padding=nk_vec2(0,0);ctx->style.window.group_padding=nk_vec2(0,0);
    ctx->style.button.rounding=0;ctx->style.button.border=0;
    ctx->style.button.padding=nk_vec2(4,1);
    ctx->style.button.text_alignment=NK_TEXT_LEFT;
    ctx->style.button.normal=ctx->style.button.hover=ctx->style.button.active=
        nk_style_item_color(nk_rgba(0,0,0,0));
    if(nk_begin(ctx,"NXFULL",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)){
        struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
        if(lut_leave_dialog)nk_widget_disable_begin(ctx);
        nk_layout_space_begin(ctx,NK_STATIC,(float)height,160);
        if(lut_full_catalog)lut_full_draw_catalog(canvas,main_font,hint);
        else lut_full_draw_instrument(canvas,main_font,hint);
        nk_layout_space_end(ctx);
        if(lut_leave_dialog)nk_widget_disable_end(ctx);
    }
    nk_end(ctx);
    if(lut_leave_dialog){
        struct nk_style_item saved_bg=ctx->style.window.fixed_background;
        ctx->style.window.fixed_background=nk_style_item_color(nk_rgba(18,20,23,246));
        if(nk_begin(ctx,"LUT-save-question",nk_rect(110,148,580,196),NK_WINDOW_NO_SCROLLBAR)){
            nk_layout_row_dynamic(ctx,38,1);nk_label(ctx,"保存当前 LUT 调整？",NK_TEXT_LEFT);
            nk_layout_row_dynamic(ctx,38,1);
            nk_label(ctx,lut_submit_failed&&*status?status:"保存会写入全部未存调整并应用当前选择。",NK_TEXT_LEFT);
            nk_layout_row_dynamic(ctx,50,3);
            const char *choices[]={"保存并退出","放弃修改","继续编辑"};
            for(int i=0;i<3;i++)if(lut_button(choices[i],lut_leave_option==i)){lut_leave_pick(i);break;}
        }nk_end(ctx);
        ctx->style.window.fixed_background=saved_bg;
    }
    ctx->style.button=saved_button;
    ctx->style.window.padding=saved_padding;ctx->style.window.group_padding=saved_group_padding;
    nk_xlib_render(window,nk_rgba(0,0,0,0));nx_cpu_flush(display);
}
