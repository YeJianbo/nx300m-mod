static void feature_draw_text(struct nk_command_buffer *canvas,struct nk_rect box,
                              const char *text,const struct nk_user_font *font,
                              struct nk_color color,int right) {
    if(box.w<=0||!*text)return;
    char label[128];
    int len=(int)strlen(text);
    if(len>=124){
        len=123;
        while(((unsigned char)text[len]&0xc0)==0x80)len--;
    }
    memcpy(label,text,(size_t)len);label[len]=0;
    lut_label_fit(label,sizeof label,(int)box.w,font);
    len=(int)strlen(label);
    if(!len)return;
    if(right)box.x+=box.w-lut_text_width(font,label,len);
    nk_draw_text(canvas,box,label,len,font,nk_rgba(0,0,0,0),color);
}

static void feature_key_hint(struct nk_command_buffer *canvas,float x,const char *key,
                             float key_width,const char *action,const struct nk_user_font *font) {
    const struct nk_color ink=nk_rgb(225,230,237);
    struct nk_rect cap=nk_layout_space_rect_to_screen(ctx,nk_rect(x,433,key_width,26));
    nk_stroke_rect(canvas,cap,3,1,nk_rgb(112,124,140));
    float text_width=lut_text_width(font,key,(int)strlen(key));
    struct nk_rect key_text=nk_rect(cap.x+(cap.w-text_width)/2,cap.y+2,text_width+1,font->height);
    feature_draw_text(canvas,key_text,key,font,ink,0);
    struct nk_rect action_text=nk_rect(cap.x+cap.w+10,cap.y+2,
        lut_text_width(font,action,(int)strlen(action))+6.0f,font->height);
    feature_draw_text(canvas,action_text,action,font,ink,0);
}

static void draw_feature_page(void) {
    if(feature_lens_modal_active()){feature_lens_draw_modal();return;}
    static const char *titles[]={"","","","镜头管理","曝光增强","系统设置",
        "选择镜头","手机连接","模块状态","镜头信息","拍摄优化","机身状态","SRW 换色","取景辅助","间隔拍摄","柔光与颗粒","另存 JPEG"};
    const struct nk_user_font *font=ctx->style.font;
    const struct nk_user_font *small=panel_hint_font();
    const struct nk_color soft=nk_rgb(164,179,196);
    struct nk_style_button saved=ctx->style.button;
    ctx->style.button.rounding=3;
    ctx->style.button.border=0;
    ctx->style.button.text_alignment=NK_TEXT_CENTERED;
    int activate=-2;
    const int wireless=mfw_preview==7;
    const int status_page=mfw_preview==8;
    if(nk_begin(ctx,"NXWA",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)){
        const float area=(float)width-32;
        nk_layout_space_begin(ctx,NK_STATIC,(float)height-18,56);
        lut_place(4,0,area,46);
        nk_label(ctx,titles[mfw_preview],NK_TEXT_LEFT);
        if(!status_page)
            nk_fill_rect(nk_window_get_canvas(ctx),
                nk_layout_space_rect_to_screen(ctx,nk_rect(4,51,area,1)),0,nk_rgba(255,255,255,22));
        if(!feature_popup_open&&*status){
            struct nk_rect notice=nk_layout_space_rect_to_screen(ctx,nk_rect(238,12,area-245,small->height));
            feature_draw_text(nk_window_get_canvas(ctx),notice,status,small,soft,1);
        }
        if(status_page){
            nk_style_set_font(ctx,small);
            lut_place(4,64,area,294);
            nk_label_wrap(ctx,*mfw_status?mfw_status:child?"正在读取…":"尚未读取");
            lut_place(4,370,180,48);
            if(lut_button("刷新状态",mfw_selected==0))activate=0;
            nk_style_set_font(ctx,font);
        }else{
            const int visible=wireless?6:7;
            int first=NK_CLAMP(0,mfw_selected-visible/2,NK_MAX(0,item_count-visible));
            float row_width=wireless?416.0f:area;
            struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
            ctx->style.button.normal=nk_style_item_color(nk_rgb(28,32,38));
            ctx->style.button.hover=nk_style_item_color(nk_rgb(43,50,60));
            for(int row=0;row<visible&&first+row<item_count;row++){
                int index=first+row;
                int disabled=feature_disabled[index];
                int focused=index==mfw_selected;
                lut_place(4,60+row*(wireless?61:51),row_width,wireless?52:47);
                struct nk_rect bounds=nk_widget_bounds(ctx);
                struct nk_color label_color=disabled?nk_rgb(145,155,168):nk_rgb(241,245,250);
                struct nk_color value_color=disabled?nk_rgb(124,136,152):nk_rgb(168,204,240);
                float disabled_factor=ctx->style.button.disabled_factor;
                if(feature_popup_open&&!disabled)ctx->style.button.disabled_factor=1.0f;
                if(disabled||feature_popup_open)nk_widget_disable_begin(ctx);
                int clicked=lut_button("",focused);
                if(disabled||feature_popup_open)nk_widget_disable_end(ctx);
                ctx->style.button.disabled_factor=disabled_factor;
                if(clicked&&!disabled&&!feature_popup_open)activate=index;
                if(focused)nk_fill_rect(canvas,nk_rect(bounds.x,bounds.y+6,3,bounds.h-12),1,nk_rgb(56,182,255));
                nk_fill_rect(canvas,nk_rect(bounds.x+10,bounds.y+bounds.h-1,bounds.w-20,1),0,nk_rgba(255,255,255,10));

                int has_value=feature_values[index][0]!=0;
                int affordance=!disabled&&(mfw_preview==3||mfw_preview==4||mfw_preview==5||mfw_preview==10||mfw_preview==13||mfw_preview==14||mfw_preview==15||mfw_preview==16||wireless);
                float right=bounds.x+bounds.w-12;
                struct nk_rect title=nk_rect(bounds.x+12,
                    bounds.y+(bounds.h-font->height)/2,bounds.w-24-(affordance?22:0),font->height);
                if(has_value)title.w=(bounds.w-42)*(wireless?0.59f:0.56f);
                feature_draw_text(canvas,title,items[index].label,font,label_color,0);
                if(has_value){
                    float x=title.x+title.w+12;
                    float value_right=right-(affordance?22:0);
                    struct nk_rect value=nk_rect(x,bounds.y+(bounds.h-small->height)/2,
                        value_right-x,small->height);
                    feature_draw_text(canvas,value,feature_values[index],small,value_color,1);
                }
                if(affordance){
                    struct nk_rect arrow=nk_rect(right-14,title.y,16,font->height);
                    nk_draw_text(canvas,arrow,"›",3,font,nk_rgba(0,0,0,0),nk_rgb(141,193,244));
                }
            }
            if(item_count>visible){
                float track_h=wireless?357:353,top=60;
                struct nk_rect track=nk_layout_space_rect_to_screen(ctx,nk_rect(wireless?428:area+7,top,3,track_h));
                nk_fill_rect(canvas,track,1,nk_rgb(52,61,72));
                track.y+=track_h*first/item_count;
                track.h=track_h*visible/item_count;
                nk_fill_rect(canvas,track,1,nk_rgb(131,160,194));
            }
            if(wireless)feature_draw_wireless_card();
        }
        if(feature_popup_open)feature_draw_popup();
        struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
        struct nk_rect footer=nk_layout_space_rect_to_screen(ctx,nk_rect(4,422,area,42));
        nk_fill_rect(canvas,footer,3,nk_rgb(38,44,54));
        ctx->style.button.normal=nk_style_item_color(nk_rgb(38,44,54));
        ctx->style.button.hover=nk_style_item_color(nk_rgb(53,65,81));
        lut_place(4,422,154,42);
        int back_pressed=nk_button_label(ctx,"");
        lut_place(area-140,422,144,42);
        int ok_pressed=nk_button_label(ctx,"");
        feature_key_hint(canvas,16,"MENU",64,"返回",small);
        if(!status_page){
            struct nk_rect nav=nk_layout_space_rect_to_screen(ctx,nk_rect(area/2-90,435,180,small->height));
            feature_draw_text(canvas,nav,"▲ ▼ 选择项目",small,nk_rgb(142,156,172),0);
        }
        feature_key_hint(canvas,area-107,"OK",42,"确认",small);
        if(back_pressed){
            if(feature_popup_open)feature_popup_close();
            else activate=-1;
        }else if(ok_pressed){
            if(feature_popup_open)feature_popup_confirm();
            else if(item_count>0)activate=mfw_selected;
        }
        nk_layout_space_end(ctx);
    }
    nk_end(ctx);
    ctx->style.button=saved;
    nk_xlib_render(window,nk_rgb(23,24,26));nx_cpu_flush(display);
    if(activate>=-1){
        if(activate>=0)mfw_selected=activate;
        activate_mfw_item(activate);
    }
}
