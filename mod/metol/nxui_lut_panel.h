/* The classic panel uses the camera feed while S2 is running. */
#include "assets/lut_reference_rgb.h"
#include "nxui_live_frame.h"
#include "lut_table_cache.h"
/* Experimental floating HUD (lut-hud-layout=1). The helpers live below the
 * classic panel widgets, so lut_key needs forward declarations. */
static void lut_hud_toggle_drawer(void);
static void lut_hud_step(int delta);
static const char *lut_hud_carousel_name(int index);
static void lut_hud_group(int delta);
static void lut_hud_group_pick(int group,int direction);
static void lut_hud_value_changed(void);
static void lut_full_key(KeySym key);
static void lut_prefetch_schedule(void);
static void lut_prefetch_cancel(void);
static void lut_prefetch_tick(long long now);
static void lut_prefetch_summary(void);
/* Defined in nxui_srw.h (included after this header): SRW bake drawer's
 * cross-page field walk used by the touch up/down buttons. */
static void srwui_hud_walk_field(int delta);
static uint32_t lut_reference_pixels[NX_REF_W*NX_REF_H];
static int lut_reference_fixed;
static void lut_reference_next(void) {
    if(lut_live_valid&&!lut_reference_fixed){lut_reference_fixed=1;lut_reference_scene=0;}
    else {
        lut_reference_scene=(lut_reference_scene+1)%NX_REF_COUNT;
        lut_reference_fixed=lut_reference_scene!=0;
    }
    lut_reference_dirty=dirty=1;
}
static struct nx_cpu_image lut_reference={NX_REF_W,NX_REF_H,lut_reference_pixels,0};
static uint16_t lut_reference_table[2190];
static uint16_t lut_reference_tuned[2190];
static struct nx_lut_tune lut_reference_cached_tune;
static int lut_reference_tuned_index=-1;
static unsigned lut_reference_position[256],lut_reference_fraction[256];
static unsigned char lut_reference_to8[1024];
struct nx_ref_coord { uint16_t index; unsigned char f0,f1,f2; };
static struct nx_ref_coord lut_reference_coords[NX_REF_W*NX_REF_H];
static int lut_reference_coord_scene=-1;
static int lut_reference_axes_ready;
static int lut_reference_index=-1,lut_reference_valid;
static int lut_reference_mono,lut_nav_dirty;
/* Full-strength LUT colour before the strength mix. Strength dialing and
 * original-image comparison reuse this shared buffer; a zero-strength view
 * defers interpolation until the effect is needed again. */
static unsigned char lut_reference_unmixed[NX_REF_W*NX_REF_H*3];
static int lut_reference_unmixed_dirty=1;
static int lut_filtered[NXUI_MAX_LUT_CHOICES],lut_filtered_count,lut_filtered_category=-1;
static char lut_hud_name1[NXUI_MAX_LUT_CHOICES][128],lut_hud_name2[NXUI_MAX_LUT_CHOICES][128];
static char lut_hud_name_key[NXUI_MAX_LUT_CHOICES][64];
static unsigned char lut_hud_name_valid[NXUI_MAX_LUT_CHOICES];
static void lut_hud_name_cache_reset(void) {
    memset(lut_hud_name_valid,0,sizeof lut_hud_name_valid);
}
/* H5: expected favorite state while a write is published but its directory
 * durability is unconfirmed; re-tapping the same look retries the same
 * value instead of toggling the live state back. The visible-feedback flag
 * lut_favorite_notice lives in nxui.c (defined before this header) so the
 * leave/switch paths can clear it; it stays distinct from lut_submit_failed. */
static char lut_favorite_pending_key[64];
static int lut_favorite_pending_add=-1;
static int lut_field_supported(int field) {
    if(field>=8&&!nx_tex_enabled(nx_ui_data_root()))return 0;
    return selected&&!(field==2&&lut_reference_valid&&lut_reference_mono);
}
static int lut_custom_group_index(const char *group_id) {
    for(int i=0;i<lut_custom_group_count;i++)if(!strcmp(lut_custom_group_id[i],group_id))return i;
    return -1;
}
static const char *lut_category_label(int group) {
    if(group<NX_LUT_CUSTOM_GROUP_BASE)return lut_categories[group];
    int index=group-NX_LUT_CUSTOM_GROUP_BASE;
    return index>=0&&index<lut_custom_group_count?lut_custom_group_label[index]:"";
}
static int lut_category_available(int group) {
    if(group<0||group>=NX_LUT_CATEGORY_COUNT)return 0;
    if(group<=1)return 1;
    return lut_category_count[group]>0;
}
static void lut_save_navigation(void) {
    if(!lut_nav_dirty)return;
    char value[64];
    if(lut_category<NX_LUT_CUSTOM_GROUP_BASE)snprintf(value,sizeof value,"%d\n",lut_category);
    else if(lut_category>=NX_LUT_CUSTOM_GROUP_BASE&&
            lut_category<NX_LUT_CUSTOM_GROUP_BASE+lut_custom_group_count)
        snprintf(value,sizeof value,"%s\n",lut_custom_group_id[lut_category-NX_LUT_CUSTOM_GROUP_BASE]);
    else return;
    if(nx_ui_pref_write("lut-category",value))lut_nav_dirty=0;
}
static void lut_request_leave(int target) {
    lut_prefetch_cancel();
    /* Exit intent follows the request snapshot that owns the transaction.
     * With a queued or in-flight LUT request, a MENU leave (target 1/2) also
     * schedules the remaining per-look drafts: after the current task
     * completes they are flushed, and only full success honors the exit —
     * a failure keeps the panel open with the drafts. Fn (target 0) keeps
     * its narrower scope: save the current look only and stay. */
    if(child){if(busy_kind==1){lut_exit_after_save=target;if(lut_request_inflight_valid)lut_request_inflight.exit_after=target;
        if(target&&lut_look_draft_count)lut_leave_flush_after=target;
        fprintf(stderr,"LUT_LEAVE_BUSY stage=%s target=%d flush_after=%d drafts=%d\n",
            "inflight",target,lut_leave_flush_after,lut_look_draft_count);}return;}
    if(queue.commit_requested){lut_exit_after_save=target;if(lut_request_pending_valid)lut_request_pending.exit_after=target;
        if(target&&lut_look_draft_count)lut_leave_flush_after=target;
        fprintf(stderr,"LUT_LEAVE_BUSY stage=%s target=%d flush_after=%d drafts=%d\n",
            "queued",target,lut_leave_flush_after,lut_look_draft_count);return;}
    if(queue.close_requested)return;
    if(lut_has_changes()){lut_leave_dialog=1;lut_leave_target=target;lut_leave_option=2;dirty=1;return;}
    lut_save_navigation();
    lut_hud_begin_exit(0);
    /* A HUD session that re-pointed the RAM selection must put the card table
     * back before leaving, otherwise the viewfinder keeps the transient
     * compose after the panel is gone. A confirmed save has already replaced
     * the selection, so the flag is cleared on submit and this is a no-op. */
    if(target==2){
        lut_hud_request_menu_restore();
        mfw_return_requested=dirty=1;
    }else{
        if(lut_live_panel()&&lut_hud_preview_used&&!child)lut_hud_start_restore(0);
        queue.close_requested=1;
    }
}
static void lut_leave_pick(int option) {
    if(option==0){
        /* Save scope is explicit: every stashed draft goes to the card once
         * the displayed choice commits successfully. */
        if(!lut_draft_stash()) {
            lut_submit_failed=1;dirty=1;
            message("部分调整保存未确认 · 请重试或继续编辑");
            return;
        }
        lut_leave_dialog=0;
        confirm_lut(lut_leave_target);
    }
    else if(option==1){
        /* Discard scope is explicit: all drafts of all looks; the displayed
         * look reloads its persisted values. */
        fprintf(stderr,"LUT_DRAFT_DISCARD_ALL count=%d\n",lut_look_draft_count);
        lut_leave_dialog=0;lut_look_draft_count=0;
        lut_baseline_load(selected);
        lut_tune=lut_base_tune;lut_strength=lut_base_strength;lut_fx=lut_base_fx;
        lut_reference_dirty=1;lut_draft=0;
        lut_save_navigation();
        lut_hud_begin_exit(0);
        if(lut_leave_target==2){
            lut_hud_request_menu_restore();
            mfw_return_requested=dirty=1;
        }else queue.close_requested=1;
    }
    else {lut_leave_dialog=0;dirty=1;}
}
static void lut_toggle_view(void) {
    if(!selected||child||queue.commit_requested||lut_leave_dialog)return;
    lut_category_focus=0;lut_toolbar_focus=-1;
    /* Fn leaving the tuning view saves the displayed look only and stays in
     * the panel; other looks' drafts stay untouched in their own slots. */
    if(!lut_list_open){
        if(lut_current_dirty()){
            if(!lut_draft_stash())return;
            int slot=lut_draft_slot(recipes[selected].key);
            if(slot>=0&&!lut_draft_persist_one(&lut_look_drafts[slot])){
                lut_submit_failed=1;dirty=1;message("当前调整保存未确认 · 请重试");return;
            }
            lut_draft_drop(recipes[selected].key);lut_baseline_load(selected);
            lut_draft=0;lut_submit_failed=0;lut_saved_config=1;
            fprintf(stderr,"LUT_PRESET_SAVED key=%s applied=0\n",recipes[selected].key);
        }
        lut_list_open=1;lut_edit=0;
    }
    else {
        lut_list_open=0;lut_edit=selected!=0;lut_field=0;
    }
    lut_list_cursor=0;for(int i=1;i<selected;i++)if(lut_in_group(i))lut_list_cursor++;
    lut_prefetch_schedule();
    fprintf(stderr,"LUT_VIEW list=%d key=%s saving=%d\n",lut_list_open,recipes[selected].key,queue.commit_requested);
    dirty=1;
}

static int lut_detect_brand(int i) {
    const char *key=recipes[i].key,*label=recipes[i].label;
    /* These ids are imported from the film-stock recipe library. Keep them
     * together instead of classifying Superia/Velvia as camera picture styles. */
    if(!strncmp(key,"metol-",6)||strstr(key,"kodak")||strstr(key,"ilford")||
       strstr(label,"柯达")||strstr(label,"伊尔福")||strstr(label,"CineStill"))return 9;
    if(strstr(key,"fuji")||strstr(label,"富士"))return 2;
    if(strstr(key,"olympus")||strstr(label,"奥巴")||strstr(label,"奥林巴斯"))return 3;
    if(strstr(key,"pentax")||strstr(label,"宾得"))return 4;
    if(strstr(key,"panasonic")||strstr(label,"松下")||strstr(label,"Pana"))return 5;
    if(strstr(key,"ricoh")||strstr(label,"理光")||strstr(label,"GR "))return 6;
    if(strstr(key,"sony")||strstr(label,"索尼"))return 7;
    return 8;
}
static void lut_load_custom_groups(const char *base,const struct nx_recipe *catalog,int n) {
    lut_custom_group_count=0;
    memset(lut_custom_group_mask,0,sizeof lut_custom_group_mask);
    memset(lut_custom_group_id,0,sizeof lut_custom_group_id);
    memset(lut_custom_group_label,0,sizeof lut_custom_group_label);
    char file[NXUI_PATH],line[256];
    snprintf(file,sizeof file,"%s/.state/lut-groups.txt",base);
    FILE *in=fopen(file,"r");
    if(!in)return;
    while(fgets(line,sizeof line,in)) {
        line[strcspn(line,"\r\n")]=0;
        if(line[0]=='G'&&line[1]=='|') {
            char *group_id=line+2,*label=strchr(group_id,'|');
            if(!label||lut_custom_group_count>=NX_LUT_CUSTOM_GROUP_MAX)continue;
            *label++=0;
            if(strncmp(group_id,"group-",6)||strlen(group_id)!=18||!*label||lut_custom_group_index(group_id)>=0)continue;
            int index=lut_custom_group_count++;
            snprintf(lut_custom_group_id[index],sizeof lut_custom_group_id[index],"%s",group_id);
            snprintf(lut_custom_group_label[index],sizeof lut_custom_group_label[index],"%s",label);
        }
        else if(line[0]=='L'&&line[1]=='|') {
            char *look_id=line+2,*groups=strchr(look_id,'|');
            if(!groups)continue;
            *groups++=0;
            int look=-1;
            for(int i=0;i<n;i++)if(!strcmp(catalog[i].key,look_id)){look=i+1;break;}
            if(look<0)continue;
            char *save=NULL;
            for(char *group_id=strtok_r(groups,"|",&save);group_id;group_id=strtok_r(NULL,"|",&save)) {
                int group=lut_custom_group_index(group_id);
                if(group>=0)lut_custom_group_mask[look]|=1U<<group;
            }
        }
    }
    fclose(in);
    fprintf(stderr,"LUT_CUSTOM_GROUPS count=%d\n",lut_custom_group_count);
}
static void lut_init_groups(void) {
    memset(lut_category_count,0,sizeof lut_category_count);
    memset(lut_favorite,0,sizeof lut_favorite);
    lut_load_custom_groups(root,recipes+1,count-1);
    /* Favorites read through the same dual-slot store as the LUT choice: the
     * highest-generation valid slot wins, and the legacy single file is only
     * a fallback for old cards. A damaged or truncated record never reads as
     * a favorite set. */
    static char favorite_body[NX_FAVORITES_BODY_MAX];
    if(nx_favorites_read_root(root,favorite_body,sizeof favorite_body)) {
        char key[NX_FAVORITES_KEY_MAX];
        for(char *cursor=favorite_body;*cursor;) {
            size_t key_length=strcspn(cursor,"\n");
            snprintf(key,sizeof key,"%.*s",(int)key_length,cursor);
            cursor+=key_length;cursor+=*cursor?1:0;
            for(int i=1;i<count;i++)if(!strcmp(key,recipes[i].key)){lut_favorite[i]=1;break;}
        }
    }
    for(int i=0;i<count;i++) {
        lut_brand[i]=i?lut_detect_brand(i):0;
        /* Explicit card groups own classified looks; name-based categories
         * only classify looks without an assigned group. */
        if(i&&lut_custom_group_mask[i])for(int group=0;group<lut_custom_group_count;group++)
            if(lut_custom_group_mask[i]&(1U<<group)){lut_brand[i]=NX_LUT_CUSTOM_GROUP_BASE+group;break;}
        lut_category_count[0]++;
        if(i&&lut_brand[i]<NX_LUT_CUSTOM_GROUP_BASE)lut_category_count[lut_brand[i]]++;
        if(lut_favorite[i])lut_category_count[1]++;
        if(i)for(int group=0;group<lut_custom_group_count;group++)
            if(lut_custom_group_mask[i]&(1U<<group))lut_category_count[NX_LUT_CUSTOM_GROUP_BASE+group]++;
    }
    lut_filtered_category=-1;
}
static int lut_item_in_category(int i,int category) {
    if(i==0)return category==0;
    if(i<0)return 0;
    if(category==0)return 1;
    if(category==1)return lut_favorite[i];
    if(category<NX_LUT_CUSTOM_GROUP_BASE)return lut_brand[i]==category;
    int group=category-NX_LUT_CUSTOM_GROUP_BASE;
    return group>=0&&group<lut_custom_group_count&&(lut_custom_group_mask[i]&(1U<<group));
}
static int lut_in_group(int i) {return lut_item_in_category(i,lut_category);}
static void lut_ensure_filtered(void) {
    if(lut_filtered_category==lut_category)return;
    lut_filtered_count=0;
    for(int i=1;i<count;i++)if(lut_in_group(i))lut_filtered[lut_filtered_count++]=i;
    lut_filtered_category=lut_category;
}
static void lut_step(int delta) {
    if(child||queue.commit_requested||queue.close_requested)return;
    int next=selected;
    for(int i=0;i<count;i++) {
        next=(next+delta+count)%count;
        if(lut_in_group(next)){choose(next);return;}
    }
}
static void lut_set_category(int group) {
    if((child&&(!lut_carousel||(busy_kind!=6&&busy_kind!=7)))||queue.commit_requested||queue.close_requested)return;
    int changed=group!=lut_category,previous=selected;
    if(changed&&!lut_draft_stash())return;
    lut_category=group;lut_category_focus=0;lut_toolbar_focus=-1;lut_edit=0;lut_tab_start=-1;lut_nav_dirty=dirty=1;
    /* Changing a group is local navigation, not a confirmed LUT request. */
    if(!lut_in_group(selected))for(int i=group>=2?1:0;i<count;i++)if(lut_in_group(i)) {
        choose(i);break;
    }
    if(changed&&selected==previous)lut_prefetch_schedule();
    lut_list_cursor=0;for(int i=1;i<selected;i++)if(lut_in_group(i))lut_list_cursor++;
}
static void lut_next_category(int delta) {
    int next=lut_category;
    for(int i=0;i<NX_LUT_CATEGORY_COUNT;i++) {
        next=(next+delta+NX_LUT_CATEGORY_COUNT)%NX_LUT_CATEGORY_COUNT;
        if(lut_category_available(next)){lut_set_category(next);lut_category_focus=1;nx_ui_log("LUT_GROUP focus=1 group=%d",lut_category);return;}
    }
}
static void lut_adjust(int delta) {
    /* Editing stays live during a RAM-only preview; only a submit child or a
     * confirm path owns the card and must block the wheel. */
    if(queue.commit_requested||queue.close_requested||!lut_field_supported(lut_field))return;
    if(child&&busy_kind!=6&&busy_kind!=7)return;
    if(lut_field>=8){
        int i=lut_field-8;
        tex_set(&lut_fx,i,tex_value(lut_fx,i)+delta);
        lut_reference_dirty=lut_draft=dirty=1;
        return;
    }
    if(lut_field==7) {change_lut_strength(5*delta);return;}
    int next=lut_tune.value[lut_field]+delta;
    if(next<-10||next>10)return;
    lut_tune.value[lut_field]=next;lut_draft=1;lut_reference_dirty=dirty=1;
}
static void lut_toolbar_activate(int index) {
    if(child||queue.commit_requested||queue.close_requested)return;
    if(index==1&&!selected)return;
    fprintf(stderr,"LUT_TOOLBAR action=%d\n",index);
    if(index==0){choose(0);confirm_lut(1);}
    else if(index==1&&live&&selected>0){
        if(!nx_preview_lut_applied(root)){
            /* The highlighted card owns the preview, not the saved photo LUT. */
            if(nx_preview_state(root)==NX_PREVIEW_BUSY){message("正在恢复预览 · 请稍候");dirty=1;return;}
            if(!start_mfw_action("preview-preference"))message("预览操作未启动 · 请重试");
            return;
        }
        if(lut_panel_preview){
            if(lut_panel_preview_fd>=0||lut_panel_preview_requested){
                lut_panel_preview_requested=0;
                lut_hud_preview_due=lut_hud_preview_used=0;
                lut_hud_last_sent_valid=0;
                lut_panel_preview_shutdown();
            }else lut_panel_preview_requested=1;
            dirty=1;
            return;
        }
        if(nx_preview_state(root)==NX_PREVIEW_BUSY){message("正在恢复预览 · 请稍候");dirty=1;return;}
        /* Submit the displayed intent, never a backend toggle whose meaning
         * can reverse when the boot worker finishes between draw and click.
         * Stock hides this toggle; only an applied LUT reaches here. */
        const char *action=nx_preview_action(lut_preview_shown,nx_preview_lut_applied(root));
        if(!start_mfw_action(action))message("预览操作未启动 · 请重试");
    }
    else if(index==2)lut_request_leave(mfw_menu_root?2:1);
    else if(index==3)confirm_lut(1);
    else if(index==4){
        char launcher[NXUI_PATH];
        if(mfw_menu_root||mfw_menu_launch_path(launcher,sizeof launcher))lut_request_leave(2);
        else message("MOD 菜单未打开");
    }
}
static int lut_hud_group_cursor=-1,lut_hud_scroll;
static int lut_hud_group_pick_memory[NX_LUT_CATEGORY_COUNT];
static int lut_hud_immersive,lut_hud_leaving,lut_hud_hide_on_exit;
static int lut_hud_motion_enabled,lut_hud_auto_hide,lut_hud_motion_quality,lut_hud_overruns;
static long long lut_hud_idle_due,lut_hud_last_step,lut_hud_star_until;
static int lut_hud_star_index;
struct lut_hud_tween { float from,to; long long since; int duration; };
static struct lut_hud_tween lut_hud_visibility,lut_hud_badge,lut_hud_slide,lut_hud_group_slide;
static int lut_hud_group_out[3],lut_hud_group_dir;
/* The selected card never leaves the centre, so lut_hud_slide only carries the
 * neighbour lanes: dir is the way the strip was stepped and pos is the
 * selection that armed it, so a foreign selection change settles at once. */
static int lut_hud_slide_dir,lut_hud_slide_pos,lut_hud_edge_hold,lut_hud_edge_dir;

static float lut_hud_sample(const struct lut_hud_tween *t,long long now) {
    if(!t->duration||now>=t->since+t->duration)return t->to;
    float remaining=1.0f-(float)(now-t->since)/t->duration;
    return t->to+(t->from-t->to)*remaining*remaining*remaining;
}
static void lut_hud_animate(struct lut_hud_tween *t,float to,long long now,int duration) {
    t->from=lut_hud_sample(t,now);
    t->to=to;t->since=now;
    t->duration=lut_hud_motion_enabled&&lut_hud_motion_quality<2&&t->from!=to?duration:0;
    dirty=1;
}
static void lut_hud_enter(void) {
    memset(lut_hud_group_pick_memory,0xff,sizeof lut_hud_group_pick_memory);
    lut_hud_motion_enabled=nx_ui_pref_read_switch("lut-hud-motion",1);
    lut_hud_auto_hide=nx_ui_pref_read_switch("lut-hud-auto-hide",1);
    lut_hud_motion_quality=lut_hud_overruns=0;
    lut_hud_immersive=lut_hud_compact=lut_hud_peek=lut_hud_leaving=lut_hud_hide_on_exit=0;
    lut_hud_last_step=lut_hud_star_until=0;
    lut_hud_visibility=(struct lut_hud_tween){0};
    lut_hud_badge=lut_hud_slide=lut_hud_group_slide=(struct lut_hud_tween){0};
    lut_hud_slide_dir=lut_hud_slide_pos=lut_hud_edge_hold=lut_hud_edge_dir=0;
    long long now=now_ms();
    lut_hud_idle_due=now+1500;
    /* English and numerals use the camera's own Helvetica. The stock SDIC
     * face keeps full coverage for Chinese LUT names and symbols. */
    const char *regular="/usr/share/fonts/HelveticaNeueRegular.ttf";
    const char *medium="/usr/share/fonts/HelveticaNeueMedium.ttf";
    int slim=lut_carousel==NX_HUD_THEME_SLIM;
    XFont **title=slim?&lut_hud_slim_title_font:&lut_hud_title_font;
    if(!*title)*title=nx_cpu_font_with_latin(panel_font_source,slim?27:32,medium);
    if(!lut_hud_card_font)lut_hud_card_font=nx_cpu_font_with_latin(panel_font_source,22,regular);
    if(!lut_hud_ui_font)lut_hud_ui_font=nx_cpu_font_with_latin(panel_font_source,19,regular);
    if(getenv("NX_PANEL_TRACE")){
        fprintf(stderr,"LUT_HUD typography title=%s card=%s ui=%s\n",
            *title&&(*title)->latin?"HelveticaNeueMedium":"SDIC",
            lut_hud_card_font&&lut_hud_card_font->latin?"HelveticaNeueRegular":"SDIC",
            lut_hud_ui_font&&lut_hud_ui_font->latin?"HelveticaNeueRegular":"SDIC");
    }
    /* The first paint is fenced while hidden. Show the finished bar on
     * map rather than waiting for the next render to make it visible. */
    lut_hud_animate(&lut_hud_visibility,1,now,lut_mode&&live?0:160);
}
static void lut_hud_activity(void) {
    if(!lut_carousel||lut_hud_leaving)return;
    long long now=now_ms();
    lut_hud_idle_due=now+1500;
    if(!lut_hud_immersive)return;
    lut_hud_immersive=0;
    if(lut_hud_compact){lut_hud_compact=0;resize_panel();}
    lut_hud_animate(&lut_hud_visibility,1,now,180);
    lut_hud_animate(&lut_hud_badge,0,now,180);
}
static void lut_hud_begin_exit(int applying) {
    if(!lut_hud||lut_hud_leaving||panel_input.unmapped)return;
    if(!lut_carousel){if(applying)nx_panel_input_hide(&panel_input);return;}
    long long now=now_ms();
    int duration=applying&&lut_carousel==NX_HUD_THEME_SLIM?0:130;
    lut_hud_animate(&lut_hud_visibility,0,now,duration);
    lut_hud_animate(&lut_hud_badge,0,now,duration);
    lut_hud_leaving=lut_hud_visibility.duration||lut_hud_badge.duration;
    lut_hud_hide_on_exit=applying&&lut_hud_leaving;
    if(applying&&!lut_hud_leaving)nx_panel_input_hide(&panel_input);
}
static int lut_hud_can_idle(void) {
    return lut_hud_auto_hide&&!lut_hud_drawer&&!lut_hud_group_menu&&!lut_leave_dialog&&!lut_submit_failed&&
        !lut_favorite_notice&&!lut_hud_leaving&&!lut_hud_immersive&&!queue.close_requested&&
        !queue.commit_requested&&(!child||busy_kind==6||busy_kind==7)&&!touch_active;
}
static void lut_hud_motion_tick(long long now) {
    if((!lut_mode&&!srw_hud_active)||!lut_carousel)return;
    if(lut_submit_failed&&!queue.close_requested&&!panel_input.unmapped&&
       !lut_hud_immersive&&lut_hud_visibility.to==0){
        lut_hud_leaving=lut_hud_hide_on_exit=0;
        lut_hud_activity();
        lut_hud_animate(&lut_hud_visibility,1,now,160);
    }
    if(lut_hud_can_idle()&&now>=lut_hud_idle_due){
        lut_hud_immersive=1;
        lut_hud_animate(&lut_hud_visibility,0,now,180);
        lut_hud_animate(&lut_hud_badge,1,now,180);
        nx_ui_log("LUT_HUD immersive=1");
    }
    struct lut_hud_tween *motion[]={&lut_hud_visibility,&lut_hud_badge,&lut_hud_slide,&lut_hud_group_slide};
    for(unsigned i=0;i<sizeof motion/sizeof *motion;i++)if(motion[i]->duration){
        dirty=1;
        if(now>=motion[i]->since+motion[i]->duration)motion[i]->duration=0;
    }
    if(lut_hud_star_until){
        dirty=1;
        if(now>=lut_hud_star_until)lut_hud_star_until=0;
    }
    if(!lut_hud_visibility.duration&&!lut_hud_badge.duration){
        if(lut_hud_leaving){
            lut_hud_leaving=0;
            if(lut_hud_hide_on_exit)nx_panel_input_hide(&panel_input);
            lut_hud_hide_on_exit=0;
        }else if(lut_hud_immersive&&!lut_hud_compact&&!queue.close_requested){
            lut_hud_compact=1;resize_panel();
        }
    }
}
static int lut_hud_moving(void) {
    return lut_carousel&&(lut_mode||srw_hud_active)&&(lut_hud_visibility.duration||lut_hud_badge.duration||
        lut_hud_slide.duration||lut_hud_group_slide.duration||lut_hud_star_until);
}
static void lut_hud_draw_cost(long long elapsed) {
    if(lut_hud_motion_quality==2)return;
    if(lut_mode&&live&&elapsed>=100) {
        /* A single slow paint can consume almost the whole transition. */
        lut_hud_motion_quality=2;
    } else {
        if(!lut_hud_moving())return;
        if(elapsed<=33){lut_hud_overruns=0;return;}
        if(++lut_hud_overruns<3)return;
        ++lut_hud_motion_quality;
    }
    lut_hud_overruns=0;
    nx_ui_log("LUT_HUD motion_quality=%d",lut_hud_motion_quality);
    if(lut_hud_motion_quality==2){
        lut_hud_visibility.duration=lut_hud_badge.duration=lut_hud_slide.duration=lut_hud_group_slide.duration=0;
        lut_hud_star_until=0;dirty=1;
    }
}
static void lut_hud_toggle_peek(void) {
    if(queue.commit_requested||queue.close_requested||lut_hud_leaving)return;
    lut_hud_peek=!lut_hud_peek;
    resize_panel();
    dirty=1;
}
static void lut_hud_reset_tune(void) {
    memset(&lut_tune,0,sizeof lut_tune);
    lut_fx=0;
    lut_strength=100;
    lut_draft=1;
    lut_reference_dirty=dirty=1;
    lut_hud_value_changed();
}
/* Keep touch tabs and directional traversal in the same order. */
static const unsigned char lut_drawer_fields[]={0,1,5,6,2,3,4,7,8,9,12,10,11,13};
static const unsigned char develop_fields[]={0,1,5,6,2,3,4,7,10,11,14,12,13,15,8,9};
static const char *const drawer_tabs[]={"明暗","色彩","柔光","细节","工具"};
static const unsigned char lut_drawer_start[]={0,4,8,11,14,16};
static int drawer_page(int index){
    int page=0;
    while(page<4&&index>=lut_drawer_start[page+1])++page;
    return page;
}
static int develop_index(int field){
    for(int i=0;i<10+TEX_FIELDS;i++)if(develop_fields[i]==field)return i;
    return 0;
}
static int lut_drawer_index(void);
static void lut_drawer_page(int page){
    if(page==drawer_page(lut_drawer_index()))return;
    lut_field=lut_drawer_fields[lut_drawer_start[page]];
    lut_edit=dirty=1;
}
static int lut_drawer_index(void){
    for(int i=0;i<8+TEX_FIELDS;i++)if(lut_drawer_fields[i]==lut_field)return i;
    return 0;
}
static int lut_drawer_enabled(int field){
    return lut_field_supported(field)&&
        (field!=8+TEX_SIZE||tex_value(lut_fx,TEX_GRAIN)!=0);
}
static void lut_drawer_step(int direction){
    int i=lut_drawer_index(),page=drawer_page(i);
    for(i+=direction;i>=lut_drawer_start[page]&&i<lut_drawer_start[page+1];i+=direction){
        if(lut_drawer_enabled(lut_drawer_fields[i])){lut_field=lut_drawer_fields[i];break;}
    }
}
static void lut_key(KeySym key) {
    int left=key==XK_Left||key==XK_KP_Left||key==XF86XK_ScrollDown;
    if(lut_full_minimal){
        /* The fullscreen minimal pages own this map. The shared leave dialog
         * still uses the same three choices and never writes by itself. */
        int right=key==XK_Right||key==XK_KP_Right||key==XF86XK_ScrollUp;
        int ok=key==XK_Return||key==XK_KP_Enter||key==XK_KP_Delete;
        if(lut_leave_dialog){
            if(left||right)lut_leave_option=(lut_leave_option+(right?1:2))%3;
            if(ok)lut_leave_pick(lut_leave_option);
            if(key==XK_Menu||key==XK_Escape)lut_leave_dialog=0;
            dirty=1;return;
        }
        if(queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7)){
            if(key==XK_Menu||key==XK_Escape)lut_request_leave(mfw_menu_root?2:1);
            return;
        }
        lut_full_key(key);return;
    }
    int right=key==XK_Right||key==XK_KP_Right||key==XF86XK_ScrollUp;
    int up=key==XK_Up||key==XK_KP_Up,down=key==XK_Down||key==XK_KP_Down;
    int ok=key==XK_Return||key==XK_KP_Enter||key==XK_KP_Delete;
    /* HUD: Fn toggles the tune drawer, ▲▼ switch groups (or fields while the
     * drawer is open), ◄►/wheel step cards (or values). Browsing is purely
     * local: nothing is submitted until OK, so the preview-off contract holds
     * without a separate code path. */
    if(lut_hud){
        /* Every branch below reads only these keys. A key outside this set is
         * ignored by the whole HUD map, so returning without dirty leaves the
         * previous frame exact instead of rebuilding an identical command
         * stream (the F5 case: 58 commands, zero damage). */
        int hud_key=key==XF86XK_HomePage||key==XK_Menu||key==XK_Escape||left||right||up||down||ok;
        if(!hud_key)return;
        if(key==XF86XK_HomePage&&!lut_leave_dialog&&(!child||busy_kind==6||busy_kind==7)){
            if(lut_hud_peek)lut_hud_toggle_peek();
            else if(lut_hud_drawer)lut_drawer_page((drawer_page(lut_drawer_index())+1)%(nx_tex_enabled(nx_ui_data_root())?4:2));
            else if(selected>0){lut_hud_group_menu=0;lut_hud_toggle_drawer();}
            return;
        }
        /* Only a real submit or a confirm child blocks the HUD key map. The
         * RAM-only preview children (6/7) must not swallow navigation: the
         * strip stays interactive while the viewfinder updates. */
        if(queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7)){
            if(key==XK_Menu||key==XK_Escape)lut_request_leave(mfw_menu_root?2:1);
            return;
        }
        if(lut_leave_dialog){
            if(left||right)lut_leave_option=(lut_leave_option+(right?1:2))%3;
            if(ok)lut_leave_pick(lut_leave_option);
            if(key==XK_Menu||key==XK_Escape)lut_leave_dialog=0;
            dirty=1;return;
        }
        if(lut_hud_drawer){
            if(up||down)lut_drawer_step(down?1:-1);
            if(left||right){lut_adjust(right?1:-1);lut_hud_value_changed();}
            if(ok)confirm_lut(1);
        }else if(lut_hud_group_menu){
            int groups[NX_LUT_CATEGORY_COUNT],ng=0,pos=0;
            for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)if(lut_category_available(g))groups[ng++]=g;
            for(int j=0;j<ng;j++)if(groups[j]==lut_category){pos=j;break;}
            if(lut_hud_group_cursor<0||lut_hud_group_cursor>=ng)lut_hud_group_cursor=pos;
            int cursor=lut_hud_group_cursor;
            if(ng>0){
                if(left)cursor=(cursor-1+ng)%ng;
                if(right)cursor=(cursor+1)%ng;
                if(up)cursor=(cursor-4+ng*4)%ng;
                if(down)cursor=(cursor+4)%ng;
                lut_hud_group_cursor=cursor;
                if(ok){
                    lut_hud_group_pick(groups[cursor],cursor<pos?-1:1);
                    lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();
                }
            }
        }else{
            if(up){lut_hud_group_menu=1;lut_hud_drawer=0;lut_hud_group_cursor=-1;resize_panel();}
            if(down)lut_hud_group(1);
            if(left||right)lut_hud_step(right?1:-1);
            if(ok)confirm_lut(1);
        }
        /* MENU mirrors the footer cell: closes group popup or tune drawer
         * first, and only the card strip exits. */
        if(key==XK_Menu||key==XK_Escape){
            if(lut_hud_group_menu){lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();}
            else if(lut_hud_drawer)lut_hud_toggle_drawer();
            else lut_request_leave(mfw_menu_root?2:1);
        }
        dirty=1;return;
    }
    if(key==XF86XK_HomePage&&!lut_leave_dialog&&!child){lut_toggle_view();return;}
    if(child||queue.commit_requested){if(key==XK_Menu||key==XK_Escape)lut_request_leave(mfw_menu_root?2:1);return;}
    if(lut_leave_dialog){
        if(left||right)lut_leave_option=(lut_leave_option+(right?1:2))%3;
        if(ok)lut_leave_pick(lut_leave_option);
        if(key==XK_Menu||key==XK_Escape)lut_leave_dialog=0;
        dirty=1;return;
    }
    if(lut_toolbar_focus>=0){
        if(!selected&&lut_toolbar_focus<2)lut_toolbar_focus=2;
        if(left||right){
            if(!selected)lut_toolbar_focus=5-lut_toolbar_focus;
            else lut_toolbar_focus=(lut_toolbar_focus+(right?1:3))%4;
        }
        if(down){lut_toolbar_focus=-1;lut_category_focus=1;}
        if(ok&&lut_toolbar_focus>=0)lut_toolbar_activate(lut_toolbar_focus);
        if(key==XK_Menu||key==XK_Escape)lut_request_leave(mfw_menu_root?2:1);
        dirty=1;return;
    }
    if(lut_category_focus){
        if(left||right)lut_next_category(right?1:-1);
        if(up){lut_category_focus=0;lut_toolbar_focus=selected?1:2;}
        if(down||ok){lut_category_focus=0;nx_ui_log("LUT_GROUP focus=0 group=%d",lut_category);}
        if(key==XK_Menu||key==XK_Escape)lut_request_leave(mfw_menu_root?2:1);
        dirty=1;return;
    }
    if(lut_list_open){
        lut_ensure_filtered();int n=lut_filtered_count;
        if(up&&lut_list_cursor==0){lut_category_focus=1;nx_ui_log("LUT_GROUP focus=1 group=%d",lut_category);}
        else if(n&&(left||right||up||down)){
            int forward=right||down;
            int next=selected?(lut_list_cursor+(forward?1:n-1))%n:forward?0:n-1;
            choose(lut_filtered[next]);
        }
        if(ok)confirm_lut(1);
        if(key==XK_Menu||key==XK_Escape)lut_request_leave(mfw_menu_root?2:1);
        dirty=1;return;
    }
    if(key==XK_space){lut_reference_next();lut_reference_unmixed_dirty=1;return;}
    /* Fn owns view changes. Reference-image taps and the top parameter must
     * never silently turn a tuning-wheel event into selection of another LUT. */
    if(!selected)return;
    lut_edit=1;
    if(left||right)lut_adjust(right?1:-1);
    if(down){do{lut_field=(lut_field+1)%(8+TEX_FIELDS);}while(!lut_field_supported(lut_field));}
    if(up){do{lut_field=(lut_field+7+TEX_FIELDS)%(8+TEX_FIELDS);}while(!lut_field_supported(lut_field));}
    if(ok)confirm_lut(1);
    dirty=1;
}
static void lut_toggle_favorite(void) {
    if(!live||!selected||child||queue.commit_requested||queue.close_requested)return;
    char directory[NXUI_PATH];struct stat64 st;
    snprintf(directory,sizeof directory,"%s/.state",root);
    if((mkdir(directory,0700)&&errno!=EEXIST)||__lxstat64(3,directory,&st)||!S_ISDIR(st.st_mode)){
        lut_favorite_notice=1;fprintf(stderr,"LUT_FAVORITES state directory unavailable dir=%s\n",directory);
        message("收藏未保存");return;}
    /* Build the candidate list first: memory state flips only after the card
     * accepted it, so a failed or truncated write keeps the old favorites.
     * An unconfirmed write keeps its expected state pending: re-tapping the
     * same look retries that value rather than reversing it. */
    static char text[NXUI_MAX_LUT_CHOICES*66];
    int pending_here=lut_favorite_pending_add>=0&&!strcmp(recipes[selected].key,lut_favorite_pending_key);
    size_t length=0;int overflow=0,adding=pending_here?lut_favorite_pending_add:!lut_favorite[selected];
    for(int i=1;i<count&&!overflow;i++) {
        int include=i==selected?adding:lut_favorite[i];
        if(!include)continue;
        int n=snprintf(text+length,sizeof text-length,"%s\n",recipes[i].key);
        if(n<0||n>=(int)(sizeof text-length))overflow=1;
        else length+=(size_t)n;
    }
    if(overflow){message("收藏列表过大 · 未保存");return;}
    /* Same dual-slot store the menu reads: write is verified before the old
     * slot is touched, so a short or failed write keeps the previous set. */
    int saved=nx_favorites_write_root(root,text,length);
    if(!saved){lut_favorite_notice=1;fprintf(stderr,"LUT_FAVORITES card write failed dir=%s\n",directory);message("收藏未保存，请重试");return;}
    if(saved<0) {
        snprintf(lut_favorite_pending_key,sizeof lut_favorite_pending_key,"%s",recipes[selected].key);
        lut_favorite_pending_add=adding;lut_favorite_notice=1;
        fprintf(stderr,"LUT_FAVORITES durability unconfirmed key=%s add=%d\n",recipes[selected].key,adding);
        message("收藏已写入，耐久未确认 · 再点一次确认");
    }
    else {lut_favorite_pending_key[0]=0;lut_favorite_pending_add=-1;lut_favorite_notice=0;}
    lut_favorite[selected]=adding;
    if(lut_carousel&&lut_hud_motion_enabled&&lut_hud_motion_quality<2){
        lut_hud_star_index=selected;lut_hud_star_until=now_ms()+120;
    }
    lut_init_groups();dirty=1;
    if(lut_carousel&&lut_category==1&&!adding){
        choose(0);
        lut_hud_schedule_preview();
    }
}
static void lut_update_reference(void) {
    /* Minimal never builds the static sample. Classic with the sample switched
     * off also skips the decode/table work entirely, not just the draw. */
    if(lut_full_minimal||!lut_reference_sample)return;
    if(!lut_reference_dirty)return;
    lut_reference_dirty=0;
    if(lut_reference_index!=selected) {
        lut_reference_index=selected;lut_reference_valid=0;
        lut_reference_mono=0;
        lut_reference_unmixed_dirty=1;
        if(selected) {
            char file[NXUI_PATH];snprintf(file,sizeof file,"%s/looks/%s/table.d4lut",root,recipes[selected].key);
            /* LOOK-CACHE: reference tables for the four most recent looks are
             * served from the session cache instead of re-reading 4380 bytes
             * for every selection change. */
            lut_reference_valid=nx_table_cache_load(file,lut_reference_table,4380)==0;
            if(lut_reference_valid)for(unsigned i=0;i<2190;i++)if(lut_reference_table[i]>1023||(i%730==729&&lut_reference_table[i]))lut_reference_valid=0;
            if(lut_reference_valid){lut_reference_mono=1;for(unsigned i=0;i<729;i++)if(lut_reference_table[i]!=lut_reference_table[730+i]||lut_reference_table[i]!=lut_reference_table[1460+i]){lut_reference_mono=0;break;}}
        }
    }
    if(lut_reference_valid&&(lut_reference_tuned_index!=selected||
       memcmp(&lut_reference_cached_tune,&lut_tune,sizeof lut_tune))) {
        nx_tune_table(lut_reference_table,lut_reference_tuned,&lut_tune);
        lut_reference_cached_tune=lut_tune;lut_reference_tuned_index=selected;
        lut_reference_unmixed_dirty=1;
    }
    if(!lut_reference_axes_ready) {
        for(unsigned i=0;i<256;i++) {
            unsigned n=i*8,pos=n/255;
            lut_reference_position[i]=pos==8?7:pos;
            lut_reference_fraction[i]=pos==8?255:n%255;
        }
        for(unsigned i=0;i<1024;i++) lut_reference_to8[i]=(unsigned char)((i*255+511)/1023);
        lut_reference_axes_ready=1;
    }
    int built_pixels=0;
    int camera=lut_live_valid&&!lut_reference_fixed;
    const unsigned char *src_base=camera?lut_live_rgb:nx_reference_rgb[lut_reference_scene];
    if(lut_reference_valid&&!lut_reference_original&&lut_strength&&lut_reference_unmixed_dirty) {
        if(camera||lut_reference_coord_scene!=lut_reference_scene) {
            const unsigned char *base=src_base;
            for(unsigned i=0;i<NX_REF_W*NX_REF_H;i++) {
                const unsigned char *src=base+3*i;
                lut_reference_coords[i].index=(uint16_t)(lut_reference_position[src[0]]*81u+
                    lut_reference_position[src[1]]*9u+lut_reference_position[src[2]]);
                lut_reference_coords[i].f0=(unsigned char)lut_reference_fraction[src[0]];
                lut_reference_coords[i].f1=(unsigned char)lut_reference_fraction[src[1]];
                lut_reference_coords[i].f2=(unsigned char)lut_reference_fraction[src[2]];
            }
            lut_reference_coord_scene=camera?-1:lut_reference_scene;
        }
        int mono_tuned=lut_reference_mono&&!lut_tune.value[3]&&!lut_tune.value[4];
        if(mono_tuned) {
            for(unsigned i=0;i<NX_REF_W*NX_REF_H;i++) {
                struct nx_ref_coord cd=lut_reference_coords[i];
                unsigned char v=lut_reference_to8[nx_ref_interpolate(lut_reference_tuned+cd.index,cd.f0,cd.f1,cd.f2)];
                unsigned char *u=lut_reference_unmixed+3*i;
                u[0]=u[1]=u[2]=v;
                if(lut_strength==100)lut_reference_pixels[i]=0xff000000U|((uint32_t)v*0x010101U);
            }
        } else {
            for(unsigned i=0;i<NX_REF_W*NX_REF_H;i++) {
                struct nx_ref_coord cd=lut_reference_coords[i];
                unsigned char *u=lut_reference_unmixed+3*i;
                nx_ref_interpolate3(lut_reference_tuned,cd.index,cd.f0,cd.f1,cd.f2,
                    lut_reference_to8,u);
                if(lut_strength==100)lut_reference_pixels[i]=0xff000000U|((uint32_t)u[0]<<16)|((uint32_t)u[1]<<8)|u[2];
            }
        }
        built_pixels=(lut_strength==100);
        lut_reference_unmixed_dirty=0;
    }

    if(lut_reference_valid&&!lut_reference_original&&lut_strength) {
        if(!built_pixels&&lut_strength==100) {
            for(unsigned i=0;i<NX_REF_W*NX_REF_H;i++) {
                const unsigned char *u=lut_reference_unmixed+3*i;
                lut_reference_pixels[i]=0xff000000U|((uint32_t)u[0]<<16)|((uint32_t)u[1]<<8)|u[2];
            }
        } else if(lut_strength!=100) {
            unsigned s1=(unsigned)lut_strength,s0=100u-s1;
            for(unsigned i=0;i<NX_REF_W*NX_REF_H;i++) {
                const unsigned char *src=src_base+3*i,*u=lut_reference_unmixed+3*i;
                unsigned r=((u[0]*s1+src[0]*s0+50u)*5243u)>>19;
                unsigned g=((u[1]*s1+src[1]*s0+50u)*5243u)>>19;
                unsigned b=((u[2]*s1+src[2]*s0+50u)*5243u)>>19;
                lut_reference_pixels[i]=0xff000000U|(r<<16)|(g<<8)|b;
            }
        }
    } else {
        for(unsigned i=0;i<NX_REF_W*NX_REF_H;i++) {
            const unsigned char *src=src_base+3*i;
            lut_reference_pixels[i]=0xff000000U|((uint32_t)src[0]<<16)|((uint32_t)src[1]<<8)|src[2];
        }
    }
    if(!lut_reference_original&&nx_tex_active(lut_fx)){
        static struct nx_tex_work map;
        static unsigned char y[NX_REF_W*NX_REF_H];
        tex_apply_rgb(lut_reference_pixels,NX_REF_W,NX_REF_W,NX_REF_H,lut_fx,0x529af137u,&map,y);
    }
    lut_reference.revision++;
}
static void lut_place(float x,float y,float w,float h) {nk_layout_space_push(ctx,nk_rect(x,y,w,h));}
static int lut_button(const char *label,int active) {
    struct nk_style_button saved=ctx->style.button;
    if(active) {
        ctx->style.button.normal=nk_style_item_color(nk_rgb(35,111,188));
        ctx->style.button.hover=ctx->style.button.normal;
        ctx->style.button.text_normal=nk_rgb(255,255,255);
    }
    int clicked=nk_button_label(ctx,label);ctx->style.button=saved;return clicked;
}
static int lut_toolbar_button(const char *label,int index,int active) {
    struct nk_style_button saved=ctx->style.button;
    if(lut_toolbar_focus==index){ctx->style.button.border=3;ctx->style.button.border_color=nk_rgb(191,224,255);}
    int clicked=lut_button(label,active);
    ctx->style.button=saved;
    if(clicked){lut_toolbar_focus=index;lut_category_focus=0;dirty=1;}
    return clicked;
}
static void lut_slider_row(int field,float x,float y,float w) {
    struct nk_rect bounds;
    const int strength=field==7,tex=field>=8,centered=!strength&&(!tex||field==8+TEX_CLARITY);
    const int min=tex||strength?0:-10,max=tex?tex_max[field-8]:strength?100:10,step=strength?5:1;
    int value=tex?tex_value(lut_fx,field-8):strength?lut_strength:lut_tune.value[field];
    int focused=lut_edit&&lut_field==field;
    int supported=lut_field_supported(field);
    struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
    struct nk_rect row=nk_layout_space_rect_to_screen(ctx,nk_rect(x,y,w,42));
    nk_fill_rect(canvas,row,7,focused?nk_rgb(29,51,75):nk_rgb(31,34,39));
    struct nk_style_button button=ctx->style.button;
    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(0,0,0,0));
    ctx->style.button.text_alignment=NK_TEXT_LEFT;
    if(!supported)ctx->style.button.text_normal=nk_rgb(115,123,133);
    lut_place(x+10,y,112,42);
    if(nk_button_label(ctx,tex?tex_labels[field-8]:nx_tune_label(field))&&supported){lut_field=field;lut_edit=1;lut_category_focus=0;dirty=1;}
    ctx->style.button=button;
    lut_place(x+124,y, w-210,42);
    nk_widget(&bounds,ctx);
    if(supported&&!lut_leave_dialog&&!child&&!queue.commit_requested&&!queue.close_requested&&nk_input_is_mouse_down(&ctx->input,NK_BUTTON_LEFT)&&
       nk_input_has_mouse_click_down_in_rect(&ctx->input,NK_BUTTON_LEFT,bounds,1)) {
        float t=(ctx->input.mouse.pos.x-bounds.x-8)/(bounds.w-16);
        if(t<0)t=0;
        if(t>1)t=1;
        int next=min+(int)(t*(max-min)/step+0.5f)*step;
        if(next!=value) {
            if(tex)tex_set(&lut_fx,field-8,next);else if(strength)lut_strength=next;else lut_tune.value[field]=next;
            value=next;lut_draft=1;lut_reference_dirty=dirty=1;
        }
    }
    float fraction=(float)(value-min)/(max-min),travel=bounds.w-16;
    nk_fill_rect(canvas,nk_rect(bounds.x+8,bounds.y+19,travel,4),2,nk_rgb(69,75,84));
    float zero=centered?travel/2:0,position=travel*fraction;
    /* Emit a constant command count across zero so crossing 0 does not shift
     * downstream command indices in nx_cpu_damage(); the opaque thumb below
     * overwrites the 1px placeholder completely. */
    if(supported){
        float fill_x=position<zero?position:zero;
        float fill_w=position<zero?zero-position:position-zero;
        nk_fill_rect(canvas,nk_rect(bounds.x+8+fill_x,bounds.y+19,fill_w<1.0f?1.0f:fill_w,4),
                     fill_w<1.0f?0:2,nk_rgb(76,154,232));
    }
    if(centered)nk_fill_rect(canvas,nk_rect(bounds.x+8+travel/2,bounds.y+15,1,12),0,nk_rgb(128,137,148));
    if(supported)nk_fill_rect(canvas,nk_rect(bounds.x+position+3,bounds.y+11,10,20),4,nk_rgb(219,234,249));
    char number[24];if(tex)tex_format(number,sizeof number,field-8,value);else snprintf(number,sizeof number,strength?"%d%%":"%+d",value);
    lut_place(x+w-82,y,74,42);nk_label_colored(ctx,supported?number:"—",NK_TEXT_RIGHT,nk_rgb(225,232,241));
}
/* Shared HUD host: the carousel/drawer drawing and key components read
 * their data and actions through this table. The shooting panel leaves
 * lut_hud_host_cur NULL and every getter falls back to the shooting host
 * below (identical behaviour); SRW playback installs its own host whose
 * callbacks read only SRW-local state and never the shooting globals
 * (selected/recipes/lut_tune/... stay untouched by playback). Component
 * state (tweens, drawer, group menu, peek, immersive) remains shared. */
struct lut_hud_host {
    void *ctx;
    int field_count,drawer_per_page,drawer_tabs,toolbar_mask,show_mod_menu;
    float drawer_rows_y,drawer_row_h;
    const char *drawer_ok_label,*peek_ok_label;
    int (*theme)(void*);
    int (*y_base)(void*);
    int (*view_height)(void*);
    void (*build_cards)(void*);
    int (*selected)(void*);
    const char *(*card_name)(void*,int);
    const char *(*card_full_name)(void*,int);
    int (*card_brand)(void*,int);
    int (*card_favorite)(void*,int);
    int (*card_origin)(void*,int);
    int (*group_count)(void*);
    int (*group_at)(void*,int);
    const char *(*group_label)(void*,int);
    int (*current_group)(void*);
    void (*set_group)(void*,int);
    int (*in_group)(void*,int);
    void (*choose)(void*,int);
    void (*group_pick)(void*,int,int);
    void (*value_changed)(void*);
    void (*confirm)(void*);
    void (*drawer_confirm)(void*);
    void (*peek_confirm)(void*);
    void (*close_action)(void*);
    void (*mod_menu_action)(void*);
    void (*toolbar_action)(void*,int);
    const char *(*preview_label)(void*);
    int (*preview_on)(void*);
    const char *(*off_label)(void*);
    const char *(*alert_text)(void*);
    int (*can_tune)(void*);
    int (*can_open_drawer)(void*);
    int (*field_get)(void*);
    void (*field_select)(void*,int);
    int (*field_supported)(void*,int);
    const char *(*field_label)(void*,int);
    void (*field_value_text)(void*,int,char*,size_t);
    float (*field_frac)(void*,int);
    void (*field_set)(void*,int,float);
    void (*field_adjust)(void*,int,int);
    void (*reset_tune)(void*);
    const char *(*menu_label)(void*,int);
    const char *(*ok_label)(void*,int);
    const char *(*fn_label)(void*,int,int);
};
static const struct lut_hud_host *lut_hud_host_cur;
/* Shooting host callbacks: thin wrappers over the existing globals and
 * functions, so shooting semantics are unchanged. */
static int lut_hud_theme_live(void *ctx){(void)ctx;return lut_carousel;}
static int lut_hud_y_base_zero(void *ctx){(void)ctx;return 0;}
static int lut_hud_view_live(void *ctx){(void)ctx;return height;}
static int lut_hud_selected_shooting(void *ctx){(void)ctx;return selected;}
static const char *lut_hud_card_name_shooting(void *ctx,int card){(void)ctx;return lut_hud_carousel_name(card);}
static const char *lut_hud_card_full_shooting(void *ctx,int card){(void)ctx;return card>0?recipes[card].label:"原厂色彩直出";}
static int lut_hud_card_brand_shooting(void *ctx,int card){(void)ctx;return lut_brand[card];}
static int lut_hud_card_favorite_shooting(void *ctx,int card){(void)ctx;return lut_favorite[card];}
static int lut_hud_card_origin_shooting(void *ctx,int card){(void)ctx;return lut_origin_selected==card;}
static int lut_hud_group_count_shooting(void *ctx){(void)ctx;int n=0;for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)if(lut_category_available(g))n++;return n;}
static int lut_hud_group_at_shooting(void *ctx,int pos){(void)ctx;for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)if(lut_category_available(g)&&pos--==0)return g;return 0;}
static const char *lut_hud_group_label_shooting(void *ctx,int group){(void)ctx;return lut_category_label(group);}
static int lut_hud_current_group_shooting(void *ctx){(void)ctx;return lut_category;}
static void lut_hud_set_group_shooting(void *ctx,int group){(void)ctx;lut_set_category(group);}
static int lut_hud_in_group_shooting(void *ctx,int card){(void)ctx;return lut_item_in_category(card,lut_category);}
static void lut_hud_choose_shooting(void *ctx,int card){(void)ctx;choose(card);}
static void lut_hud_group_pick_shooting(void *ctx,int group,int direction){(void)ctx;lut_hud_group_pick(group,direction);}
static void lut_hud_value_changed_shooting(void *ctx){(void)ctx;lut_hud_schedule_preview();}
static void lut_hud_confirm_shooting(void *ctx){(void)ctx;lut_toolbar_activate(3);}
static void lut_hud_peek_confirm_shooting(void *ctx){(void)ctx;confirm_lut(1);}
static void lut_hud_close_shooting(void *ctx){(void)ctx;lut_toolbar_activate(2);}
static void lut_hud_mod_menu_shooting(void *ctx){(void)ctx;lut_toolbar_activate(4);}
static void lut_hud_toolbar_shooting(void *ctx,int id){
    (void)ctx;
    if(id==1){lut_toolbar_activate(1);return;}
    if(id==2){lut_toggle_favorite();return;}
    if(lut_carousel){
        choose(0);
        lut_hud_slide.duration=lut_hud_group_slide.duration=lut_hud_edge_hold=0;
        if(lut_hud_group_menu){lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();}
        lut_hud_schedule_preview();
    }else lut_toolbar_activate(0);
}
static const char *lut_hud_preview_label_shooting(void *ctx){(void)ctx;return (child&&busy_kind==6)?"同步中…":nx_preview_label(lut_preview_shown);}
static int lut_hud_preview_on_shooting(void *ctx){(void)ctx;return lut_preview_shown==NX_PREVIEW_ON;}
static const char *lut_hud_off_label_shooting(void *ctx){(void)ctx;return lut_carousel?"关 LUT":(selected?"关闭 LUT":"已关");}
static const char *lut_hud_alert_shooting(void *ctx){(void)ctx;return (lut_submit_failed||lut_favorite_notice)&&status[0]?status:NULL;}
static int lut_hud_can_tune_shooting(void *ctx){(void)ctx;int r=0;if(selected>0&&lut_in_group(selected))r=1;return r;}
static int lut_hud_can_open_shooting(void *ctx){(void)ctx;return selected>0;}
static int lut_hud_field_get_shooting(void *ctx){(void)ctx;return lut_field;}
static void lut_hud_field_select_shooting(void *ctx,int field){(void)ctx;if(lut_field_supported(field)){lut_field=field;lut_edit=1;}}
static int lut_hud_field_supported_shooting(void *ctx,int field){(void)ctx;return lut_field_supported(field);}
static const char *lut_hud_field_label_shooting(void *ctx,int field){(void)ctx;return field>=8?tex_labels[field-8]:nx_tune_label(field);}
static void lut_hud_field_value_shooting(void *ctx,int field,char *buf,size_t size){(void)ctx;if(field>=8)tex_format(buf,size,field-8,tex_value(lut_fx,field-8));else if(field==7)snprintf(buf,size,"%d%%",lut_strength);else if(lut_field_supported(field))snprintf(buf,size,"%+d",lut_tune.value[field]);else snprintf(buf,size,"—");}
static float lut_hud_field_frac_shooting(void *ctx,int field){(void)ctx;if(field>=8)return (float)tex_value(lut_fx,field-8)/tex_max[field-8];return field==7?(float)lut_strength/100.0f:((float)lut_tune.value[field]+10.0f)/20.0f;}
static void lut_hud_field_set_shooting(void *ctx,int field,float tpos){(void)ctx;lut_field=field;lut_edit=1;if(field>=8)tex_set(&lut_fx,field-8,(int)(tpos*tex_max[field-8]+0.5f));else if(field==7)lut_strength=(int)(tpos*100.0f+0.5f);else lut_tune.value[field]=(int)(tpos*20.0f+0.5f)-10;lut_draft=1;lut_reference_dirty=1;}
static void lut_hud_field_adjust_shooting(void *ctx,int field,int delta){(void)ctx;lut_field=field;lut_edit=1;lut_adjust(delta);}
static void lut_hud_reset_shooting(void *ctx){(void)ctx;lut_hud_reset_tune();}
static const char *lut_hud_menu_label_shooting(void *ctx,int group){(void)ctx;return lut_carousel?"MENU 返回":(group?"[MENU] 返回卡片":"[MENU] 返回");}
static const char *lut_hud_ok_label_shooting(void *ctx,int group){(void)ctx;return lut_carousel?(group?"OK 确认":"OK 应用"):(group?"[OK] 确认分组":"[OK] 应用保存");}
static const char *lut_hud_fn_label_shooting(void *ctx,int group,int can){(void)ctx;if(group)return lut_carousel?"":"[▲▼◀▶] 选分组";return can?(lut_carousel?"Fn 微调":"[Fn] 微调"):"";}
static const struct lut_hud_host lut_hud_shooting_host={
    NULL,8+TEX_FIELDS,4,1,7,1,50.0f,56.0f,"OK 保存","OK 保存",
    lut_hud_theme_live,lut_hud_y_base_zero,lut_hud_view_live,NULL,
    lut_hud_selected_shooting,lut_hud_card_name_shooting,lut_hud_card_full_shooting,
    lut_hud_card_brand_shooting,lut_hud_card_favorite_shooting,lut_hud_card_origin_shooting,
    lut_hud_group_count_shooting,lut_hud_group_at_shooting,lut_hud_group_label_shooting,
    lut_hud_current_group_shooting,lut_hud_set_group_shooting,lut_hud_in_group_shooting,
    lut_hud_choose_shooting,lut_hud_group_pick_shooting,lut_hud_value_changed_shooting,
    lut_hud_confirm_shooting,lut_hud_confirm_shooting,lut_hud_peek_confirm_shooting,
    lut_hud_close_shooting,lut_hud_mod_menu_shooting,lut_hud_toolbar_shooting,
    lut_hud_preview_label_shooting,lut_hud_preview_on_shooting,lut_hud_off_label_shooting,
    lut_hud_alert_shooting,lut_hud_can_tune_shooting,lut_hud_can_open_shooting,
    lut_hud_field_get_shooting,lut_hud_field_select_shooting,lut_hud_field_supported_shooting,
    lut_hud_field_label_shooting,lut_hud_field_value_shooting,lut_hud_field_frac_shooting,
    lut_hud_field_set_shooting,lut_hud_field_adjust_shooting,lut_hud_reset_shooting,
    lut_hud_menu_label_shooting,lut_hud_ok_label_shooting,lut_hud_fn_label_shooting};
static const struct lut_hud_host *hud_host(void){return lut_hud_host_cur?lut_hud_host_cur:&lut_hud_shooting_host;}
static int hud_theme(void){return hud_host()->theme(hud_host()->ctx);}
static int hud_y_base(void){return hud_host()->y_base(hud_host()->ctx);}
static int hud_view_height(void){int v=hud_host()->view_height(hud_host()->ctx);return v>0?v:height;}
static int hud_selected(void){return hud_host()->selected(hud_host()->ctx);}
static const char *hud_card_name(int card){return hud_host()->card_name(hud_host()->ctx,card);}
static const char *hud_card_full_name(int card){return hud_host()->card_full_name(hud_host()->ctx,card);}
static int hud_card_brand(int card){return hud_host()->card_brand(hud_host()->ctx,card);}
static int hud_card_favorite(int card){return hud_host()->card_favorite(hud_host()->ctx,card);}
static int hud_card_origin(int card){return hud_host()->card_origin(hud_host()->ctx,card);}
static int hud_group_count(void){return hud_host()->group_count(hud_host()->ctx);}
static int hud_group_at(int pos){return hud_host()->group_at(hud_host()->ctx,pos);}
static const char *hud_group_label(int group){return hud_host()->group_label(hud_host()->ctx,group);}
static int hud_current_group(void){return hud_host()->current_group(hud_host()->ctx);}
static void hud_set_group(int group){hud_host()->set_group(hud_host()->ctx,group);}
static int hud_in_group(int card){return hud_host()->in_group(hud_host()->ctx,card);}
static void hud_choose(int card){hud_host()->choose(hud_host()->ctx,card);}
static void hud_group_pick(int group,int direction){hud_host()->group_pick(hud_host()->ctx,group,direction);}
static void hud_value_changed(void){hud_host()->value_changed(hud_host()->ctx);}
static void hud_confirm(void){hud_host()->confirm(hud_host()->ctx);}
static void hud_drawer_confirm(void){hud_host()->drawer_confirm(hud_host()->ctx);}
static void hud_peek_confirm(void){hud_host()->peek_confirm(hud_host()->ctx);}
static void hud_close_action(void){hud_host()->close_action(hud_host()->ctx);}
static void hud_mod_menu_action(void){if(hud_host()->mod_menu_action)hud_host()->mod_menu_action(hud_host()->ctx);}
static void hud_toolbar_action(int id){hud_host()->toolbar_action(hud_host()->ctx,id);}
static const char *hud_preview_label(void){return hud_host()->preview_label?hud_host()->preview_label(hud_host()->ctx):"";}
static int hud_preview_on(void){return hud_host()->preview_on?hud_host()->preview_on(hud_host()->ctx):0;}
static const char *hud_off_label(void){return hud_host()->off_label(hud_host()->ctx);}
static const char *hud_alert_text(void){return hud_host()->alert_text?hud_host()->alert_text(hud_host()->ctx):NULL;}
static int hud_can_tune(void){return hud_host()->can_tune(hud_host()->ctx);}
static int hud_can_open_drawer(void){return hud_host()->can_open_drawer(hud_host()->ctx);}
static int hud_field_get(void){return hud_host()->field_get(hud_host()->ctx);}
static void hud_field_select(int field){hud_host()->field_select(hud_host()->ctx,field);}
static int hud_field_supported(int field){return hud_host()->field_supported(hud_host()->ctx,field);}
static const char *hud_field_label(int field){return hud_host()->field_label(hud_host()->ctx,field);}
static void hud_field_value_text(int field,char *buf,size_t size){if(hud_host()->field_value_text)hud_host()->field_value_text(hud_host()->ctx,field,buf,size);else snprintf(buf,size,"—");}
static float hud_field_frac(int field){return hud_host()->field_frac(hud_host()->ctx,field);}
static void hud_field_set(int field,float frac){hud_host()->field_set(hud_host()->ctx,field,frac);}
static void hud_field_adjust(int field,int delta){hud_host()->field_adjust(hud_host()->ctx,field,delta);}
static void hud_reset_tune(void){hud_host()->reset_tune(hud_host()->ctx);}
static const char *hud_menu_label(int group){return hud_host()->menu_label(hud_host()->ctx,group);}
static const char *hud_ok_label(int group){return hud_host()->ok_label(hud_host()->ctx,group);}
static const char *hud_fn_label(int group,int can){return hud_host()->fn_label(hud_host()->ctx,group,can);}
/* The carousel, drawer and compact badge share a bottom-docked surface. */
#define NX_HUD_EDGE 16
#define NX_HUD_CARDS 3
#define NX_HUD_CARD_W 250
#define NX_HUD_CARD_H 114
#define NX_HUD_CARD_GAP 12
/* A discrete step that reaches an end is repeated faster than this while the
 * user keeps holding the input; only a later, separate step past the end is
 * allowed to cycle. */
#define NX_HUD_BURST_MS 240
/* The strip always starts with the stock card. lut_filtered is built from
 * index 1 (category membership is undefined for the off card), so reusing it
 * here made "原厂关" unreachable: stepping left from the first look wrapped to
 * the last one and the preview could never return to stock. */
static int lut_hud_cards[NXUI_MAX_LUT_CHOICES],lut_hud_count;
static void lut_hud_build_cards(void) {
    if(lut_hud_host_cur&&lut_hud_host_cur->build_cards){lut_hud_host_cur->build_cards(lut_hud_host_cur->ctx);return;}
    lut_ensure_filtered();
    lut_hud_count=0;
    if(count>0)lut_hud_cards[lut_hud_count++]=0;
    for(int i=0;i<lut_filtered_count;i++)lut_hud_cards[lut_hud_count++]=lut_filtered[i];
}
static int lut_hud_position(void) {
    for(int i=0;i<lut_hud_count;i++)if(lut_hud_cards[i]==hud_selected())return i;
    return 0;
}
static int lut_hud_wrap(int position) {
    int mod=position%lut_hud_count;
    return mod<0?mod+lut_hud_count:mod;
}
static void lut_hud_follow(void) {
    int position=lut_hud_position();
    if(position<lut_hud_scroll)lut_hud_scroll=position;
    if(position>=lut_hud_scroll+NX_HUD_CARDS)lut_hud_scroll=position-(NX_HUD_CARDS-1);
    if(lut_hud_scroll>lut_hud_count-NX_HUD_CARDS)
        lut_hud_scroll=lut_hud_count>NX_HUD_CARDS?lut_hud_count-NX_HUD_CARDS:0;
    if(lut_hud_scroll<0)lut_hud_scroll=0;
}
static void lut_hud_group_pick(int group,int direction) {
    int previous=hud_current_group(), before=hud_selected();
    if(!lut_carousel){
        hud_set_group(group);lut_hud_scroll=0;
        if(hud_selected()!=before||hud_current_group()!=previous)hud_value_changed();
        return;
    }
    if(group==previous)return;
    lut_hud_build_cards();
    int position=lut_hud_position();
    for(int i=-1;i<=1;i++){
        int old=position+i;
        lut_hud_group_out[i+1]=old>=0&&old<lut_hud_count?lut_hud_cards[old]:-1;
    }
    lut_hud_group_pick_memory[previous]=hud_selected();
    hud_set_group(group);
    if(hud_current_group()!=group)return;
    int remembered=lut_hud_group_pick_memory[group];
    if(remembered==0||hud_in_group(remembered))hud_choose(remembered);
    lut_hud_slide.duration=0;
    lut_hud_edge_hold=0;
    lut_hud_group_dir=direction;
    lut_hud_group_slide=(struct lut_hud_tween){0};
    lut_hud_animate(&lut_hud_group_slide,1,now_ms(),160);
    nx_ui_log("LUT_HUD group=%d index=%d",group,hud_selected());
    if(hud_selected()!=before)hud_value_changed();
}
static void lut_hud_group(int delta) {
    int ng=hud_group_count();
    if(ng<=0)return;
    int pos=0;
    for(int i=0;i<ng;i++)if(hud_group_at(i)==hud_current_group()){pos=i;break;}
    int next=hud_group_at((pos+delta+ng)%ng);
    if(!lut_carousel){
        int before=hud_selected();
        hud_set_group(next);lut_hud_scroll=0;
        if(hud_selected()!=before)hud_value_changed();
        return;
    }
    lut_hud_group_pick(next,delta);
}
static void lut_hud_step(int delta) {
    /* A RAM-only hot preview keeps running while the user keeps browsing; only
     * a real submit blocks. Refusing here dropped taps during preview. */
    if(queue.commit_requested||queue.close_requested)return;
    if(child&&busy_kind!=6&&busy_kind!=7)return;
    lut_hud_build_cards();
    if(!lut_hud_count)return;
    int before=hud_selected();
    if(!lut_carousel){
        int next=lut_hud_wrap(lut_hud_position()+delta);
        hud_choose(lut_hud_cards[next]);
        if(hud_selected()!=before)hud_value_changed();
        lut_hud_follow();
        return;
    }
    long long now=now_ms();
    int position=lut_hud_position(),last=lut_hud_count-1,dir=delta<0?-1:1;
    int target=position+delta,magnitude=delta<0?-delta:delta,next;
    if(target<0||target>last){
        /* A flick that overshoots stops on the boundary. A discrete step past
         * an end only cycles once the burst that reached it has stopped: a
         * held input keeps landing on the same end, a fresh one cycles. */
        int edge=dir<0?0:last;
        int held=magnitude==1&&lut_hud_edge_hold&&lut_hud_edge_dir==dir&&
            now-lut_hud_last_step<NX_HUD_BURST_MS;
        if(position!=edge||held){
            next=edge;
            if(held)lut_hud_last_step=now;
            else lut_hud_edge_hold=0;
        }else{
            next=dir<0?last:0;
            lut_hud_edge_hold=0;
        }
    }else{
        next=target;
        lut_hud_edge_hold=magnitude==1&&next==(dir<0?0:last);
        lut_hud_edge_dir=dir;
    }
    if(next==position)return;
    hud_choose(lut_hud_cards[next]);
    if(hud_selected()==before)return;
    int rapid=now-lut_hud_last_step<140;
    lut_hud_last_step=now;
    lut_hud_group_slide.duration=0;
    lut_hud_slide_dir=next>position?1:-1;
    lut_hud_slide_pos=next;
    /* Only the neighbour lanes replay one step of travel; the centre card is
     * drawn from selected at offset zero and never reads this tween. */
    int jumped=next-position>1||position-next>1;
    lut_hud_slide=(struct lut_hud_tween){0,1.0f,now,0};
    if(lut_hud_motion_enabled&&lut_hud_motion_quality<2&&!jumped)
        lut_hud_slide.duration=rapid?110:150;
    hud_value_changed();
    dirty=1;
}
/* Read neighbouring looks only after browsing settles. A separate, low
 * priority process warms the shared cache so even a blocked card read cannot
 * delay the panel's input loop. A new selection cancels the previous window. */
#define NX_LUT_PREFETCH_RADIUS 8
#define NX_LUT_PREFETCH_IDLE_MS 250
#define NX_LUT_PREFETCH_RETRY_MS 40
static pid_t lut_prefetch_worker;
static int lut_prefetch_worker_cancelled;
static long long lut_prefetch_due;
static unsigned lut_prefetch_plans,lut_prefetch_done,lut_prefetch_cancels;
static int lut_prefetch_enabled=-1;
static int lut_prefetch_ready(void) {
    if(lut_prefetch_enabled<0){
        const char *value=getenv("NX_LUT_PREFETCH");
        lut_prefetch_enabled=!(value&&value[0]=='0'&&!value[1]);
    }
    return lut_prefetch_enabled&&lut_hud&&lut_mode&&live;
}
static void lut_prefetch_cancel(void) {
    lut_prefetch_due=0;
    if(lut_prefetch_worker>0&&!lut_prefetch_worker_cancelled){
        lut_prefetch_worker_cancelled=1;
        if(kill(lut_prefetch_worker,SIGTERM)==0)lut_prefetch_cancels++;
    }
}
static void lut_prefetch_schedule(void) {
    if(!lut_prefetch_ready()||lut_preview_shown!=NX_PREVIEW_ON)return;
    lut_prefetch_cancel();
    lut_prefetch_due=now_ms()+NX_LUT_PREFETCH_IDLE_MS;
}
/* Defer outstanding reads while editing without reopening a warm window. */
static void lut_prefetch_postpone(void) {
    if(lut_prefetch_due||(lut_prefetch_worker>0&&!lut_prefetch_worker_cancelled))
        lut_prefetch_schedule();
}
static void lut_prefetch_load(const char *key,const char *name) {
    char path[NXUI_PATH];
    int length=snprintf(path,sizeof path,"%s/looks/%s/%s",root,key,name);
    if(length<0||length>=(int)sizeof path)return;
    nx_table_cache_prefetch(path);
}
static void lut_prefetch_tick(long long now) {
    if(lut_prefetch_worker>0){
        int status;
        pid_t finished=waitpid(lut_prefetch_worker,&status,WNOHANG);
        if(finished==lut_prefetch_worker){
            if(WIFEXITED(status)&&WEXITSTATUS(status)==0)lut_prefetch_done++;
            lut_prefetch_worker=0;
        }else if(finished<0&&errno==ECHILD)lut_prefetch_worker=0;
    }
    if(!lut_prefetch_ready()||queue.close_requested||panel_input.unmapped||lut_preview_shown!=NX_PREVIEW_ON){
        lut_prefetch_cancel();return;
    }
    if(!lut_prefetch_due||now<lut_prefetch_due)return;
    if(lut_prefetch_worker||lut_hud_preview_due||child||queue.commit_requested||lut_leave_dialog||XPending(display)){
        lut_prefetch_due=now+NX_LUT_PREFETCH_RETRY_MS;return;
    }
    lut_prefetch_due=0;
    lut_ensure_filtered();
    int center=-1;
    for(int i=0;i<lut_filtered_count;i++)if(lut_filtered[i]==selected){center=i;break;}
    int first=center>NX_LUT_PREFETCH_RADIUS?center-NX_LUT_PREFETCH_RADIUS:0;
    int last=center<0?2*NX_LUT_PREFETCH_RADIUS:center+NX_LUT_PREFETCH_RADIUS+1;
    if(last>lut_filtered_count)last=lut_filtered_count;
    if(last-first<=(center>=0))return;
    pid_t parent=getpid(),pid=fork();
    if(pid<0)return;
    if(pid==0){
        signal(SIGTERM,SIG_DFL);
        if(prctl(PR_SET_PDEATHSIG,SIGTERM)||getppid()!=parent)_exit(1);
        (void)setpriority(PRIO_PROCESS,0,19);
#ifdef SYS_ioprio_set
        extern long syscall(long,...);
        (void)syscall(SYS_ioprio_set,IOPRIO_WHO_PROCESS,0,IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE,0));
#endif
        nx_table_cache_after_fork();
        /* A slow read must not keep the launcher lock or X socket open. */
        DIR *fds=opendir("/proc/self/fd");
        if(!fds)_exit(1);
        int scan_fd=dirfd(fds);
        struct dirent *entry;
        while((entry=readdir(fds))){
            int fd=atoi(entry->d_name);
            if(fd>2&&fd!=scan_fd)close(fd);
        }
        closedir(fds);
        if(nx_table_shared_fd()<0)_exit(1);
        for(int i=first;i<last;i++){
            if(i==center)continue;
            const char *key=recipes[lut_filtered[i]].key;
            /* Warm the SD directory entry and tiny preset in the existing
             * idle worker. The UI still reads the latest value on selection. */
            unsigned fx;
            nx_tex_read(root,key,&fx);
            unsigned int reads_before=nx_table_cache_reads;
            lut_prefetch_load(key,"table.d4lut");
            lut_prefetch_load(key,"table-stock3d.d4lut");
            if(nx_table_cache_reads!=reads_before){
                const struct timespec pause={0,20*1000*1000};
                nanosleep(&pause,NULL);
            }
        }
        _exit(0);
    }
    lut_prefetch_worker=pid;lut_prefetch_worker_cancelled=0;lut_prefetch_plans++;
    nx_ui_log("LUT_PREFETCH group=%d center=%d count=%d worker=%ld",
              lut_category,center,last-first-(center>=0),(long)pid);
}
static void lut_prefetch_summary(void) {
    lut_prefetch_cancel();
    if(lut_prefetch_plans)
        fprintf(stderr,"LUT_PREFETCH_SUMMARY plans=%u done=%u cancels=%u\n",
                lut_prefetch_plans,lut_prefetch_done,lut_prefetch_cancels);
}
/* The drawer edits go through lut_adjust and the reset button; both call this
 * so a running preview follows the wheel without a second code path. */
static void lut_hud_value_changed(void) {
    hud_value_changed();
}
static void lut_hud_toggle_drawer(void) {
    /* A preview child does not own the drawer geometry. */
    if(queue.commit_requested||lut_leave_dialog||lut_hud_leaving)return;
    if(!lut_hud_drawer&&!hud_can_open_drawer())return;
    if(child&&busy_kind!=6&&busy_kind!=7)return;
    lut_hud_drawer=!lut_hud_drawer;
    lut_hud_peek=0;
    if(lut_carousel){
        lut_hud_activity();
        lut_hud_visibility.duration=0;lut_hud_visibility.to=0;
        lut_hud_animate(&lut_hud_visibility,1,now_ms(),180);
    }
    resize_panel();
    fprintf(stderr,"LUT_HUD drawer=%d height=%d\n",lut_hud_drawer,height);
    dirty=1;
}
static float lut_text_width(const struct nk_user_font *font,const char *text,int length) {
    return font->width(font->userdata,font->height,text,length);
}
/* Trace-only: label fitting and card name splitting are the two O(n^2) prefix
 * measurement paths; count the fitting path separately. */
static unsigned long long nx_ui_fit_calls, nx_ui_fit_us;
/* Fit a UTF-8 label into a pixel budget by dropping whole runes from the end
 * and appending an ellipsis. Look labels are unbounded ("松下 Color Harmony"),
 * so an unclipped label would overflow the neighbouring card. */
static void lut_label_fit(char *text,size_t capacity,int budget,const struct nk_user_font *font) {
    long long probe = nx_cpu_timing ? nx_cpu_us() : 0;
    int length=(int)strlen(text);
    if(lut_text_width(font,text,length)<=budget){if(nx_cpu_timing){nx_ui_fit_calls++;nx_ui_fit_us+=nx_cpu_us()-probe;}return;}
    const char ellipsis[]="\xe2\x80\xa6";
    float tail=lut_text_width(font,ellipsis,3);
    for(int cut=length;cut>0;){
        cut--;
        while(cut>0&&((unsigned char)text[cut]&0xc0)==0x80)cut--;
        if((size_t)cut+sizeof ellipsis<=capacity&&lut_text_width(font,text,cut)+tail<=budget){
            memcpy(text+cut,ellipsis,sizeof ellipsis);
            if(nx_cpu_timing){nx_ui_fit_calls++;nx_ui_fit_us+=nx_cpu_us()-probe;}
            return;
        }
    }
    text[0]=0;
    if(nx_cpu_timing){nx_ui_fit_calls++;nx_ui_fit_us+=nx_cpu_us()-probe;}
}
/* Split a UTF-8 label into up to two readable lines inside a wide HUD card,
 * keeping whole runes and preferring space boundaries before ellipsizing row 2. */
static void lut_hud_split_name(const char *src,int budget,const struct nk_user_font *font,
    char *line1,size_t line1_cap,char *line2,size_t line2_cap,int balance) {
    line1[0]=0;line2[0]=0;
    if(!src||!*src||!font||budget<=0)return;
    int len=(int)strlen(src);
    float full=lut_text_width(font,src,len);
    if(full<=budget){
        snprintf(line1,line1_cap,"%s",src);return;
    }
    int best=0,space_cut=0,balanced=0,word_cut=0;
    float balanced_diff=budget,word_diff=budget,previous=0;
    for(int pos=0;pos<len;){
        int next=pos+1;
        while(next<len&&((unsigned char)src[next]&0xc0)==0x80)next++;
        float prefix=lut_text_width(font,src,next);
        if(prefix>budget)break;
        best=next;
        int space=src[next-1]==' ';
        if(space)space_cut=next;
        if(balance&&next<len&&full-prefix<=budget){
            float first=space?previous:prefix,second=full-prefix;
            float diff=first>second?first-second:second-first;
            if(diff<balanced_diff){balanced=next;balanced_diff=diff;}
            int word=space||src[next-1]=='-'||
                ((unsigned char)src[pos]>=0xe3&&(unsigned char)src[next]>=0xe3);
            if(word&&diff<word_diff){word_cut=next;word_diff=diff;}
        }
        previous=prefix;
        pos=next;
    }
    if(best<=0){
        /* Not even the first rune fits the budget. Copying one byte would leave
         * a truncated multi-byte UTF-8 lead byte on line 1; leave it empty and
         * let line 2 carry the whole label with the usual fitting. */
        snprintf(line2,line2_cap,"%s",src);
        lut_label_fit(line2,line2_cap,budget,font);
        return;
    }
    int cut=word_cut?word_cut:balanced?balanced:(space_cut>best/2)?space_cut:best;
    size_t copy1=NK_MIN((size_t)cut,line1_cap-1);
    /* When the buffer, not the budget, limits line 1, step back to a rune start
     * so the truncated tail is never half a character. */
    while(copy1>0&&((unsigned char)src[copy1]&0xc0)==0x80)copy1--;
    memcpy(line1,src,copy1);line1[copy1]=0;
    while(copy1>0&&line1[copy1-1]==' ')line1[--copy1]=0;
    const char *rest=src+cut;
    while(*rest==' ')rest++;
    if(*rest){
        snprintf(line2,line2_cap,"%s",rest);
        lut_label_fit(line2,line2_cap,budget,font);
    }
}

enum { HUD_ALPHA_SIDE=153, HUD_ALPHA_CENTER=181, HUD_ALPHA_TOP=175,
       HUD_ALPHA_FOOT=146, HUD_ALPHA_TUNE=102 };
enum { HUD_CARD_TOP=64, HUD_CARD_HEIGHT=88, HUD_CARD_BOTTOM=HUD_CARD_TOP+HUD_CARD_HEIGHT,
       HUD_NAV_MID=166, HUD_FOOT_INSET=48 };
enum { HUD_SLIM_CARD_TOP=46, HUD_SLIM_CARD_HEIGHT=64,
       HUD_SLIM_CARD_BOTTOM=HUD_SLIM_CARD_TOP+HUD_SLIM_CARD_HEIGHT };
static const struct nk_color hud_accent={98,247,246,255};
static const struct nk_color hud_text={247,252,252,255};
static const struct nk_color hud_secondary={196,215,217,255};
static float lut_hud_y;
static struct nk_color lut_hud_fade(struct nk_color c,float alpha) {
    c.a=(nk_byte)(c.a*alpha+0.5f);return c;
}
static struct nk_color lut_hud_pane(int alpha,float opacity) {
    return lut_hud_fade(nk_rgba(14,25,29,alpha),opacity);
}
static struct nk_rect lut_hud_rect(struct nk_rect r) {
    r.y+=lut_hud_y;
    return nk_layout_space_rect_to_screen(ctx,r);
}
static void lut_hud_place(float x,float y,float w,float h) {
    lut_place(x,y+lut_hud_y,w,h);
}
static void lut_hud_text(struct nk_command_buffer *canvas,struct nk_rect r,const char *label,
    const struct nk_user_font *font,struct nk_color color) {
    int len=(int)strlen(label);
    if(!len||!color.a)return;
    float extent=lut_text_width(font,label,len);
    float spare=(r.w-extent)*0.5f;
    if(spare>0){r.x+=spare;r.w-=spare;}
    r.y+=(r.h-font->height)*0.5f;r.h=font->height;
    nk_draw_text(canvas,r,label,len,font,nk_rgba(0,0,0,0),color);
}
struct lut_hud_ink { int top,height; };
static struct lut_hud_ink lut_hud_text_ink(const struct nk_user_font *handle,const char *label) {
    XFont *font=handle->userdata.ptr;
    int top=font->height,bottom=0;
    for(int n=(int)strlen(label);n>0;){
        nk_rune rune;
        int consumed=nx_cpu_rune(label,n,&rune);
        struct nx_cpu_glyph *glyph=nx_cpu_get_glyph(font,rune);
        if(glyph->coverage){
            int y=font->ascent-glyph->top;
            top=NK_MIN(top,y);
            bottom=NK_MAX(bottom,y+(int)glyph->h);
        }
        label+=consumed;n-=consumed;
    }
    return bottom>top?(struct lut_hud_ink){top,bottom-top}:(struct lut_hud_ink){0,0};
}
static void lut_hud_center_ink(struct nk_command_buffer *canvas,struct nk_rect box,
    const char *label,const struct nk_user_font *font,struct nk_color color) {
    struct lut_hud_ink ink=lut_hud_text_ink(font,label);
    box.y+=(box.h-ink.height)*.5f-ink.top;
    box.h=font->height;
    lut_hud_text(canvas,box,label,font,color);
}
static void lut_hud_toolbar_label(struct nk_command_buffer *canvas,struct nk_rect box,
    const char *label,const struct nk_user_font *font,struct nk_color color,int split) {
    /* The star, Han glyphs and Helvetica capitals have different ascenders.
     * Center each visible run on the same line as the toolbar separators. */
    const char *tail=split?strchr(label,' '):NULL;
    char lead[8];
    if(!tail||(size_t)(tail-label)>=sizeof lead){
        lut_hud_center_ink(canvas,box,label,font,color);
        return;
    }
    int length=(int)(tail-label);
    memcpy(lead,label,(size_t)length);lead[length]=0;
    ++tail;
    float lead_w=lut_text_width(font,lead,length),gap=7.0f;
    float tail_w=lut_text_width(font,tail,(int)strlen(tail));
    float x=box.x+(box.w-lead_w-gap-tail_w)*.5f;
    lut_hud_center_ink(canvas,nk_rect(x,box.y,lead_w,box.h),lead,font,color);
    lut_hud_center_ink(canvas,nk_rect(x+lead_w+gap,box.y,tail_w,box.h),tail,font,color);
}
static void lut_hud_key_label(struct nk_command_buffer *canvas,struct nk_rect pill,
    const char *label,const struct nk_user_font *font,float opacity) {
    /* Share one baseline across the Latin key and the Chinese action. */
    const char *action=strchr(label,' ');
    int key_len=(int)(action-label);
    char key[8];
    memcpy(key,label,(size_t)key_len);key[key_len]=0;
    ++action;
    float key_w=lut_text_width(font,key,key_len),gap=7.0f;
    float action_w=lut_text_width(font,action,(int)strlen(action));
    struct lut_hud_ink ink=lut_hud_text_ink(font,label);
    float x=pill.x+(pill.w-key_w-gap-action_w)*.5f;
    float y=pill.y+(pill.h-ink.height)*.5f-ink.top;
    lut_hud_text(canvas,nk_rect(x,y,key_w,font->height),key,font,lut_hud_fade(hud_text,opacity));
    lut_hud_text(canvas,nk_rect(x+key_w+gap,y,action_w,font->height),action,font,lut_hud_fade(hud_secondary,opacity));
}
static const char *lut_hud_carousel_name(int index) {
    if(!index)return "原厂直出";
    const char *name=recipes[index].label;
    const char *brand=lut_category_label(lut_brand[index]);
    size_t length=strlen(brand);
    if(length&&!strncmp(name,brand,length)&&name[length]==' '&&name[length+1])
        return name+length+1;
    return name;
}
static void lut_hud_star(struct nk_command_buffer *canvas,float x,float y,float radius,struct nk_color color) {
    static const float px[]={0,.24f,.95f,.39f,.59f,0,-.59f,-.39f,-.95f,-.24f};
    static const float py[]={-1,-.32f,-.31f,.12f,.81f,.40f,.81f,.12f,-.31f,-.32f};
    for(int i=0;i<10;i++){
        int next=(i+1)%10;
        nk_fill_triangle(canvas,x,y,x+px[i]*radius,y+py[i]*radius,x+px[next]*radius,y+py[next]*radius,color);
    }
}
static void lut_hud_chevron(struct nk_command_buffer *canvas,struct nk_rect r,int side,
    struct nk_color color) {
    float near=side<0?r.x+r.w:r.x,tip=side<0?r.x:r.x+r.w;
    nk_stroke_line(canvas,near,r.y,tip,r.y+r.h*.5f,2,color);
    nk_stroke_line(canvas,tip,r.y+r.h*.5f,near,r.y+r.h,2,color);
}
static void lut_hud_wide_card(struct nk_command_buffer *canvas,int index,float slot,
    float opacity,int primary,long long now,const struct nk_user_font *title,
    const struct nk_user_font *regular,const struct nk_user_font *small) {
    float distance=slot<0?-slot:slot;
    if(distance>1.36f||index<0)return;
    float scale=primary?1.0f:(lut_hud_motion_quality?0.0f:NK_MIN(.3f,1.0f-NK_MIN(distance,1.0f)));
    float w=width*(.28f+.07f*scale),h=68.0f+(HUD_CARD_HEIGHT-68.0f)*scale;
    float center=width*.5f+slot*width*.322f;
    float edge_opacity=distance<=1?1.0f:(1.36f-distance)/.36f;
    float alpha=opacity*edge_opacity;
    struct nk_rect rect=lut_hud_rect(nk_rect(center-w*.5f,HUD_CARD_TOP+(HUD_CARD_HEIGHT-h)*.5f,w,h));
    if(rect.x+rect.w<=0||rect.x>=width)return;
    nk_fill_rect(canvas,rect,primary?14:12,lut_hud_pane(primary?HUD_ALPHA_CENTER:HUD_ALPHA_SIDE,alpha));
    if(primary){
        struct nk_rect inner=nk_rect(rect.x+2,rect.y+2,rect.w-4,rect.h-4);
        nk_stroke_rect(canvas,inner,12,3,lut_hud_fade(nk_rgba(98,247,246,37),alpha));
        nk_stroke_rect(canvas,rect,14,2,lut_hud_fade(hud_accent,alpha));
    }else nk_stroke_rect(canvas,rect,12,1,lut_hud_fade(nk_rgba(224,231,232,100),alpha));

    struct hud_name {
        char label[192], first[192], second[192];
        int budget;
        const struct nk_user_font *font;
        struct lut_hud_ink ink[2];
    };
    static struct hud_name names[12][2];
    struct hud_name *name=&names[index%12][primary];
    int budget=(int)(width*(primary?.35f:.28f))-28;
    const char *label=hud_card_name(index);
    if(name->budget!=budget||strcmp(name->label,label)){
        const struct nk_user_font *label_font=primary?title:regular;
        if(primary&&lut_text_width(title,label,(int)strlen(label))>budget)label_font=regular;
        snprintf(name->label,sizeof name->label,"%s",label);
        lut_hud_split_name(label,budget,label_font,name->first,sizeof name->first,name->second,sizeof name->second,1);
        name->font=label_font;
        name->ink[0]=lut_hud_text_ink(label_font,name->first);
        name->ink[1]=lut_hud_text_ink(label_font,name->second);
        name->budget=budget;
    }
    const struct nk_user_font *label_font=name->font;
    const struct nk_user_font *meta=small;
    char brand[96]="";
    struct lut_hud_ink brand_ink={0};
    if(index>0&&primary){
        snprintf(brand,sizeof brand,"%s",hud_group_label(hud_card_brand(index)));
        lut_label_fit(brand,sizeof brand,(int)rect.w-54,meta);
        brand_ink=lut_hud_text_ink(meta,brand);
    }
    /* Space the painted glyphs, including descenders and Chinese characters,
     * rather than placing two line boxes on top of each other. */
    float line_gap=primary?6.0f:4.0f,brand_gap=8.0f;
    float title_height=name->ink[0].height;
    if(name->ink[1].height)title_height+=line_gap+name->ink[1].height;
    float block_h=title_height+(brand_ink.height?brand_gap+brand_ink.height:0);
    float label_y=rect.y+(rect.h-block_h)*.5f;
    struct nk_color color=lut_hud_fade(primary?hud_text:hud_secondary,alpha);
    for(int row=0;row<2;row++){
        const char *part=row?name->second:name->first;
        if(!part[0])break;
        struct nk_rect title_box=nk_rect(rect.x+12,label_y-name->ink[row].top,rect.w-24,label_font->height);
        lut_hud_text(canvas,title_box,part,label_font,color);
        label_y+=name->ink[row].height+line_gap;
    }
    if(primary){
        if(brand_ink.height){
            int pulse=lut_hud_star_until>now&&lut_hud_star_index==index;
            int favorite=hud_card_favorite(index);
            float text_w=lut_text_width(meta,brand,(int)strlen(brand));
            float star_w=(favorite||pulse)?20.0f:0;
            float brand_x=rect.x+(rect.w-text_w+star_w)*.5f;
            float brand_y=label_y-line_gap+brand_gap;
            lut_hud_text(canvas,nk_rect(brand_x,brand_y-brand_ink.top,text_w,meta->height),brand,meta,
                         lut_hud_fade(hud_secondary,alpha));
            if(star_w){
                float remaining=pulse?(lut_hud_star_until-now)/120.0f:0.0f;
                lut_hud_star(canvas,brand_x-11,brand_y+brand_ink.height*.5f,6.0f+2.0f*remaining,
                             lut_hud_fade(hud_accent,favorite?alpha:alpha*remaining));
            }
        }
        if(hud_card_origin(index)){
            float x=rect.x+rect.w-21,y=rect.y+10;
            struct nk_color saved=lut_hud_fade(nk_rgb(128,216,176),alpha);
            nk_stroke_line(canvas,x,y+5,x+4,y+9,2,saved);
            nk_stroke_line(canvas,x+4,y+9,x+11,y+1,2,saved);
        }
    }
}
static void lut_hud_slim_card(struct nk_command_buffer *canvas,int index,float slot,
    float opacity,int position,long long now,const struct nk_user_font *title,
    const struct nk_user_font *regular,const struct nk_user_font *small) {
    float distance=slot<0?-slot:slot;
    if(distance>1.36f||index<0)return;
    int primary=position>=0;
    float w=width*(primary?.35f:.28f);
    float center=width*.5f+slot*width*.315f;
    float edge_opacity=distance<=1?1.0f:(1.36f-distance)/.36f;
    float alpha=opacity*edge_opacity;
    struct nk_rect rect=lut_hud_rect(nk_rect(center-w*.5f,HUD_SLIM_CARD_TOP,w,HUD_SLIM_CARD_HEIGHT));
    if(rect.x+rect.w<=0||rect.x>=width)return;

    struct hud_name {
        char label[192], fitted[192];
        int budget;
        const struct nk_user_font *font;
    };
    static struct hud_name names[12][2];
    struct hud_name *name=&names[index%12][primary];
    int budget=(int)rect.w-(primary?52:24);
    const char *label=hud_card_name(index);
    if(name->budget!=budget||strcmp(name->label,label)){
        const struct nk_user_font *label_font=primary?title:regular;
        if(primary&&lut_text_width(title,label,(int)strlen(label))>budget)label_font=regular;
        snprintf(name->label,sizeof name->label,"%s",label);
        snprintf(name->fitted,sizeof name->fitted,"%s",label);
        lut_label_fit(name->fitted,sizeof name->fitted,budget,label_font);
        name->font=label_font;
        name->budget=budget;
    }
    if(!primary){
        lut_hud_center_ink(canvas,rect,name->fitted,name->font,lut_hud_fade(hud_secondary,alpha));
        return;
    }
    nk_fill_rect(canvas,rect,12,lut_hud_pane(HUD_ALPHA_CENTER,alpha));
    nk_stroke_rect(canvas,rect,12,2,lut_hud_fade(hud_accent,alpha));
    lut_hud_center_ink(canvas,nk_rect(rect.x,rect.y+4,rect.w,31),name->fitted,name->font,
                       lut_hud_fade(hud_text,alpha));
    char meta[96], brand[64];
    snprintf(brand,sizeof brand,"%s",index?hud_group_label(hud_card_brand(index)):"");
    lut_label_fit(brand,sizeof brand,(int)rect.w-124,small);
    snprintf(meta,sizeof meta,"%s%s%02d / %d",brand,brand[0]?"   ":"",position,lut_hud_count-1);
    int pulse=lut_hud_star_until>now&&lut_hud_star_index==index;
    int favorite=index&&hud_card_favorite(index);
    float star_w=(favorite||pulse)?18.0f:0;
    float meta_w=lut_text_width(small,meta,(int)strlen(meta));
    float meta_x=center+(star_w-meta_w)*.5f;
    lut_hud_center_ink(canvas,nk_rect(meta_x,rect.y+36,meta_w,22),meta,small,
                       lut_hud_fade(hud_secondary,alpha));
    if(star_w){
        float remaining=pulse?(lut_hud_star_until-now)/120.0f:0.0f;
        lut_hud_star(canvas,meta_x-11,rect.y+47,5.0f+2.0f*remaining,
                     lut_hud_fade(hud_accent,favorite?alpha:alpha*remaining));
    }
    if(hud_card_origin(index)){
        float x=rect.x+rect.w-21,y=rect.y+11;
        struct nk_color saved=lut_hud_fade(nk_rgb(128,216,176),alpha);
        nk_stroke_line(canvas,x,y+5,x+4,y+9,2,saved);
        nk_stroke_line(canvas,x+4,y+9,x+11,y+1,2,saved);
    }
}
static void lut_hud_card(struct nk_command_buffer *canvas,int index,float slot,
    float opacity,int position,long long now,const struct nk_user_font *title,
    const struct nk_user_font *regular,const struct nk_user_font *small) {
    if(hud_theme()==NX_HUD_THEME_SLIM)
        lut_hud_slim_card(canvas,index,slot,opacity,position,now,title,regular,small);
    else
        lut_hud_wide_card(canvas,index,slot,opacity,position>=0,now,title,regular,small);
}
static void lut_hud_draw_cards(struct nk_command_buffer *canvas,long long now,float opacity,
    const struct nk_user_font *title,const struct nk_user_font *wrapped,
    const struct nk_user_font *small,int interactive) {
    if(!lut_hud_count)return;
    int slim=hud_theme()==NX_HUD_THEME_SLIM;
    float top=slim?HUD_SLIM_CARD_TOP:HUD_CARD_TOP,h=slim?HUD_SLIM_CARD_HEIGHT:HUD_CARD_HEIGHT;
    if(lut_hud_slide.duration&&lut_hud_slide_pos!=lut_hud_position())lut_hud_slide.duration=0;
    /* A tap selects before the frame is composed, so the card in the centre is
     * the look the user just picked and not the one underneath the finger. */
    if(interactive&&nk_input_is_mouse_released(&ctx->input,NK_BUTTON_LEFT)){
        /* Stable touch lanes prevent a moving card from turning one tap into
         * two selections. A swipe has already consumed the pointer release. */
        for(int side=-1;side<=1;side+=2){
            int slot=lut_hud_position()+side;
            struct nk_rect lane=lut_hud_rect(nk_rect(side<0?0:width*.68f,top,width*.32f,h));
            int card_hit=slot>=0&&slot<lut_hud_count&&nk_input_is_mouse_hovering_rect(&ctx->input,lane)&&
                nk_input_has_mouse_click_down_in_rect(&ctx->input,NK_BUTTON_LEFT,lane,0);
            struct nk_rect arrow=lut_hud_rect(nk_rect(width*.5f+side*93.0f-23,HUD_CARD_BOTTOM,46,32));
            int arrow_hit=!slim&&nk_input_is_mouse_hovering_rect(&ctx->input,arrow)&&
                nk_input_has_mouse_click_down_in_rect(&ctx->input,NK_BUTTON_LEFT,arrow,0);
            if(card_hit||arrow_hit){
                lut_hud_step(side);break;
            }
        }
    }
    int position=lut_hud_position();
    struct nk_rect clip=canvas->clip;
    struct nk_rect band=lut_hud_rect(nk_rect(NX_HUD_EDGE,top,width-2*NX_HUD_EDGE,h));
    /* Neighbour lanes end at the centre card's box, so a moving card is cut off
     * behind the selected one instead of ever painting over it. */
    const float centre_w=width*.35f;
    struct nk_rect left_lane=lut_hud_rect(nk_rect(NX_HUD_EDGE,top,
        width*.5f-centre_w*.5f-NX_HUD_EDGE,h));
    struct nk_rect right_lane=lut_hud_rect(nk_rect(width*.5f+centre_w*.5f,top,
        width*.5f-centre_w*.5f-NX_HUD_EDGE,h));
    if(lut_hud_group_slide.duration){
        /* Group switch: the old lanes leave and the new lanes arrive, while the
         * centre already shows the newly selected card from the first frame. */
        float t=(float)(now-lut_hud_group_slide.since)/lut_hud_group_slide.duration;
        t=NK_MIN(1.0f,t);
        for(int s=-1;s<=1;s+=2){
            int at=position+s;
            if(at<0||at>=lut_hud_count)continue;
            /* lut_hud_group_out already holds recipe ids, the new side a position. */
            int card;float slot,alpha;
            if(t<.5f){
                float k=t*2.0f,e=1.0f-(1.0f-k)*(1.0f-k)*(1.0f-k);
                card=lut_hud_group_out[s+1];
                slot=(float)s-lut_hud_group_dir*.30f*e;
                alpha=opacity*(1.0f-e);
            }else{
                float k=(t-.5f)*2.0f,e=1.0f-(1.0f-k)*(1.0f-k)*(1.0f-k);
                card=lut_hud_cards[at];
                slot=(float)s+lut_hud_group_dir*.30f*(1.0f-e);
                alpha=opacity*e;
            }
            if(card<0||card==lut_hud_cards[position])continue;
            nk_push_scissor(canvas,s<0?left_lane:right_lane);
            lut_hud_card(canvas,card,slot,alpha,-1,now,title,wrapped,small);
        }
    }else{
        /* Only the two neighbours take part: they replay the one step of travel
         * the strip would have made, so the old centre slides out and the card
         * beyond the edge follows it in. Everything else stays put. */
        float travel=lut_hud_slide.duration?1.0f-lut_hud_sample(&lut_hud_slide,
            NK_MAX(now,lut_hud_slide.since)):0.0f;
        int dir=lut_hud_slide_dir<0?-1:1;
        for(int s=-1;s<=1;s+=2){
            int index=position+s;
            if(index<0||index>=lut_hud_count)continue;
            float slot=(float)s+dir*travel;
            if((slot<0?-slot:slot)>1.36f)continue;
            nk_push_scissor(canvas,s<0?left_lane:right_lane);
            lut_hud_card(canvas,lut_hud_cards[index],slot,opacity,-1,now,title,wrapped,small);
        }
    }
    /* The selected card is composed last, at the exact middle of the 800 px
     * canvas: offset zero, no slide, maximum scale and the accent ring. */
    nk_push_scissor(canvas,band);
    lut_hud_card(canvas,lut_hud_cards[position],0.0f,opacity,position,now,title,wrapped,small);
    nk_push_scissor(canvas,clip);
    if(hud_alert_text()){
        char warning[sizeof status];
        snprintf(warning,sizeof warning,"%s",hud_alert_text());
        const struct nk_user_font *font=slim?small:panel_hint_font();
        lut_label_fit(warning,sizeof warning,width-2*NX_HUD_EDGE-16,font);
        struct nk_color color=lut_hud_fade(nk_rgb(255,205,154),opacity);
        if(slim){
            float warning_w=24+lut_text_width(small,warning,(int)strlen(warning));
            struct nk_rect toast=lut_hud_rect(nk_rect((width-warning_w)*.5f,HUD_SLIM_CARD_BOTTOM-14,warning_w,24));
            nk_fill_rect(canvas,toast,7,lut_hud_pane(235,opacity));
            lut_hud_center_ink(canvas,toast,warning,small,color);
        }else lut_hud_text(canvas,lut_hud_rect(nk_rect(NX_HUD_EDGE,HUD_CARD_BOTTOM+1,width-2*NX_HUD_EDGE,23)),
                          warning,font,color);
    }else if(!slim){
        char progress[32];
        int looks=lut_hud_count-1;
        snprintf(progress,sizeof progress,"%02d / %d",position,looks);
        const struct nk_user_font *meta=small;
        float mid=width*.5f,rail_w=width*.173f;
        struct nk_rect label=lut_hud_rect(nk_rect(mid-76,HUD_NAV_MID-13,152,22));
        lut_hud_text(canvas,label,progress,meta,lut_hud_fade(hud_text,opacity));
        for(int side=-1;side<=1;side+=2){
            struct nk_rect arrow=lut_hud_rect(nk_rect(mid+side*93-3.5f,HUD_NAV_MID-4,7,10));
            lut_hud_chevron(canvas,arrow,side,lut_hud_fade(hud_text,opacity));
        }
        struct nk_rect rail=lut_hud_rect(nk_rect(mid-rail_w*.5f,HUD_NAV_MID+10,rail_w,4));
        nk_fill_rect(canvas,rail,2,lut_hud_fade(nk_rgba(202,209,209,111),opacity));
        if(looks){
            /* The rail follows the selection, which changes on the same frame. */
            rail.w=position?NK_MAX(9.0f,rail.w*(float)position/looks):0.0f;
            nk_fill_rect(canvas,rail,2,lut_hud_fade(hud_accent,opacity));
        }
    }
}
/* The stock 图片向导 draws a colour ramp inside the temperature / tint /
 * saturation tracks so the user can see which direction the value moves. Only
 * those three fields have a meaningful ramp; brightness, contrast, shadow and
 * highlight stay a neutral rail with the zero mark. Returns 1 when it painted
 * the band, so the caller skips the plain rail. */
static int track_hue_band(int field,struct nk_command_buffer *canvas,struct nk_rect track) {
    struct nk_color left,right;
    if(field==4) {              /* 色调: green - magenta */
        left=nk_rgb(96,196,120);right=nk_rgb(206,112,196);
    } else if(field==3) {       /* 色温: amber - blue */
        left=nk_rgb(214,150,74);right=nk_rgb(96,150,224);
    } else if(field==2) {       /* 饱和度: grey - saturated red */
        left=nk_rgb(120,124,130);right=nk_rgb(226,74,74);
    } else return 0;
    /* Four solid slabs from the end colour to the neutral middle and back.
     * The CPU ramp is vertical and changes alpha only. Keep these short
     * horizontal colour ramps as solid slabs. */
    const struct nk_color mid=nk_rgb(150,154,162);
    const float w=track.w;
    nk_fill_rect(canvas,nk_rect(track.x,track.y+8,w*0.25f,12),0,left);
    nk_fill_rect(canvas,nk_rect(track.x+w*0.25f,track.y+8,w*0.25f,12),0,
                 nk_rgb((left.r+mid.r)/2,(left.g+mid.g)/2,(left.b+mid.b)/2));
    nk_fill_rect(canvas,nk_rect(track.x+w*0.5f,track.y+8,w*0.25f,12),0,
                 nk_rgb((right.r+mid.r)/2,(right.g+mid.g)/2,(right.b+mid.b)/2));
    nk_fill_rect(canvas,nk_rect(track.x+w*0.75f,track.y+8,w*0.25f,12),0,right);
    return 1;
}
static int lut_legacy_label_fit(char *text,int budget,int length,const struct nk_user_font *font) {
    if(!font||budget<=0||length<=0||length>=124)return 0;
    if(lut_text_width(font,text,length)<=budget)return 0;
    char candidate[128];
    memcpy(candidate,text,(size_t)length+1);
    for(int cut=length;cut>0;){
        cut--;
        while(cut>0&&((unsigned char)candidate[cut]&0xc0)==0x80)cut--;
        candidate[cut]='\xe2';candidate[cut+1]='\x80';candidate[cut+2]='\xa6';candidate[cut+3]=0;
        if(lut_text_width(font,candidate,cut+3)<=budget){
            memcpy(text,candidate,(size_t)cut+4);
            return 1;
        }
    }
    text[0]=0;
    return 1;
}
/* Split a UTF-8 label into up to two readable lines inside a wide HUD card,
 * keeping whole runes and preferring space boundaries before ellipsizing row 2. */
static void lut_hud_split_legacy_name(const char *src,int budget,const struct nk_user_font *font,
    char *line1,size_t line1_cap,char *line2,size_t line2_cap) {
    line1[0]=0;line2[0]=0;
    if(!src||!*src||!font||budget<=0)return;
    int len=(int)strlen(src);
    if(lut_text_width(font,src,len)<=budget){
        snprintf(line1,line1_cap,"%s",src);return;
    }
    int best=0,space_cut=0;
    for(int pos=0;pos<len;){
        int next=pos+1;
        while(next<len&&((unsigned char)src[next]&0xc0)==0x80)next++;
        if(lut_text_width(font,src,next)<=budget){
            best=next;
            if(src[next-1]==' ')space_cut=next;
        }else break;
        pos=next;
    }
    if(best<=0){
        /* Not even the first rune fits the budget. Copying one byte would leave
         * a truncated multi-byte UTF-8 lead byte on line 1; leave it empty and
         * let line 2 carry the whole label with the usual fitting. */
        snprintf(line2,line2_cap,"%s",src);
        lut_legacy_label_fit(line2,budget,(int)strlen(line2),font);
        return;
    }
    int cut=(space_cut>best/2)?space_cut:best;
    int copy1=cut<(int)line1_cap-1?cut:(int)line1_cap-1;
    /* When the buffer, not the budget, limits line 1, step back to a rune start
     * so the truncated tail is never half a character. */
    while(copy1>0&&((unsigned char)src[copy1]&0xc0)==0x80)copy1--;
    memcpy(line1,src,(size_t)copy1);line1[copy1]=0;
    while(copy1>0&&line1[copy1-1]==' ')line1[--copy1]=0;
    const char *rest=src+cut;
    while(*rest==' ')rest++;
    if(*rest){
        snprintf(line2,line2_cap,"%s",rest);
        lut_legacy_label_fit(line2,budget,(int)strlen(line2),font);
    }
}
/* The stock 图片向导 draws a colour ramp inside the temperature / tint /
 * saturation tracks so the user can see which direction the value moves. Only
 * those three fields have a meaningful ramp; brightness, contrast, shadow and
 * highlight stay a neutral rail with the zero mark. Returns 1 when it painted
 * the band, so the caller skips the plain rail. */
static int lut_drawer_button(struct nk_command_buffer *canvas,float x,float y,float w,float h,
                             const char *label,const struct nk_user_font *font,
                             struct nk_color bg,struct nk_color fg){
    struct nk_style_button old=ctx->style.button;
    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(bg);
    ctx->style.button.rounding=5;
    lut_hud_place(x,y,w,h);
    int hit=nk_button_label(ctx,"");
    ctx->style.button=old;
    lut_hud_center_ink(canvas,lut_hud_rect(nk_rect(x,y,w,h)),label,font,fg);
    return hit;
}
static void lut_mist_scale(struct nk_command_buffer *canvas,struct nk_rect track,float frac) {
    const struct nk_user_font *small=lut_hud_ui_font?&lut_hud_ui_font->handle:panel_hint_font();
    float left=track.x+8,span=track.w-16,y=track.y+33;
    struct nk_color accent=nk_rgb(106,200,252);
    nk_fill_rect(canvas,nk_rect(left,y-2,span,4),2,nk_rgb(82,99,116));
    if(frac>0)nk_fill_rect(canvas,nk_rect(left,y-2,span*frac,4),2,accent);
    for(int i=0;i<=10;i++){
        float x=left+span*i/10;
        const char *label=tex_mist_grade(i);
        float h=*label?14:8;
        nk_fill_rect(canvas,nk_rect(x-1,y-h/2,2,h),1,nk_rgb(175,194,208));
        if(*label)lut_hud_center_ink(canvas,nk_rect(x-28,track.y,56,22),label,small,
                                   i==(int)(frac*10+.5f)?accent:nk_rgb(205,215,225));
    }
    nk_fill_rect(canvas,nk_rect(left+span*frac-5,y-10,10,20),5,nk_rgb(248,250,252));
}
static void lut_drawer_shooting(struct nk_command_buffer *canvas,const struct nk_user_font *font){
    
    const struct nk_color white=nk_rgb(246,249,252),dim=nk_rgb(181,196,211),blue=nk_rgb(37,110,172);
    const struct nk_color clear=nk_rgba(0,0,0,0),control=nk_rgb(42,54,66);
    int page=drawer_page(lut_drawer_index());
    int slim=lut_carousel==NX_HUD_THEME_SLIM;
    const float edge=16,w=width-2*edge;
    nk_fill_rect(canvas,lut_hud_rect(nk_rect(edge,2,w,height-5)),9,nk_rgba(13,20,28,226));
    char name[192];
    snprintf(name,sizeof name,"%s",selected?recipes[selected].label:"原厂");
    lut_label_fit(name,sizeof name,208,font);
    lut_hud_center_ink(canvas,lut_hud_rect(nk_rect(edge+6,5,208,44)),name,font,dim);
    if(lut_drawer_button(canvas,edge+218,6,92,42,"重置",font,control,white))lut_hud_reset_tune();
    int tex_on=nx_tex_enabled(nx_ui_data_root());
    int tab_count=tex_on?4:2;
    if(!tex_on&&page>=2){lut_drawer_page(0);page=0;}
    float tab_w=tex_on?104.0f:214.0f,tab_step=tex_on?109.0f:220.0f;
    for(int tab=0;tab<tab_count;tab++){
        if(lut_drawer_button(canvas,width-edge-440+tab*tab_step,6,tab_w,42,drawer_tabs[tab],font,
                             tab==page?blue:clear,tab==page?white:dim)){
            lut_drawer_page(tab);
            page=tab;
        }
    }
    int first=lut_drawer_start[page],rows=lut_drawer_start[page+1]-first;
    float rh=(height-112.0f)/rows;
    for(int i=0;i<rows;i++){
        int f=lut_drawer_fields[first+i],focused=f==lut_field,enabled=lut_drawer_enabled(f);
        float y=53+i*rh,cy=y+rh*.5f;
        if(focused){
            nk_fill_rect(canvas,lut_hud_rect(nk_rect(edge+5,y+2,w-10,rh-4)),6,nk_rgb(26,51,74));
            nk_fill_rect(canvas,lut_hud_rect(nk_rect(edge+5,y+9,4,rh-18)),2,nk_rgb(83,192,255));
        }
        if(lut_drawer_button(canvas,edge+10,y+3,124,rh-6,hud_field_label(f),font,clear,
                             enabled?(focused?white:dim):nk_rgb(115,132,145))&&enabled){
            lut_field=f;lut_edit=dirty=1;
        }
        if(!enabled){
            lut_hud_center_ink(canvas,lut_hud_rect(nk_rect(164,y,596,rh)),"—",font,dim);
            continue;
        }
        if(f>=8&&f!=8+TEX_AMOUNT&&f!=8+TEX_CLARITY){
            int id=f-8,n=1+tex_max[id],value=tex_value(lut_fx,id);
            float cell=(width-182.0f)/n;
            for(int v=0;v<n;v++){
                char label[32];tex_format(label,sizeof label,id,v);
                if(lut_drawer_button(canvas,158+v*cell,cy-23,cell-7,46,label,font,
                                     value==v?blue:control,white)){
                    lut_field=f;lut_edit=dirty=1;
                    if(v!=value){lut_adjust(v-value);lut_hud_value_changed();}
                }
            }
            continue;
        }
        char value[32];hud_field_value_text(f,value,sizeof value);
        lut_hud_center_ink(canvas,lut_hud_rect(nk_rect(142,y,80,rh)),value,font,white);
        if(lut_drawer_button(canvas,228,cy-22,60,44,"−",font,control,white)){
            hud_field_adjust(f,-1);lut_hud_value_changed();dirty=1;
        }
        struct nk_rect track=lut_hud_rect(nk_rect(300,cy-22,width-410,44));
        float left=track.x+8,span=track.w-16,frac=hud_field_frac(f);
        if(f==8+TEX_AMOUNT)lut_mist_scale(canvas,track,frac);
        else {
            struct nk_rect rail=nk_rect(left,track.y+8,span,28);
            if(!track_hue_band(f,canvas,rail)){
                nk_fill_rect(canvas,nk_rect(left,track.y+20,span,4),2,nk_rgb(78,94,110));
                float zero=f==7?0:.5f;
                if(frac!=zero)nk_fill_rect(canvas,nk_rect(left+span*NK_MIN(zero,frac),track.y+20,
                        span*(NK_MAX(zero,frac)-NK_MIN(zero,frac)),4),2,nk_rgb(81,185,244));
            }
            nk_fill_rect(canvas,nk_rect(left+span*frac-4,track.y+10,8,24),4,white);
        }
        if(!lut_leave_dialog&&!lut_hud_leaving&&!queue.commit_requested&&!queue.close_requested&&
           nk_input_is_mouse_down(&ctx->input,NK_BUTTON_LEFT)&&
           nk_input_has_mouse_click_down_in_rect(&ctx->input,NK_BUTTON_LEFT,track,1)&&
           (nk_input_is_mouse_pressed(&ctx->input,NK_BUTTON_LEFT)||ctx->input.mouse.delta.x!=0)){
            float pos=(ctx->input.mouse.pos.x-left)/span;
            hud_field_set(f,NK_MAX(0.0f,NK_MIN(pos,1.0f)));
            if(hud_field_frac(f)!=frac)lut_hud_value_changed();
            dirty=1;
        }
        if(lut_drawer_button(canvas,width-92,cy-22,60,44,"+",font,control,white)){
            hud_field_adjust(f,1);lut_hud_value_changed();dirty=1;
        }
    }
    const char *footer[]={"MENU 返回","OK 保存",slim?"收起":"Fn 换页"};
    float cell=(w-20)/3;
    for(int i=0;i<3;i++){
        if(lut_drawer_button(canvas,edge+4+i*(cell+6),height-53,cell,46,footer[i],font,
                             i==1?blue:control,white)){
            if(i==0)lut_hud_toggle_drawer();
            else if(i==1)confirm_lut(1);
            else if(slim)lut_hud_toggle_peek();
            else lut_drawer_page((page+1)%tab_count);
        }
    }
}
static void draw_lut_hud(void) {
    /* Only a real submit/apply or non-preview job covers the HUD; background
     * RAM hot-preview (6) and shutter restore (7) keep cards visible and live. */
    if(queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7)){
        struct nk_style_item saved_bg=ctx->style.window.fixed_background;
        ctx->style.window.fixed_background=nk_style_item_color(nk_rgba(14,18,24,188));
        if(nk_begin(ctx,"LUT-applying",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)){
            nk_layout_row_dynamic(ctx,(float)height*0.45f,1);
            nk_label_colored(ctx,"正在处理",NK_TEXT_CENTERED,nk_rgb(226,235,247));
            nk_layout_row_dynamic(ctx,32,1);
            nk_label(ctx,busy_kind==5?nx_preview_label(lut_preview_shown):(selected?recipes[selected].label:"关闭 LUT"),NK_TEXT_CENTERED);
        }
        nk_end(ctx);
        ctx->style.window.fixed_background=saved_bg;
        nk_xlib_render(window,nk_rgba(0,0,0,0));nx_cpu_flush(display);return;
    }
    char line[160];
    const struct nk_user_font *hud_font=ctx->style.font;
    const struct nk_user_font *saved_font=hud_font;
    struct nk_style_button saved_button=ctx->style.button;
    struct nk_vec2 saved_padding=ctx->style.window.padding;
    struct nk_vec2 saved_group_padding=ctx->style.window.group_padding;
    ctx->style.window.padding=nk_vec2(0,0);
    ctx->style.window.group_padding=nk_vec2(0,0);
    const struct nk_user_font *hint_font=panel_hint_font();
    nk_style_set_font(ctx,hint_font);
    hud_font=ctx->style.font;
    ctx->style.button.rounding=0;ctx->style.button.border=0;
    ctx->style.button.padding=nk_vec2(4,1);
    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(28,34,44,148));
    ctx->style.button.active=nk_style_item_color(nk_rgba(35,111,188,210));
    ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(236,242,250);
    const float edge=(float)13;
    const float right=(float)width-edge;
    const struct nk_color pane=nk_rgba(14,18,24,140);
    const struct nk_color bar=nk_rgba(14,18,24,152);
    const struct nk_color card_idle=nk_rgba(16,20,27,138);
    const struct nk_color card_on=nk_rgba(24,52,86,170);
    const struct nk_color edge_line=nk_rgba(255,255,255,36);
    const struct nk_color accent=nk_rgba(56,182,255,255);
    const struct nk_color text_dim=nk_rgba(162,174,190,255);
    static int hud_last_cat=-1,hud_last_total=-1;
    static float hud_group_w=180.0f;
    static char hud_group_text[160];
    if(nk_begin(ctx,"NXHUD",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)){
        struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
        if(lut_leave_dialog)nk_widget_disable_begin(ctx);
        nk_layout_space_begin(ctx,NK_STATIC,(float)height,144);
        if(lut_hud_drawer) {
            lut_hud_y=0;
            lut_drawer_shooting(canvas,hint_font);
        } else {
            /* ---------------- state 1: official-style floating translucent HUD ---------------- */
            /* Top floating capsule (y 4..40): group picker on left, fixed-width actions on right. */
            struct nk_rect top_bar=nk_layout_space_rect_to_screen(ctx,nk_rect(edge,4,right-edge,36));
            nk_fill_rect(canvas,top_bar,10,pane);
            nk_stroke_rect(canvas,top_bar,10,1,edge_line);
            lut_hud_build_cards();
            int total=lut_hud_count;
            int group_items=total>0?total-1:0;
            snprintf(line,sizeof line,"分组: %s (%d) %s",lut_category_label(lut_category),group_items,
                     lut_hud_group_menu?"▲":"▼");
            if(hud_last_cat!=lut_category||hud_last_total!=group_items||strcmp(hud_group_text,line)){
                snprintf(hud_group_text,sizeof hud_group_text,"%s",line);
                hud_last_cat=lut_category;hud_last_total=group_items;
                hud_group_w=lut_text_width(hud_font,line,(int)strlen(line))+28;
                if(hud_group_w<180)hud_group_w=180;
                if(hud_group_w>310)hud_group_w=310;
            }
            {
                struct nk_style_button grp=ctx->style.button;
                if(lut_hud_group_menu){
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(35,111,188,215));
                    ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(255,255,255);
                }else{
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(32,39,49,170));
                    ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(236,242,250);
                }
                lut_place(edge+6,8,hud_group_w,28);
                if(nk_button_label(ctx,line)){
                    lut_hud_group_menu=!lut_hud_group_menu;
                    lut_hud_group_cursor=-1;
                    resize_panel();dirty=1;
                }
                ctx->style.button=grp;
            }
            if(selected>0){
            /* Fixed action slot widths eliminate top-bar geometry shift and damage churn
             * when preview toggles between 预览 开/关 and 同步中…. */
            const char *action_labels[3]={
                (child&&busy_kind==6)?"同步中…":nx_preview_label(lut_preview_shown),
                lut_favorite[selected]?"★ 已藏":"☆ 收藏",
                "关闭 LUT"
            };
            static const float action_w[3]={108.0f,92.0f,106.0f};
            float action_x[3],action_gap=8.0f;
            {
                float cursor=right-6;
                for(int i=2;i>=0;i--){
                    cursor-=action_w[i];
                    action_x[i]=cursor;
                    if(i)cursor-=action_gap;
                }
            }
            {
                struct nk_style_button pv_style=ctx->style.button;
                if(lut_preview_shown==NX_PREVIEW_ON){
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(28,126,86,215));
                    ctx->style.button.text_normal=nk_rgb(255,255,255);
                }else{
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(36,42,52,175));
                    ctx->style.button.text_normal=nk_rgb(220,228,238);
                }
                lut_place(action_x[0],8,action_w[0],28);
                if(nk_button_label(ctx,action_labels[0]))lut_toolbar_activate(1);
                ctx->style.button=pv_style;
            }
            {
                struct nk_style_button fv_style=ctx->style.button;
                if(selected&&lut_favorite[selected]){
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(56,182,255,34));
                    ctx->style.button.border=1;ctx->style.button.border_color=accent;
                    ctx->style.button.text_normal=nk_rgb(191,227,255);
                }
                lut_place(action_x[1],8,action_w[1],28);
                if(nk_button_label(ctx,action_labels[1]))lut_toggle_favorite();
                ctx->style.button=fv_style;
            }
            lut_place(action_x[2],8,action_w[2],28);
            {
                struct nk_style_button danger=ctx->style.button;
                ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(
                    selected?nk_rgba(132,46,46,205):nk_rgba(44,48,56,170));
                ctx->style.button.text_normal=nk_rgb(245,248,252);
                if(nk_button_label(ctx,action_labels[2]))lut_toolbar_activate(0);
                ctx->style.button=danger;
            }
            }
            if(lut_hud_group_menu){
                /* Expanded 344 px translucent group grid supporting >20 groups cleanly
                 * with candidate-confirm focus semantics (move cursor vs applied). */
                float gbox_h=(float)height-106.0f;
                struct nk_rect gbox=nk_layout_space_rect_to_screen(ctx,nk_rect(edge,46,right-edge,gbox_h));
                nk_fill_rect(canvas,gbox,10,nk_rgba(14,18,24,180));
                nk_stroke_rect(canvas,gbox,10,1,nk_rgba(56,182,255,180));
                int groups[NX_LUT_CATEGORY_COUNT],ng=0,applied_pos=0;
                for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)if(lut_category_available(g))groups[ng++]=g;
                for(int j=0;j<ng;j++)if(groups[j]==lut_category){applied_pos=j;break;}
                if(lut_hud_group_cursor<0||lut_hud_group_cursor>=ng)lut_hud_group_cursor=applied_pos;
                const int cols=4,per_page=28;
                int page=ng>per_page?(lut_hud_group_cursor/per_page):0;
                int start_idx=page*per_page;
                int shown=NK_MIN(per_page,ng-start_idx);
                int rows=(shown+cols-1)/cols;
                if(rows<1)rows=1;
                float ggap=8.0f,gpad=10.0f,rgap=rows>5?4.0f:6.0f;
                float gw=((right-edge)-2*gpad-(cols-1)*ggap)/cols;
                float gh=NK_MIN(40.0f,(gbox_h-2*gpad-(rows-1)*rgap)/(float)rows);
                if(gh<26.0f)gh=26.0f;
                nk_style_set_font(ctx,rows<=5?saved_font:hint_font);
                for(int j=0;j<shown;j++){
                    int idx=start_idx+j;
                    int r=j/cols,c=j%cols;
                    float gx=edge+gpad+c*(gw+ggap),gy=54.0f+r*(gh+rgap);
                    lut_place(gx,gy,gw,gh);
                    struct nk_style_button cell=ctx->style.button;
                    int is_cursor=(idx==lut_hud_group_cursor);
                    int is_applied=(groups[idx]==lut_category);
                    if(is_cursor){
                        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(35,111,188,228));
                        ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(255,255,255);
                        nk_stroke_rect(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(gx-1,gy-1,gw+2,gh+2)),4,2,nk_rgba(245,248,252,240));
                    }else if(is_applied){
                        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(35,111,188,96));
                        ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(220,238,255);
                        nk_stroke_rect(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(gx,gy,gw,gh)),4,1,accent);
                    }else{
                        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(28,34,44,160));
                        ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(226,234,244);
                        nk_stroke_rect(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(gx,gy,gw,gh)),4,1,nk_rgba(255,255,255,20));
                    }
                    snprintf(line,sizeof line,"%s",lut_category_label(groups[idx]));
                    if(nk_button_label(ctx,line)){
                        lut_set_category(groups[idx]);lut_hud_scroll=0;
                        lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();lut_hud_schedule_preview();dirty=1;
                    }
                    ctx->style.button=cell;
                }
                nk_style_set_font(ctx,hint_font);
            }else{
                /* Three 250x114 single-layer translucent cards directly over transparent ground. */
                lut_hud_follow();
                for(int slot=0;slot<NX_HUD_CARDS&&lut_hud_scroll+slot<total;slot++){
                    int index=lut_hud_cards[lut_hud_scroll+slot];
                    float cx=edge+slot*(NX_HUD_CARD_W+NX_HUD_CARD_GAP),cy=52.0f;
                    struct nk_rect card=nk_layout_space_rect_to_screen(ctx,nk_rect(cx,cy,NX_HUD_CARD_W,NX_HUD_CARD_H));
                    int active=selected==index;
                    int saved_now=lut_origin_selected==index;
                    nk_fill_rect(canvas,card,8,active?card_on:card_idle);
                    nk_fill_rect(canvas,nk_rect(card.x+10,card.y+1,card.w-20,1),0,nk_rgba(255,255,255,24));
                    if(active){
                        /* The stock guide marks the chosen card with a white outer
                         * frame around a cyan inner frame; keeping both rings is
                         * what makes the selection readable over a bright scene. */
                        nk_stroke_rect(canvas,card,8,3,nk_rgba(245,248,252,255));
                        nk_stroke_rect(canvas,nk_rect(card.x+4,card.y+4,card.w-8,card.h-8),6,2,accent);
                    }else{
                        nk_stroke_rect(canvas,card,8,1,edge_line);
                    }
                    if(saved_now){
                        /* Font-independent active-shot dot badge in the upper-right corner. */
                        struct nk_rect dot=nk_layout_space_rect_to_screen(ctx,nk_rect(cx+NX_HUD_CARD_W-22,cy+10,10,10));
                        nk_fill_rect(canvas,dot,5,nk_rgb(104,224,158));
                        nk_fill_rect(canvas,nk_rect(dot.x+3,dot.y+3,4,4),2,nk_rgb(245,252,248));
                    }
                    if(!lut_hud_name_valid[index]||strcmp(lut_hud_name_key[index],recipes[index].key)){
                        snprintf(line,sizeof line,"%s",recipes[index].label);
                        nk_style_set_font(ctx,saved_font);
                        lut_hud_split_legacy_name(line,NX_HUD_CARD_W-28,ctx->style.font,
                                           lut_hud_name1[index],sizeof lut_hud_name1[index],
                                           lut_hud_name2[index],sizeof lut_hud_name2[index]);
                        snprintf(lut_hud_name_key[index],sizeof lut_hud_name_key[index],"%s",recipes[index].key);
                        lut_hud_name_valid[index]=1;
                    }
                    nk_style_set_font(ctx,saved_font);
                    struct nk_color title=active?nk_rgb(255,255,255):nk_rgb(232,238,246);
                    if(lut_hud_name2[index][0]){
                        lut_place(cx+14,cy+14,NX_HUD_CARD_W-28,32);
                        nk_label_colored(ctx,lut_hud_name1[index],NK_TEXT_CENTERED,title);
                        lut_place(cx+14,cy+48,NX_HUD_CARD_W-28,32);
                        nk_label_colored(ctx,lut_hud_name2[index],NK_TEXT_CENTERED,title);
                    }else{
                        lut_place(cx+14,cy+30,NX_HUD_CARD_W-28,34);
                        nk_label_colored(ctx,lut_hud_name1[index],NK_TEXT_CENTERED,title);
                    }
                    nk_style_set_font(ctx,hint_font);
                    const char *fav_dot=lut_favorite[index]?"★ ":"";
                    const char *saved_tag=saved_now?" · 已用":"";
                    if(index==0)snprintf(line,sizeof line,"原厂直出%s",saved_tag);
                    else if(active)snprintf(line,sizeof line,"%s%s · %d%%%s%s",fav_dot,
                            lut_category_label(lut_brand[index]),lut_strength,
                            lut_current_dirty()?"*":"",saved_tag);
                    else snprintf(line,sizeof line,"%s%s%s",fav_dot,lut_category_label(lut_brand[index]),saved_tag);
                    lut_place(cx+10,cy+NX_HUD_CARD_H-32,NX_HUD_CARD_W-20,24);
                    nk_label_colored(ctx,line,NK_TEXT_CENTERED,active?accent:text_dim);
                    if(nk_input_has_mouse_click_down_in_rect(&ctx->input,NK_BUTTON_LEFT,card,1)&&
                       (!child||busy_kind==6||busy_kind==7)&&!queue.commit_requested&&!queue.close_requested){
                        if(index!=selected)choose(index);
                        lut_hud_schedule_preview();
                        dirty=1;
                    }
                }
                if(!total){lut_place(edge,96,right-edge,24);nk_label_colored(ctx,"暂无风格",NK_TEXT_CENTERED,text_dim);}
            }
            float foot_y=(float)height-50.0f;
            struct nk_rect foot_bg=nk_layout_space_rect_to_screen(ctx,nk_rect(edge,foot_y,right-edge,46));
            nk_fill_rect(canvas,foot_bg,8,bar);
            nk_stroke_rect(canvas,foot_bg,8,1,edge_line);
            int cells=lut_hud_group_menu?3:4;
            float cell_w=((right-edge)-(cells-1)*2)/cells;
            int can_tune=(selected>0&&lut_in_group(selected));
            const char *foot_labels[]={
                lut_hud_group_menu?"[MENU] 返回卡片":"[MENU] 返回",
                lut_hud_group_menu?"[OK] 确认分组":"[OK] 应用保存",
                lut_hud_group_menu?"[▲▼◀▶] 选分组":(can_tune?"[Fn] 微调":""),
                "MOD 菜单"
            };
            for(int cell=0;cell<cells;cell++){
                if(!foot_labels[cell][0])continue;
                float cxp=edge+cell*(cell_w+2);
                if(cell)nk_fill_rect(canvas,nk_layout_space_rect_to_screen(
                    ctx,nk_rect(cxp-1,foot_y+8,1,30)),0,nk_rgba(120,132,148,110));
                lut_place(cxp+2,foot_y+1,cell_w-4,44);
                struct nk_style_button foot=ctx->style.button;
                ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(0,0,0,0));
                ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=
                    (!lut_hud_group_menu&&cell==2&&!can_tune)?text_dim:nk_rgb(236,242,250);
                int hit=nk_button_label(ctx,foot_labels[cell]);
                ctx->style.button=foot;
                if(hit){
                    if(lut_hud_group_menu){
                        int groups[NX_LUT_CATEGORY_COUNT],ng=0;
                        for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)if(lut_category_available(g))groups[ng++]=g;
                        if(cell==1&&lut_hud_group_cursor>=0&&lut_hud_group_cursor<ng){
                            int before=selected;
                            int changed=groups[lut_hud_group_cursor]!=lut_category;
                            lut_set_category(groups[lut_hud_group_cursor]);lut_hud_scroll=0;
                            lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();
                            if(changed||selected!=before)lut_hud_schedule_preview();
                        }else if(cell!=2){
                            lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();
                        }
                        dirty=1;
                    }else if(cell==0)lut_toolbar_activate(2);
                    else if(cell==1)lut_toolbar_activate(3);
                    else if(cell==3)lut_toolbar_activate(4);
                    else if(selected>0&&lut_in_group(selected)){lut_hud_group_menu=0;lut_hud_toggle_drawer();}
                }
            }
        }
        nk_layout_space_end(ctx);
        if(lut_leave_dialog)nk_widget_disable_end(ctx);
    }
    nk_end(ctx);
    if(lut_leave_dialog){
        struct nk_style_item saved_bg=ctx->style.window.fixed_background;
        ctx->style.window.fixed_background=nk_style_item_color(nk_rgba(18,22,30,228));
        if(nk_begin(ctx,"LUT-save-question",nk_rect(90,50,620,120),NK_WINDOW_NO_SCROLLBAR)){
            nk_layout_row_dynamic(ctx,34,1);nk_label(ctx,"保存当前 LUT 调整？",NK_TEXT_LEFT);
            nk_layout_row_dynamic(ctx,40,3);
            const char *choices[]={"保存并退出","放弃修改","继续编辑"};
            for(int i=0;i<3;i++)if(lut_button(choices[i],lut_leave_option==i)){lut_leave_pick(i);break;}
        }nk_end(ctx);
        ctx->style.window.fixed_background=saved_bg;
    }
    ctx->style.button=saved_button;
    nk_style_set_font(ctx,saved_font);
    ctx->style.window.padding=saved_padding;
    ctx->style.window.group_padding=saved_group_padding;
    /* The HUD is the translucent surface: clear to premultiplied transparent
     * so every damage box drops the old frame instead of stacking another
     * layer of blended black on it. */
    nk_xlib_render(window,nk_rgba(0,0,0,0));nx_cpu_flush(display);
}
/* SRW bake pages run in the SLIM theme with a 160 px HUD strip.  These two
 * compact layouts own only the playback host; the live shooting HUD above
 * keeps its own geometry.  Every touch target is at least 44 px tall. */
static void lut_srw_hud_drawer(struct nk_command_buffer *canvas,
                               const struct nk_user_font *font,float vh,int interact){
    const struct nk_color white=nk_rgb(246,249,252),dim=nk_rgb(191,204,217);
    const struct nk_color control=nk_rgb(42,54,66),blue=nk_rgb(37,110,172);
    const float edge=(float)NX_HUD_EDGE,right=(float)width-edge;
    nk_fill_rect(canvas,lut_hud_rect(nk_rect(edge,2.0f,right-edge,vh-5.0f)),9,nk_rgba(13,20,28,226));
    int f=hud_field_get();
    int page=drawer_page(develop_index(f));
    int tex_on=nx_tex_enabled(nx_ui_data_root());
    static const unsigned char srw_tabs_all[]={0,1,2,3,4};
    static const unsigned char srw_tabs_clean[]={0,1,4};
    const unsigned char *vis_tabs=tex_on?srw_tabs_all:srw_tabs_clean;
    int pages=hud_host()->drawer_tabs;
    if(!tex_on&&pages>3)pages=3;
    if(pages<1)pages=1;
    if(pages>5)pages=5;
    if(!tex_on&&(page==2||page==3)){
        int nf=develop_fields[lut_drawer_start[0]];
        if(interact){hud_field_select(nf);dirty=1;}
        f=nf;page=0;
    }
    /* Top row: visible page tabs plus reset, each >= 44 px tall. */
    const float top_y=5.0f,top_h=44.0f,gap=6.0f,reset_w=72.0f;
    float reset_x=right-4.0f-reset_w;
    float tabs_left=edge+4.0f,tabs_right=reset_x-8.0f;
    float tab_w=(tabs_right-tabs_left-gap*(pages-1))/pages;
    for(int i=0;i<pages;i++){
        int tab=vis_tabs[i];
        float tx=tabs_left+i*(tab_w+gap);
        if(lut_drawer_button(canvas,tx,top_y,tab_w,top_h,drawer_tabs[tab],font,
                             tab==page?blue:control,tab==page?white:dim)&&tab!=page){
            if(interact){
                int nf=-1;
                for(int k=lut_drawer_start[tab];k<lut_drawer_start[tab+1];k++){
                    int cand=develop_fields[k];
                    if(hud_field_supported(cand)){nf=cand;break;}
                }
                if(nf<0)nf=develop_fields[lut_drawer_start[tab]];
                if(nf>=0){hud_field_select(nf);dirty=1;}
            }
        }
    }
    if(lut_drawer_button(canvas,reset_x,top_y,reset_w,top_h,"重置",font,control,white)){
        if(interact){hud_reset_tune();dirty=1;}
    }
    /* Single current-field row: name + value on the left, control on the right. */
    const float mid_y=54.0f,mid_h=46.0f,cap_w=220.0f;
    const float ctrl_x=edge+4.0f+cap_w+6.0f,ctrl_w=right-4.0f-ctrl_x;
    char name[64],val[48];
    snprintf(name,sizeof name,"%s",hud_field_label(f));
    hud_field_value_text(f,val,sizeof val);
    lut_label_fit(name,sizeof name,116,font);
    lut_label_fit(val,sizeof val,100,font);
    lut_hud_center_ink(canvas,lut_hud_rect(nk_rect(edge+4.0f,mid_y,116.0f,mid_h)),name,font,dim);
    lut_hud_center_ink(canvas,lut_hud_rect(nk_rect(edge+120.0f,mid_y,100.0f,mid_h)),val,font,white);
    int enabled=hud_field_supported(f);
    if(!enabled){
        lut_hud_center_ink(canvas,lut_hud_rect(nk_rect(ctrl_x,mid_y,ctrl_w,mid_h)),"—",font,dim);
    }else if(f==8||f==9){
        /* Original-compare and crop rows stay directly actionable. */
        const char *action=f==8?(hud_field_frac(f)>0.5f?"切回效果":"看原图"):"切换比例";
        if(lut_drawer_button(canvas,ctrl_x,mid_y,ctrl_w,mid_h,action,font,control,white)){
            if(interact){hud_field_adjust(f,1);dirty=1;}
        }
    }else if(f>=10&&f!=10+TEX_AMOUNT&&f!=10+TEX_CLARITY){
        int id=f-10,n=1+tex_max[id];
        int value=(int)(hud_field_frac(f)*tex_max[id]+0.5f);
        if(value<0)value=0;
        if(value>tex_max[id])value=tex_max[id];
        const float dgap=3.0f;
        float cw=(ctrl_w-dgap*(n-1))/n;
        if(cw>=44.0f){
            for(int v=0;v<n;v++){
                char opts[24];
                tex_format(opts,sizeof opts,id,v);
                if(lut_drawer_button(canvas,ctrl_x+v*(cw+dgap),mid_y,cw,mid_h,opts,font,
                                     v==value?blue:control,v==value?white:dim)){
                    if(interact&&v!=value){hud_field_adjust(f,v-value);dirty=1;}
                }
            }
        }else{
            /* More stops than fit a row: keep a full-height stepped slider. */
            float frac=hud_field_frac(f);
            struct nk_rect track=lut_hud_rect(nk_rect(ctrl_x,mid_y,ctrl_w,mid_h));
            float left=track.x+8.0f,span=track.w-16.0f;
            nk_fill_rect(canvas,nk_rect(left,track.y+21,span,4),2,nk_rgb(78,94,110));
            if(frac>0.0f)nk_fill_rect(canvas,nk_rect(left,track.y+21,span*frac,4),2,
                                      nk_rgb(81,185,244));
            nk_fill_rect(canvas,nk_rect(left+span*frac-5,track.y+11,10,24),5,white);
            int down=nk_input_is_mouse_down(&ctx->input,NK_BUTTON_LEFT);
            if(interact&&down&&nk_input_has_mouse_click_down_in_rect(&ctx->input,
               NK_BUTTON_LEFT,track,1)){
                float pos=(ctx->input.mouse.pos.x-left)/span;
                if(pos<0.0f)pos=0.0f;
                if(pos>1.0f)pos=1.0f;
                hud_field_set(f,pos);
                if(hud_field_frac(f)!=frac)hud_value_changed();
                dirty=1;
            }
        }
    }else{
        /* Click/drag slider with a full 46 px hit height. */
        float frac=hud_field_frac(f);
        struct nk_rect track=lut_hud_rect(nk_rect(ctrl_x,mid_y,ctrl_w,mid_h));
        float left=track.x+8.0f,span=track.w-16.0f;
        if(f==10+TEX_AMOUNT)lut_mist_scale(canvas,track,frac);
        else {
            struct nk_rect rail=nk_rect(left,track.y+9.0f,span,28.0f);
            if(!track_hue_band(f,canvas,rail)){
                float zero=(f<7||f==10+TEX_CLARITY)?0.5f:0.0f;
                nk_fill_rect(canvas,nk_rect(left,track.y+21,span,4),2,nk_rgb(78,94,110));
                if(frac!=zero)nk_fill_rect(canvas,nk_rect(left+span*NK_MIN(zero,frac),track.y+21,
                    span*(NK_MAX(zero,frac)-NK_MIN(zero,frac)),4),2,nk_rgb(81,185,244));
            }
            nk_fill_rect(canvas,nk_rect(left+span*frac-5.0f,track.y+11,10,24),5,white);
        }
        int down=nk_input_is_mouse_down(&ctx->input,NK_BUTTON_LEFT);
        if(interact&&down&&nk_input_has_mouse_click_down_in_rect(&ctx->input,
           NK_BUTTON_LEFT,track,1)){
            float pos=(ctx->input.mouse.pos.x-left)/span;
            if(pos<0.0f)pos=0.0f;
            if(pos>1.0f)pos=1.0f;
            hud_field_set(f,pos);
            if(hud_field_frac(f)!=frac)hud_value_changed();
            dirty=1;
        }
    }
    /* Bottom row: cross-page previous/next field and done, each >= 44 px. */
    const float bot_y=vh-52.0f,bot_h=46.0f;
    const char *labels[3]={"▲ 上项","▼ 下项","完成"};
    float bw=(right-edge-8.0f-2*6.0f)/3.0f;
    for(int i=0;i<3;i++){
        if(lut_drawer_button(canvas,edge+4.0f+i*(bw+6.0f),bot_y,bw,bot_h,labels[i],font,
                             i==2?blue:control,white)){
            if(interact){
                if(i==0)srwui_hud_walk_field(-1);
                else if(i==1)srwui_hud_walk_field(1);
                else hud_drawer_confirm();
                dirty=1;
            }
        }
    }
}
static void lut_srw_hud_strip(struct nk_command_buffer *canvas,
                              const struct nk_user_font *font,
                              const struct nk_user_font *title,
                              float vh,float opacity,int interact){
    const struct nk_color white=lut_hud_fade(nk_rgb(246,249,252),opacity);
    const struct nk_color control=lut_hud_fade(nk_rgb(42,54,66),opacity);
    const struct nk_color blue=lut_hud_fade(nk_rgb(37,110,172),opacity);
    const struct nk_color pane=lut_hud_pane(HUD_ALPHA_TOP,opacity);
    const float edge=(float)NX_HUD_EDGE,right=(float)width-edge;
    if(lut_hud_group_menu){
        nk_fill_rect(canvas,lut_hud_rect(nk_rect(0,0,(float)width,vh)),0,
                     lut_hud_pane(235,opacity));
        int ng=hud_group_count();
        if(ng>NX_LUT_CATEGORY_COUNT)ng=NX_LUT_CATEGORY_COUNT;
        if(ng<0)ng=0;
        const int cols=4;
        const float footer_h=46.0f,footer_y=vh-52.0f;
        float top=8.0f,bottom=footer_y-8.0f,avail=bottom-top,gap=8.0f,rgap=6.0f;
        int max_rows=(int)((avail+rgap)/(44.0f+rgap));
        if(max_rows<1)max_rows=1;
        int per_page=cols*max_rows;
        int applied_pos=0;
        int groups[NX_LUT_CATEGORY_COUNT];
        for(int j=0;j<ng;j++)groups[j]=hud_group_at(j);
        for(int j=0;j<ng;j++)if(groups[j]==hud_current_group()){applied_pos=j;break;}
        if(lut_hud_group_cursor<0||lut_hud_group_cursor>=ng)lut_hud_group_cursor=applied_pos;
        int page_idx=ng>per_page?lut_hud_group_cursor/per_page:0;
        int start=page_idx*per_page;
        int shown=NK_MIN(per_page,ng-start);
        if(shown<0)shown=0;
        int rows=(shown+cols-1)/cols;
        if(rows<1)rows=1;
        float gw=(right-edge-2.0f*gap-(cols-1)*gap)/cols;
        float gh=(avail-(rows-1)*rgap)/rows;
        if(gh>64.0f)gh=64.0f;
        if(gh<44.0f)gh=44.0f;
        float total_h=rows*gh+(rows-1)*rgap;
        float gy=top+NK_MAX(0.0f,(avail-total_h)*0.5f);
        for(int j=0;j<shown;j++){
            int idx=start+j,r=j/cols,c=j%cols;
            float gx=edge+gap+c*(gw+gap),yy=gy+r*(gh+rgap);
            int is_cursor=idx==lut_hud_group_cursor;
            int is_applied=groups[idx]==hud_current_group();
            char gl[64];
            snprintf(gl,sizeof gl,"%s",hud_group_label(groups[idx]));
            lut_label_fit(gl,sizeof gl,(int)gw-16,font);
            struct nk_color bg=is_cursor?blue:
                (is_applied?lut_hud_fade(nk_rgb(26,51,74),opacity):control);
            if(lut_drawer_button(canvas,gx,yy,gw,gh,gl,font,bg,white)){
                if(interact){
                    hud_group_pick(groups[idx],idx<applied_pos?-1:1);
                    lut_hud_group_menu=0;lut_hud_group_cursor=-1;
                    resize_panel();dirty=1;
                }
            }
        }
        float bw=(right-edge-8.0f-6.0f)/2.0f;
        if (ng>per_page) {
            bw-=82.0f;
            char page_label[40];
            snprintf(page_label,sizeof page_label,"翻页 %d/%d",page_idx+1,(ng+per_page-1)/per_page);
            if (lut_drawer_button(canvas,edge+10.0f+bw,footer_y,158.0f,footer_h,page_label,font,control,white) && interact) {
                lut_hud_group_cursor=start+per_page<ng?start+per_page:0;
                dirty=1;
            }
        }
        if(lut_drawer_button(canvas,edge+4.0f,footer_y,bw,footer_h,"MENU 返回",font,control,white)){
            if(interact){
                lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();dirty=1;
            }
        }
        float ok_x=right-4.0f-bw;
        if(lut_drawer_button(canvas,ok_x,footer_y,right-4.0f-ok_x,footer_h,"OK 确认",font,blue,white)){
            if(interact){
                if(ng>0&&lut_hud_group_cursor>=0&&lut_hud_group_cursor<ng){
                    int group=groups[lut_hud_group_cursor];
                    hud_group_pick(group,lut_hud_group_cursor<applied_pos?-1:1);
                }
                lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();dirty=1;
            }
        }
        return;
    }
    /* Card strip: 44 px group/compare chips, a card row, and three 46 px
     * footer actions that never overlap. */
    lut_hud_build_cards();
    const float top_y=4.0f,top_h=44.0f,card_y=52.0f,card_h=vh-108.0f;
    if(interact&&card_h>=44.0f&&nk_input_is_mouse_released(&ctx->input,NK_BUTTON_LEFT)){
        int pos=lut_hud_position();
        for(int side=-1;side<=1;side+=2){
            int slot=pos+side;
            struct nk_rect lane=lut_hud_rect(nk_rect(side<0?0.0f:(float)width*.68f,
                                                      card_y,(float)width*.32f,card_h));
            if(slot>=0&&slot<lut_hud_count&&
               nk_input_is_mouse_hovering_rect(&ctx->input,lane)&&
               nk_input_has_mouse_click_down_in_rect(&ctx->input,NK_BUTTON_LEFT,lane,0)){
                lut_hud_step(side);break;
            }
        }
    }
    int total=lut_hud_count;
    int position=lut_hud_position();
    const float action_w=106.0f;
    float group_w=right-edge-action_w-8.0f;
    char gtext[96];
    snprintf(gtext,sizeof gtext,"%s (%d) ▼",hud_group_label(hud_current_group()),
             total?total-1:0);
    lut_label_fit(gtext,sizeof gtext,(int)group_w-20,font);
    if(lut_drawer_button(canvas,edge,top_y,group_w,top_h,gtext,font,pane,white)){
        if(interact){lut_hud_group_menu=1;lut_hud_group_cursor=-1;resize_panel();dirty=1;}
    }
    if(lut_drawer_button(canvas,right-action_w,top_y,action_w,top_h,hud_off_label(),
                         font,control,white)){
        if(interact)hud_toolbar_action(0);
    }
    if(total>0){
        for(int side=-1;side<=1;side+=2){
            int at=position+side;
            if(at<0||at>=total)continue;
            int card=lut_hud_cards[at];
            float w=(float)width*.28f,cx=(float)width*.5f+side*width*.315f;
            struct nk_rect r=lut_hud_rect(nk_rect(cx-w*.5f,card_y,w,card_h));
            char nm[128];
            snprintf(nm,sizeof nm,"%s",hud_card_name(card));
            lut_label_fit(nm,sizeof nm,(int)w-20,font);
            lut_hud_center_ink(canvas,r,nm,font,lut_hud_fade(hud_secondary,opacity));
        }
        if(position>=0&&position<total){
            int card=lut_hud_cards[position];
            float w=(float)width*.35f;
            struct nk_rect rect=lut_hud_rect(nk_rect((float)width*.5f-w*.5f,card_y,w,card_h));
            nk_fill_rect(canvas,rect,10,lut_hud_pane(HUD_ALPHA_CENTER,opacity));
            nk_stroke_rect(canvas,rect,10,2,lut_hud_fade(hud_accent,opacity));
            char nm[192];
            snprintf(nm,sizeof nm,"%s",hud_card_name(card));
            const struct nk_user_font *nf=title?title:font;
            if(lut_text_width(nf,nm,(int)strlen(nm))>(int)rect.w-24)nf=font;
            lut_label_fit(nm,sizeof nm,(int)rect.w-24,nf);
            float sig_h=NK_MIN(27.0f,card_h*.52f);
            float meta_h=NK_MAX(18.0f,card_h-sig_h-2.0f);
            lut_hud_center_ink(canvas,nk_rect(rect.x,rect.y+1.0f,rect.w,sig_h),nm,nf,
                               lut_hud_fade(hud_text,opacity));
            char brand[64],meta[96];
            snprintf(brand,sizeof brand,"%s",card?hud_group_label(hud_card_brand(card)):"");
            snprintf(meta,sizeof meta,"%s%s%02d / %d",brand,brand[0]?"   ":"",position,total-1);
            lut_label_fit(meta,sizeof meta,(int)rect.w-24,font);
            lut_hud_center_ink(canvas,nk_rect(rect.x,rect.y+1.0f+sig_h,rect.w,meta_h),meta,font,
                               lut_hud_fade(hud_secondary,opacity));
        }
    }
    const float bot_y=vh-52.0f,bot_h=46.0f;
    int can_tune=hud_can_tune();
    const char *labels[3]={hud_menu_label(0),hud_ok_label(0),hud_fn_label(0,can_tune)};
    float bw=(right-edge-8.0f-2*6.0f)/3.0f;
    for(int i=0;i<3;i++){
        if(!labels[i]||!labels[i][0])continue;
        if(lut_drawer_button(canvas,edge+4.0f+i*(bw+6.0f),bot_y,bw,bot_h,labels[i],font,
                             i==1?blue:control,white)){
            if(interact){
                if(i==0)hud_close_action();
                else if(i==1)hud_confirm();
                else if(can_tune){lut_hud_group_menu=0;lut_hud_toggle_drawer();}
            }
        }
    }
}
static void draw_lut_hud_carousel(void) {
    long long probe_preset = nx_cpu_timing ? nx_cpu_us() : 0, probe_begin = 0, probe_gradient = 0,
              probe_toolbar = 0, probe_cards = 0, probe_footer = 0, probe_tail = 0;
    int probe_commands = 0;
    /* Only a real submit/apply or non-preview job covers the HUD; background
     * RAM hot-preview (6) and shutter restore (7) keep cards visible and live. */
    if(!lut_hud_leaving&&(queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7))){
        struct nk_style_item saved_bg=ctx->style.window.fixed_background;
        ctx->style.window.fixed_background=nk_style_item_color(nk_rgba(14,18,24,188));
        if(nk_begin(ctx,"LUT-applying",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)){
            nk_layout_row_dynamic(ctx,(float)height*0.45f,1);
            nk_label_colored(ctx,"正在处理",NK_TEXT_CENTERED,nk_rgb(226,235,247));
            nk_layout_row_dynamic(ctx,32,1);
            nk_label(ctx,busy_kind==5?nx_preview_label(lut_preview_shown):(hud_selected()?hud_card_full_name(hud_selected()):"关闭 LUT"),NK_TEXT_CENTERED);
        }
        nk_end(ctx);
        ctx->style.window.fixed_background=saved_bg;
        nk_xlib_render(window,nk_rgba(0,0,0,0));nx_cpu_flush(display);return;
    }
    const enum nx_hud_theme theme=(enum nx_hud_theme)hud_theme();
    const float vh=(float)hud_view_height();
    const int hud_sel=hud_selected();
    long long now=now_ms();
    int slim=theme==NX_HUD_THEME_SLIM;
    const float toolbar_y=slim?5:13,toolbar_h=slim?34:37;
    float opacity=theme?lut_hud_sample(&lut_hud_visibility,now):1.0f;
    float badge_alpha=theme?lut_hud_sample(&lut_hud_badge,now):0.0f;
    lut_hud_y=(float)hud_y_base()+(1.0f-opacity)*(lut_hud_drawer?76.0f:40.0f);
    char line[192];
    const struct nk_user_font *hud_font=ctx->style.font;
    const struct nk_user_font *saved_font=hud_font;
    XFont *theme_title=slim?lut_hud_slim_title_font:lut_hud_title_font;
    const struct nk_user_font *title_font=theme_title?&theme_title->handle:saved_font;
    const struct nk_user_font *card_font=lut_hud_card_font?&lut_hud_card_font->handle:panel_hint_font();
    struct nk_style_button saved_button=ctx->style.button;
    struct nk_vec2 saved_padding=ctx->style.window.padding;
    struct nk_vec2 saved_group_padding=ctx->style.window.group_padding;
    ctx->style.window.padding=nk_vec2(0,0);
    ctx->style.window.group_padding=nk_vec2(0,0);
    const struct nk_user_font *hint_font=theme&&lut_hud_ui_font?
        &lut_hud_ui_font->handle:panel_hint_font();
    nk_style_set_font(ctx,hint_font);
    hud_font=ctx->style.font;
    ctx->style.button.rounding=0;ctx->style.button.border=0;
    ctx->style.button.padding=nk_vec2(4,1);
    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(theme?lut_hud_pane(32,opacity):nk_rgba(28,34,44,148));
    ctx->style.button.active=nk_style_item_color(theme?lut_hud_fade(nk_rgba(35,111,188,130),opacity):nk_rgba(35,111,188,210));
    ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=
        theme?lut_hud_fade(hud_text,opacity):nk_rgb(236,242,250);
    const float edge=theme?(lut_hud_drawer?(float)NX_HUD_EDGE:32.0f):13.0f;
    const float right=(float)width-edge;
    const struct nk_color pane=theme?lut_hud_pane(HUD_ALPHA_TOP,opacity):nk_rgba(14,18,24,140);
    const struct nk_color pane_deep=theme?lut_hud_pane(HUD_ALPHA_TUNE,opacity):nk_rgba(14,18,24,168);
    const struct nk_color bar=theme?lut_hud_pane(HUD_ALPHA_FOOT,opacity):nk_rgba(14,18,24,152);
    const struct nk_color edge_line=nk_rgba(255,255,255,36);
    const struct nk_color card_idle=nk_rgba(16,20,27,138),card_on=nk_rgba(24,52,86,170);
    const struct nk_color accent=theme?lut_hud_fade(hud_accent,opacity):nk_rgba(56,182,255,255);
    const struct nk_color text=theme?lut_hud_fade(hud_text,opacity):nk_rgba(240,245,252,255);
    const struct nk_color text_dim=theme?lut_hud_fade(hud_secondary,opacity):nk_rgba(162,174,190,255);
    static char hud_name1[NXUI_MAX_LUT_CHOICES][128],hud_name2[NXUI_MAX_LUT_CHOICES][128];
    static char hud_name_key[NXUI_MAX_LUT_CHOICES][64];
    static unsigned char hud_name_valid[NXUI_MAX_LUT_CHOICES];
    if(nk_begin(ctx,"NXHUD",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)){
        struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
        int disabled=lut_leave_dialog||lut_hud_leaving||lut_hud_immersive;
        int srw_interact=!disabled&&(!child||busy_kind==6||busy_kind==7)&&
            !queue.commit_requested&&!queue.close_requested;
        if(disabled)nk_widget_disable_begin(ctx);
        if(nx_cpu_timing)probe_begin=nx_cpu_us();
        nk_layout_space_begin(ctx,NK_STATIC,(float)height,144);
        if(theme&&opacity>0&&!lut_hud_drawer&&!lut_hud_group_menu){
            struct nk_color top=nk_rgba(25,33,36,0);
            struct nk_color mid=lut_hud_fade(nk_rgba(25,33,36,slim?164:115),opacity);
            struct nk_color bottom=lut_hud_fade(nk_rgba(25,33,36,slim?179:166),opacity);
            float first=slim?0:8,split=slim?88:158;
            nk_fill_rect_multi_color(canvas,lut_hud_rect(nk_rect(0,first,width,split-first)),top,top,mid,mid);
            nk_fill_rect_multi_color(canvas,lut_hud_rect(nk_rect(0,split,width,vh-split)),mid,mid,bottom,bottom);
        }
        if(nx_cpu_timing)probe_gradient=nx_cpu_us();
        if(opacity>0&&lut_hud_peek){
            const float y=8, h=42;
            struct nk_rect peek=lut_hud_rect(nk_rect(edge,y,right-edge,h));
            nk_fill_rect(canvas,peek,10,lut_hud_pane(194,opacity));
            if(hud_alert_text()){
                char warning[sizeof status];
                snprintf(warning,sizeof warning,"%s",hud_alert_text());
                lut_label_fit(warning,sizeof warning,342,hint_font);
                lut_hud_center_ink(canvas,nk_rect(160,peek.y,352,h),warning,hint_font,
                                   lut_hud_fade(nk_rgb(255,205,154),opacity));
            }else{
                const char *label=hud_field_label(hud_field_get());
                hud_field_value_text(hud_field_get(),line,sizeof line);
                float label_w=lut_text_width(hint_font,label,(int)strlen(label));
                float value_w=lut_text_width(title_font,line,(int)strlen(line));
                float x=(width-label_w-10-value_w)*.5f;
                lut_hud_center_ink(canvas,nk_rect(x,peek.y,label_w,h),label,hint_font,text);
                lut_hud_center_ink(canvas,nk_rect(x+label_w+10,peek.y,value_w,h),line,title_font,accent);
            }
            const char *const keys[]={"MENU 返回",hud_host()->peek_ok_label,"Fn 展开"};
            const float key_x[]={edge,right-232,right-110},key_w[]={132,116,110};
            struct nk_style_button foot=ctx->style.button;
            ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(0,0,0,0));
            for(int k=0;k<3;k++){
                struct nk_rect key=lut_hud_rect(nk_rect(key_x[k],y,key_w[k],h));
                lut_hud_place(key_x[k],y,key_w[k],h);
                int hit=nk_button_label(ctx,"");
                lut_hud_key_label(canvas,key,keys[k],hint_font,opacity);
                if(hit){
                    if(k==0)lut_hud_toggle_drawer();
                    else if(k==1)hud_peek_confirm();
                    else lut_hud_toggle_peek();
                }
            }
            ctx->style.button=foot;
        }else if(opacity>0&&lut_hud_drawer&&hud_host()==&lut_hud_shooting_host){
            lut_drawer_shooting(canvas,hint_font);
        }else if(opacity>0&&lut_hud_drawer&&hud_host()!=&lut_hud_shooting_host) {
            lut_srw_hud_drawer(canvas,hint_font,vh,srw_interact);
        }else if(opacity>0&&hud_host()!=&lut_hud_shooting_host) {
            lut_srw_hud_strip(canvas,hint_font,title_font,vh,opacity,srw_interact);
        } else if(opacity>0) {
            /* ---------------- state 1: official-style floating translucent HUD ---------------- */
            /* Align the group and action controls with the cards below. */
            if(!theme){
                struct nk_rect top_bar=lut_hud_rect(nk_rect(edge,4,right-edge,36));
                nk_fill_rect(canvas,top_bar,10,pane);
                nk_stroke_rect(canvas,top_bar,10,1,edge_line);
            }
            lut_hud_build_cards();
            int total=lut_hud_count;
            const char *group_name=hud_group_label(hud_current_group()), *caret=lut_hud_group_menu?"▲":"▼";
            if(theme){
                snprintf(line,sizeof line,"%s (%d)",group_name,total?total-1:0);
                lut_label_fit(line,sizeof line,310-44,hud_font);
            }else snprintf(line,sizeof line,"分组: %s (%d) %s",group_name,total?total-1:0,caret);
            float group_text_w=lut_text_width(hud_font,line,(int)strlen(line));
            float hud_group_w=NK_MIN(310.0f,NK_MAX(theme?135.0f:180.0f,
                group_text_w+(theme?44.0f:28.0f)));
            {
                struct nk_style_button grp=ctx->style.button;
                if(lut_hud_group_menu){
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(
                        theme?nk_rgba(0,0,0,0):nk_rgba(35,111,188,215));
                    ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(255,255,255);
                }else{
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(theme?nk_rgba(0,0,0,0):nk_rgba(32,39,49,170));
                    ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=theme?text:nk_rgb(236,242,250);
                }
                if(theme){
                    struct nk_rect chip=lut_hud_rect(nk_rect(edge,toolbar_y,hud_group_w,toolbar_h));
                    nk_fill_rect(canvas,chip,6,pane);
                    nk_stroke_rect(canvas,chip,6,1,lut_hud_fade(nk_rgba(226,235,235,90),opacity));
                    lut_hud_center_ink(canvas,nk_rect(chip.x+19,chip.y,group_text_w,chip.h),line,hud_font,text);
                    struct nk_rect chevron=nk_rect(chip.x+chip.w-30,chip.y+(chip.h-5)*.5f,10,5);
                    float low=chevron.y+(lut_hud_group_menu?0:5),high=chevron.y+(lut_hud_group_menu?5:0);
                    nk_stroke_line(canvas,chevron.x,high,chevron.x+5,low,1,text_dim);
                    nk_stroke_line(canvas,chevron.x+5,low,chevron.x+10,high,1,text_dim);
                }
                lut_hud_place(edge+(theme?0:6),theme?toolbar_y:8,
                              hud_group_w,theme?toolbar_h:28);
                if(nk_button_label(ctx,theme?"":line)){
                    lut_hud_group_menu=!lut_hud_group_menu;
                    lut_hud_group_cursor=-1;
                    resize_panel();dirty=1;
                }
                ctx->style.button=grp;
            }
            /* Fixed action slot widths eliminate top-bar geometry shift and damage churn
             * when preview toggles between 预览 开/关 and 同步中…. */
            /* Slots: 0=preview, 1=favourite, 2=off. Hosts mask out the
             * actions they cannot offer. Playback uses slot 2 for comparison. */
            const int shooting_host=hud_host()==&lut_hud_shooting_host;
            int action_mask=!hud_sel&&shooting_host?0:hud_host()->toolbar_mask;
            const char *action_labels[3]={0,0,0};
            if(action_mask&1)action_labels[0]=hud_preview_label();
            if(action_mask&2)action_labels[1]=hud_sel&&hud_card_favorite(hud_sel)?(theme?"★ 收藏":"★ 已藏"):"☆ 收藏";
            if(action_mask&4)action_labels[2]=hud_off_label();
            static const float legacy_action_w[3]={108.0f,92.0f,106.0f};
            static const float carousel_action_w[3]={100.0f,96.0f,75.0f};
            const float *action_w=theme&&hud_host()==&lut_hud_shooting_host?carousel_action_w:legacy_action_w;
            float action_x[3]={0,0,0},action_gap=theme?0:8.0f;
            {
                float cursor=right-(theme?0:6);
                for(int i=2;i>=0;i--){
                    if(!(action_mask&(1<<i)))continue;
                    cursor-=action_w[i];
                    action_x[i]=cursor;
                    if(i)cursor-=action_gap;
                }
            }
            if(theme){
                int first=-1;
                for(int i=0;i<3;i++)if((action_mask&(1<<i))&&(first<0)){first=i;break;}
                if(first>=0){
                    struct nk_rect chip=lut_hud_rect(nk_rect(action_x[first],toolbar_y,right-action_x[first],toolbar_h));
                    nk_fill_rect(canvas,chip,6,pane);
                    nk_stroke_rect(canvas,chip,6,1,lut_hud_fade(nk_rgba(226,235,235,90),opacity));
                    for(int i=first+1;i<3;i++)if(action_mask&(1<<i))
                        nk_fill_rect(canvas,nk_rect(chip.x+action_x[i]-action_x[first],chip.y+(chip.h-17)*.5f,1,17),0,
                                     lut_hud_fade(nk_rgba(196,215,217,66),opacity));
                    const struct nk_color colors[]={
                        hud_preview_on()?lut_hud_fade(nk_rgb(128,216,176),opacity):text,
                        hud_sel&&hud_card_favorite(hud_sel)?lut_hud_fade(nk_rgb(191,227,255),opacity):text,
                        hud_sel?text_dim:accent
                    };
                    struct nk_style_button toolbar=ctx->style.button;
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(0,0,0,0));
                    int hit=-1;
                    for(int i=0;i<3;i++){
                        if(!(action_mask&(1<<i)))continue;
                        lut_hud_place(action_x[i],toolbar_y,action_w[i],toolbar_h);
                        if(nk_button_label(ctx,""))hit=i;
                        lut_hud_toolbar_label(canvas,nk_rect(chip.x+action_x[i]-action_x[first],chip.y,action_w[i],chip.h),
                                              action_labels[i],hud_font,colors[i],i!=0);
                    }
                    ctx->style.button=toolbar;
                    if(hit==0)hud_toolbar_action(1);
                    else if(hit==1)hud_toolbar_action(2);
                    else if(hit==2&&(hud_sel||hud_host()!=&lut_hud_shooting_host)&&
                       (!child||busy_kind==6||busy_kind==7)&&!queue.commit_requested&&!queue.close_requested){
                        hud_toolbar_action(0);
                    }
                }
            }else{
                struct nk_style_button original=ctx->style.button;
                if(action_mask&1){
                    int preview_on=hud_preview_on();
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(
                        preview_on?nk_rgba(28,126,86,215):nk_rgba(36,42,52,175));
                    ctx->style.button.text_normal=preview_on?nk_rgb(255,255,255):nk_rgb(220,228,238);
                    lut_hud_place(action_x[0],8,action_w[0],28);
                    if(nk_button_label(ctx,action_labels[0]))hud_toolbar_action(1);
                    ctx->style.button=original;
                }
                if(action_mask&2){
                    if(hud_sel&&hud_card_favorite(hud_sel)){
                        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(56,182,255,34));
                        ctx->style.button.border=1;ctx->style.button.border_color=accent;
                        ctx->style.button.text_normal=nk_rgb(191,227,255);
                    }
                    lut_hud_place(action_x[1],8,action_w[1],28);
                    if(nk_button_label(ctx,action_labels[1]))hud_toolbar_action(2);
                    ctx->style.button=original;
                }
                if(action_mask&4){
                    lut_hud_place(action_x[2],8,action_w[2],28);
                    ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(
                        hud_sel?nk_rgba(132,46,46,205):nk_rgba(44,48,56,170));
                    ctx->style.button.text_normal=nk_rgb(245,248,252);
                    if(nk_button_label(ctx,action_labels[2]))hud_toolbar_action(0);
                    ctx->style.button=original;
                }
            }
            if(nx_cpu_timing)probe_toolbar=nx_cpu_us();
            if(lut_hud_group_menu){
                /* Expanded 344 px translucent group grid supporting >20 groups cleanly
                 * with candidate-confirm focus semantics (move cursor vs applied). */
                float gbox_h=vh-106.0f;
                struct nk_rect gbox=lut_hud_rect(nk_rect(edge,46,right-edge,gbox_h));
                nk_fill_rect(canvas,gbox,10,theme?pane_deep:nk_rgba(14,18,24,180));
                nk_stroke_rect(canvas,gbox,10,1,nk_rgba(56,182,255,180));
                int groups[NX_LUT_CATEGORY_COUNT],ng=hud_group_count(),applied_pos=0;
                if(ng>NX_LUT_CATEGORY_COUNT)ng=NX_LUT_CATEGORY_COUNT;
                for(int j=0;j<ng;j++)groups[j]=hud_group_at(j);
                for(int j=0;j<ng;j++)if(groups[j]==hud_current_group()){applied_pos=j;break;}
                if(lut_hud_group_cursor<0||lut_hud_group_cursor>=ng)lut_hud_group_cursor=applied_pos;
                const int cols=4,per_page=28;
                int page=ng>per_page?(lut_hud_group_cursor/per_page):0;
                int start_idx=page*per_page;
                int shown=NK_MIN(per_page,ng-start_idx);
                int rows=(shown+cols-1)/cols;
                if(rows<1)rows=1;
                float ggap=8.0f,gpad=10.0f,rgap=rows>5?4.0f:6.0f;
                float gw=((right-edge)-2*gpad-(cols-1)*ggap)/cols;
                float gh=NK_MIN(40.0f,(gbox_h-2*gpad-(rows-1)*rgap)/(float)rows);
                if(gh<26.0f)gh=26.0f;
                nk_style_set_font(ctx,rows<=5?saved_font:hint_font);
                for(int j=0;j<shown;j++){
                    int idx=start_idx+j;
                    int r=j/cols,c=j%cols;
                    float gx=edge+gpad+c*(gw+ggap),gy=54.0f+r*(gh+rgap);
                    lut_hud_place(gx,gy,gw,gh);
                    struct nk_style_button cell=ctx->style.button;
                    int is_cursor=(idx==lut_hud_group_cursor);
                    int is_applied=(groups[idx]==hud_current_group());
                    if(is_cursor){
                        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(35,111,188,228));
                        ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(255,255,255);
                        nk_stroke_rect(canvas,lut_hud_rect(nk_rect(gx-1,gy-1,gw+2,gh+2)),4,2,nk_rgba(245,248,252,240));
                    }else if(is_applied){
                        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(35,111,188,96));
                        ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(220,238,255);
                        nk_stroke_rect(canvas,lut_hud_rect(nk_rect(gx,gy,gw,gh)),4,1,accent);
                    }else{
                        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(28,34,44,160));
                        ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=nk_rgb(226,234,244);
                        nk_stroke_rect(canvas,lut_hud_rect(nk_rect(gx,gy,gw,gh)),4,1,nk_rgba(255,255,255,20));
                    }
                    snprintf(line,sizeof line,"%s",hud_group_label(groups[idx]));
                    if(nk_button_label(ctx,line)){
                        hud_group_pick(groups[idx],idx<applied_pos?-1:1);
                        lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();dirty=1;
                    }
                    ctx->style.button=cell;
                }
                nk_style_set_font(ctx,hint_font);
            }else if(theme){
                lut_hud_draw_cards(canvas,now,opacity,title_font,card_font,hint_font,!disabled&&
                    (!child||busy_kind==6||busy_kind==7)&&!queue.commit_requested&&!queue.close_requested);
            }else{
                /* Three 250x114 single-layer translucent cards directly over transparent ground. */
                lut_hud_follow();
                for(int slot=0;slot<NX_HUD_CARDS&&lut_hud_scroll+slot<total;slot++){
                    int index=lut_hud_cards[lut_hud_scroll+slot];
                    float cx=edge+slot*(NX_HUD_CARD_W+NX_HUD_CARD_GAP),cy=52.0f;
                    struct nk_rect card=nk_layout_space_rect_to_screen(ctx,nk_rect(cx,cy,NX_HUD_CARD_W,NX_HUD_CARD_H));
                    int active=selected==index;
                    int saved_now=lut_origin_selected==index;
                    nk_fill_rect(canvas,card,8,active?card_on:card_idle);
                    nk_fill_rect(canvas,nk_rect(card.x+10,card.y+1,card.w-20,1),0,nk_rgba(255,255,255,24));
                    if(active){
                        /* The stock guide marks the chosen card with a white outer
                         * frame around a cyan inner frame; keeping both rings is
                         * what makes the selection readable over a bright scene. */
                        nk_stroke_rect(canvas,card,8,3,nk_rgba(245,248,252,255));
                        nk_stroke_rect(canvas,nk_rect(card.x+4,card.y+4,card.w-8,card.h-8),6,2,accent);
                    }else{
                        nk_stroke_rect(canvas,card,8,1,edge_line);
                    }
                    if(saved_now){
                        /* Font-independent active-shot dot badge in the upper-right corner. */
                        struct nk_rect dot=nk_layout_space_rect_to_screen(ctx,nk_rect(cx+NX_HUD_CARD_W-22,cy+10,10,10));
                        nk_fill_rect(canvas,dot,5,nk_rgb(104,224,158));
                        nk_fill_rect(canvas,nk_rect(dot.x+3,dot.y+3,4,4),2,nk_rgb(245,252,248));
                    }
                    if(!hud_name_valid[index]||strcmp(hud_name_key[index],recipes[index].key)){
                        snprintf(line,sizeof line,"%s",recipes[index].label);
                        nk_style_set_font(ctx,saved_font);
                        lut_hud_split_name(line,NX_HUD_CARD_W-28,ctx->style.font,
                                           hud_name1[index],sizeof hud_name1[index],
                                           hud_name2[index],sizeof hud_name2[index],0);
                        snprintf(hud_name_key[index],sizeof hud_name_key[index],"%s",recipes[index].key);
                        hud_name_valid[index]=1;
                    }
                    nk_style_set_font(ctx,saved_font);
                    struct nk_color title=active?nk_rgb(255,255,255):nk_rgb(232,238,246);
                    if(hud_name2[index][0]){
                        lut_place(cx+14,cy+14,NX_HUD_CARD_W-28,32);
                        nk_label_colored(ctx,hud_name1[index],NK_TEXT_CENTERED,title);
                        lut_place(cx+14,cy+48,NX_HUD_CARD_W-28,32);
                        nk_label_colored(ctx,hud_name2[index],NK_TEXT_CENTERED,title);
                    }else{
                        lut_place(cx+14,cy+30,NX_HUD_CARD_W-28,34);
                        nk_label_colored(ctx,hud_name1[index],NK_TEXT_CENTERED,title);
                    }
                    nk_style_set_font(ctx,hint_font);
                    const char *fav_dot=lut_favorite[index]?"★ ":"";
                    const char *saved_tag=saved_now?" · 已用":"";
                    if(index==0)snprintf(line,sizeof line,"原厂直出%s",saved_tag);
                    else if(active)snprintf(line,sizeof line,"%s%s · %d%%%s%s",fav_dot,
                            lut_category_label(lut_brand[index]),lut_strength,
                            lut_current_dirty()?"*":"",saved_tag);
                    else snprintf(line,sizeof line,"%s%s%s",fav_dot,lut_category_label(lut_brand[index]),saved_tag);
                    lut_place(cx+10,cy+NX_HUD_CARD_H-32,NX_HUD_CARD_W-20,24);
                    nk_label_colored(ctx,line,NK_TEXT_CENTERED,active?accent:text_dim);
                    if(nk_input_has_mouse_click_down_in_rect(&ctx->input,NK_BUTTON_LEFT,card,1)&&
                       (!child||busy_kind==6||busy_kind==7)&&!queue.commit_requested&&!queue.close_requested){
                        if(index!=selected)choose(index);
                        lut_hud_schedule_preview();
                        dirty=1;
                    }
                }
                if(!total){lut_place(edge,96,right-edge,24);nk_label_colored(ctx,"暂无风格",NK_TEXT_CENTERED,text_dim);}
            }
            if(nx_cpu_timing)probe_cards=nx_cpu_us();
            float foot_y=vh-(slim?39.0f:theme?HUD_FOOT_INSET:50.0f);
            if(!theme){
                struct nk_rect foot_bg=lut_hud_rect(nk_rect(edge,foot_y,right-edge,46));
                nk_fill_rect(canvas,foot_bg,8,bar);
                nk_stroke_rect(canvas,foot_bg,8,1,edge_line);
            }
            float cell_w=((right-edge)-2*2)/3;
            int can_tune=hud_can_tune();
            const char *foot_labels[]={
                hud_menu_label(lut_hud_group_menu),
                hud_ok_label(lut_hud_group_menu),
                hud_fn_label(lut_hud_group_menu,can_tune),
                hud_host()->show_mod_menu?"MOD 菜单":""
            };
            const float pill_w[]={132.0f,122.0f,107.0f,112.0f};
            int cells=lut_hud_group_menu?3:4;
            for(int cell=0;cell<cells;cell++){
                float cxp=edge+cell*(cell_w+2);
                if(cell&&!theme)nk_fill_rect(canvas,lut_hud_rect(nk_rect(cxp-1,foot_y+8,1,30)),0,nk_rgba(120,132,148,110));
                if(!foot_labels[cell][0])continue;
                struct nk_style_button foot=ctx->style.button;
                struct nk_rect chip={0};
                if(theme){
                    float chip_x=cell==0?edge:cell==2?right-pill_w[cell]:
                        (width*(cell==3?.75f:.5f)-pill_w[cell]*.5f);
                    chip=lut_hud_rect(nk_rect(chip_x,foot_y,pill_w[cell],29));
                    nk_fill_rect(canvas,chip,14,bar);
                    nk_stroke_rect(canvas,chip,14,1,lut_hud_fade(nk_rgba(226,235,235,101),opacity));
                    lut_hud_place(chip_x,foot_y,pill_w[cell],29);
                    ctx->style.button.padding=nk_vec2(13,0);
                }else lut_hud_place(cxp+2,foot_y+1,cell_w-4,44);
                ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgba(0,0,0,0));
                ctx->style.button.text_normal=ctx->style.button.text_hover=ctx->style.button.text_active=
                    theme?nk_rgba(0,0,0,0):(!lut_hud_group_menu&&cell==2&&!can_tune?text_dim:nk_rgb(236,242,250));
                int hit=nk_button_label(ctx,foot_labels[cell]);
                if(cell==3)lut_hud_center_ink(canvas,chip,foot_labels[cell],hint_font,text);
                else if(theme)lut_hud_key_label(canvas,chip,foot_labels[cell],hint_font,opacity);
                ctx->style.button=foot;
                if(hit){
                    if(lut_hud_group_menu){
                        int groups[NX_LUT_CATEGORY_COUNT],ng=hud_group_count();
                        if(ng>NX_LUT_CATEGORY_COUNT)ng=NX_LUT_CATEGORY_COUNT;
                        for(int j=0;j<ng;j++)groups[j]=hud_group_at(j);
                        if(cell==1&&lut_hud_group_cursor>=0&&lut_hud_group_cursor<ng){
                            int group=groups[lut_hud_group_cursor];
                            hud_group_pick(group,group<hud_current_group()?-1:1);
                            lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();
                        }else if(cell!=2){
                            lut_hud_group_menu=0;lut_hud_group_cursor=-1;resize_panel();
                        }
                        dirty=1;
                    }else if(cell==0)hud_close_action();
                    else if(cell==1)hud_confirm();
                    else if(cell==3)hud_mod_menu_action();
                    else if(hud_can_tune()){lut_hud_group_menu=0;lut_hud_toggle_drawer();}
                }
            }
            if(nx_cpu_timing)probe_footer=nx_cpu_us();
        }
        if(badge_alpha>0){
            const char *name=hud_card_name(hud_sel);
            snprintf(line,sizeof line,"%s",name);
            float max_badge_w=width*(5.0f/12.0f);
            lut_label_fit(line,sizeof line,(int)max_badge_w-40,card_font);
            lut_hud_build_cards();
            char position[96];
            if(hud_sel)
                snprintf(position,sizeof position,"%s · %02d/%d",hud_group_label(hud_card_brand(hud_sel)),
                         lut_hud_position(),NK_MAX(0,lut_hud_count-1));
            else snprintf(position,sizeof position,"0/%d",NK_MAX(0,lut_hud_count-1));
            float badge_w=NK_MIN(max_badge_w,NK_MAX(244.0f,40+NK_MAX(
                lut_text_width(card_font,line,(int)strlen(line)),
                lut_text_width(hint_font,position,(int)strlen(position)))));
            struct nk_rect badge=nk_layout_space_rect_to_screen(ctx,nk_rect(
                (width-badge_w)*.5f,(float)hud_y_base()+vh-84,badge_w,68));
            nk_fill_rect(canvas,badge,10,lut_hud_pane(HUD_ALPHA_FOOT,badge_alpha));
            struct lut_hud_ink name_ink=lut_hud_text_ink(card_font,line);
            struct lut_hud_ink info_ink=lut_hud_text_ink(hint_font,position);
            float gap=8.0f,y=badge.y+(badge.h-name_ink.height-gap-info_ink.height)*.5f;
            lut_hud_text(canvas,nk_rect(badge.x,y-name_ink.top,badge.w,card_font->height),
                         line,card_font,lut_hud_fade(hud_text,badge_alpha));
            lut_hud_text(canvas,nk_rect(badge.x,y+name_ink.height+gap-info_ink.top,badge.w,hint_font->height),
                         position,hint_font,lut_hud_fade(hud_secondary,badge_alpha));
        }
        nk_layout_space_end(ctx);
        if(disabled)nk_widget_disable_end(ctx);
    }
    nk_end(ctx);
    if(lut_leave_dialog){
        struct nk_style_item saved_bg=ctx->style.window.fixed_background;
        ctx->style.window.fixed_background=nk_style_item_color(nk_rgba(18,22,30,228));
        if(nk_begin(ctx,"LUT-save-question",nk_rect(90,slim?(height-120)*.5f:50,620,120),NK_WINDOW_NO_SCROLLBAR)){
            nk_layout_row_dynamic(ctx,34,1);nk_label(ctx,"保存当前 LUT 调整？",NK_TEXT_LEFT);
            nk_layout_row_dynamic(ctx,40,3);
            const char *choices[]={"保存并退出","放弃修改","继续编辑"};
            for(int i=0;i<3;i++)if(lut_button(choices[i],lut_leave_option==i)){lut_leave_pick(i);break;}
        }nk_end(ctx);
        ctx->style.window.fixed_background=saved_bg;
    }
    ctx->style.button=saved_button;
    nk_style_set_font(ctx,saved_font);
    ctx->style.window.padding=saved_padding;
    ctx->style.window.group_padding=saved_group_padding;
    if(nx_cpu_timing){
        probe_tail=nx_cpu_us();
        /* Compact and single-row views do not visit all shooting HUD stages. */
        if (!probe_begin) probe_begin=probe_preset;
        if (!probe_gradient) probe_gradient=probe_begin;
        if (!probe_toolbar) probe_toolbar=probe_gradient;
        if (!probe_cards) probe_cards=probe_tail;
        if (!probe_footer) probe_footer=probe_cards;
        {
            const struct nk_command *probe_cmd;
            nk_foreach(probe_cmd,&xlib.ctx)probe_commands++;
        }
        fprintf(stderr,"PANEL_UI total_us=%llu preset_us=%llu gradient_us=%llu toolbar_us=%llu "
            "cards_us=%llu footer_us=%llu tail_us=%llu measure_calls=%llu commands=%d glyph_raster=%llu glyph_us=%llu runes=%llu fit_calls=%llu fit_us=%llu\n",
            probe_tail-probe_preset,probe_begin-probe_preset,probe_gradient-probe_begin,
            probe_toolbar-probe_gradient,probe_cards-probe_toolbar,probe_footer-probe_cards,
            probe_tail-probe_footer,nx_cpu_measure_calls,probe_commands,
            nx_cpu_glyph_rasterized,nx_cpu_glyph_us,nx_cpu_measure_runes,nx_ui_fit_calls,nx_ui_fit_us);
        nx_cpu_measure_calls=nx_cpu_glyph_rasterized=nx_cpu_glyph_us=0;
        nx_cpu_measure_runes=nx_ui_fit_calls=nx_ui_fit_us=0;
    }
    /* The HUD is the translucent surface: clear to premultiplied transparent
     * so every damage box drops the old frame instead of stacking another
     * layer of blended black on it. */
    nx_cpu_render(window,nk_rgba(0,0,0,0),theme);nx_cpu_flush(display);
}
#include "nxui_lut_fullpage.h"
static void draw_lut_panel(void) {
    if(lut_full_minimal){draw_lut_full_minimal();return;}
    if(lut_hud){
        if(lut_carousel)draw_lut_hud_carousel();
        else draw_lut_hud();
        return;
    }
    /* Keep a stable cover while the engine installs and synchronizes the new
     * choice. Do not expose the old look or rebuild the reference each tick. */
    if(child || queue.commit_requested) {
        if(nk_begin(ctx,"LUT-applying",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)) {
            const char *dots[]={"·", "·  ·", "·  ·  ·", "·  ·"};
            nk_layout_row_dynamic(ctx,138,1);nk_spacing(ctx,1);
            nk_layout_row_dynamic(ctx,48,1);nk_label_colored(ctx,"正在应用",NK_TEXT_CENTERED,nk_rgb(226,235,247));
            nk_layout_row_dynamic(ctx,42,1);nk_label(ctx,selected?recipes[selected].label:"关闭 LUT",NK_TEXT_CENTERED);
            nk_layout_row_dynamic(ctx,40,1);nk_label_colored(ctx,dots[(now_ms()/250)%4],NK_TEXT_CENTERED,nk_rgb(76,154,232));
        }
        nk_end(ctx);nk_xlib_render(window,nk_rgb(23,24,26));nx_cpu_flush(display);return;
    }
    char line[256];
    struct nk_style_button saved_button=ctx->style.button;
    ctx->style.button.rounding=7;ctx->style.button.border=0;
    if(nk_begin(ctx,"NXWA",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)) {
        if(lut_leave_dialog||child)nk_widget_disable_begin(ctx);
        nk_layout_space_begin(ctx,NK_STATIC,(float)height-18,100);
        float right=(float)width-24;
        lut_place(4,0,100,42);
        if(selected&&!lut_list_open){
            if(nk_button_label(ctx,lut_field>=8?"调色":"质感")){
                lut_field=lut_field>=8?0:8;
                lut_edit=dirty=1;lut_category_focus=0;lut_toolbar_focus=-1;
            }
        }else nk_label(ctx,"LUT",NK_TEXT_LEFT);
        if(selected>0){
        lut_place(108,0,132,42);
        struct nk_style_button danger=ctx->style.button;
        ctx->style.button.normal=ctx->style.button.hover=nk_style_item_color(nk_rgb(116,48,48));
        if(lut_toolbar_button("关闭 LUT",0,0))lut_toolbar_activate(0);
        ctx->style.button=danger;
        snprintf(line,sizeof line,"%s",nx_preview_label(lut_preview_shown));
        lut_place(248,0,130,42);if(lut_toolbar_button(line,1,0))lut_toolbar_activate(1);
        }
        lut_place(390,0,140,42);nk_label_colored(ctx,lut_submit_failed?"保存失败":lut_has_changes()?"已修改":!lut_matches_applied()?"待应用":lut_saved_config?"已保存":"当前会话",NK_TEXT_LEFT,nk_rgb(140,180,221));
        lut_place(right-240,0,112,42);
        if(lut_toolbar_button("返回",2,0))lut_toolbar_activate(2);
        lut_place(right-120,0,120,42);
        if(lut_toolbar_button("保存",3,1))lut_toolbar_activate(3);
        int groups[NX_LUT_CATEGORY_COUNT],ng=0;
        for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)if(lut_category_available(g))groups[ng++]=g;
        int visible=ng<6?ng:6,category_position=0;for(int j=0;j<ng;j++)if(groups[j]==lut_category)category_position=j;
        if(lut_tab_start<0)lut_tab_start=category_position>=visible?ng-visible:0;
        float tab=(right-88-(visible-1)*4)/visible;
        lut_place(0,50,40,38);if(nk_button_label(ctx,"‹")){lut_tab_start-=visible;if(lut_tab_start<0)lut_tab_start=0;dirty=1;}
        for(int slot=0;slot<visible;slot++) {
            int j=lut_tab_start+slot;
            lut_place(44+slot*(tab+4),50,tab,38);
            struct nk_style_button category_button=ctx->style.button;
            if(lut_category_focus&&lut_category==groups[j]) {
                ctx->style.button.border=3;
                ctx->style.button.border_color=nk_rgb(191,224,255);
            }
            if(lut_button(lut_category_label(groups[j]),lut_category==groups[j]))lut_set_category(groups[j]);
            ctx->style.button=category_button;
        }
        lut_place(right-40,50,40,38);if(nk_button_label(ctx,"›")){lut_tab_start+=visible;if(lut_tab_start>ng-visible)lut_tab_start=ng-visible;dirty=1;}
        if(!lut_reference_sample){
            /* Classic fullscreen with the sample switched off: the sample is
             * neither decoded nor drawn, and the list/tune area owns the full
             * usable width. The header and group tabs are unchanged. */
            lut_ensure_filtered();int total=lut_filtered_count;
            if(lut_list_open){
                if(lut_list_cursor>=total)lut_list_cursor=total?total-1:0;
                int first=lut_list_cursor-3;if(first<0)first=0;if(first>total-6)first=total>6?total-6:0;
                for(int j=0;j<6&&first+j<total;j++){
                    int index=lut_filtered[first+j];
                    snprintf(line,sizeof line,"%s%s",lut_favorite[index]?"★ ":"",recipes[index].label);
                    lut_place(24,100+j*46,right-24,42);
                    if(lut_button(line,selected==index)){lut_toolbar_focus=-1;lut_category_focus=0;lut_list_cursor=first+j;choose(index);dirty=1;}
                }
                if(!total){lut_place(24,120,right-24,44);nk_label_colored(ctx,"暂无风格",NK_TEXT_LEFT,nk_rgb(162,174,190));}
            }else{
                float col_w=(right-36)/2;
                int first=lut_field>=8?8:0;
                for(int field=0;field<(first?TEX_FIELDS:8);field++){
                    int col=field/4,row=field%4;
                    lut_slider_row(first+field,24+col*(col_w+12),100+row*50,col_w);
                }
            }
            lut_place(24,398,104,40);if(nk_button_label(ctx,"上一款"))lut_step(-1);
            lut_place(248,398,104,40);if(nk_button_label(ctx,"下一款"))lut_step(1);
            if(selected>0){
                lut_place(136,398,104,40);
                if(lut_button(lut_list_open?"微调":"列表",lut_list_open))lut_toggle_view();
                lut_place(360,398,104,40);
                if(nk_button_label(ctx,lut_favorite[selected]?"已收藏":"收藏"))lut_toggle_favorite();
                lut_place(472,398,104,40);
                if(nk_button_label(ctx,"重置当前")&&!child&&!queue.commit_requested){memset(&lut_tune,0,sizeof lut_tune);lut_fx=0;lut_strength=100;lut_draft=1;lut_reference_dirty=dirty=1;}
            }
            const struct nk_user_font *main_font=ctx->style.font;
            nk_style_set_font(ctx,panel_hint_font());
            if(lut_submit_failed||lut_favorite_notice){
                lut_place(24,444,right-170,22);
                nk_label_colored(ctx,status,NK_TEXT_LEFT,nk_rgb(158,171,188));
            }
            lut_place(right-120,398,120,30);
            if(nk_button_label(ctx,"MOD 菜单"))lut_toolbar_activate(4);
            nk_style_set_font(ctx,main_font);
        }else{
        lut_place(0,100,308,180);
        nk_image(ctx,nk_image_ptr(&lut_reference));
        lut_place(0,284,308,46);nk_label_wrap(ctx,selected?recipes[selected].label:"LUT 已关闭 · 原厂拍摄");
        lut_place(0,336,100,44);if(nk_button_label(ctx,"上一款"))lut_step(-1);
        lut_place(208,336,100,44);if(nk_button_label(ctx,"下一款"))lut_step(1);
        if(selected>0){
            lut_place(104,336,100,44);
            if(lut_button(lut_list_open?"微调":"列表",lut_list_open))lut_toggle_view();
            lut_place(0,388,150,44);
            if(nk_button_label(ctx,lut_favorite[selected]?"已收藏":"收藏"))lut_toggle_favorite();
            lut_place(158,388,150,44);
            if(nk_button_label(ctx,"重置当前")&&!child&&!queue.commit_requested){memset(&lut_tune,0,sizeof lut_tune);lut_fx=0;lut_strength=100;lut_draft=1;lut_reference_dirty=dirty=1;}
        }
        if(lut_list_open){
            lut_ensure_filtered();int total=lut_filtered_count;
            if(lut_list_cursor>=total)lut_list_cursor=total?total-1:0;
            int first=lut_list_cursor-3;if(first<0)first=0;if(first>total-7)first=total>7?total-7:0;
            for(int j=0;j<7&&first+j<total;j++){
                int index=lut_filtered[first+j];snprintf(line,sizeof line,"%s%s",lut_favorite[index]?"★ ":"",recipes[index].label);
                lut_place(338,100+j*48,right-338,44);
                if(lut_button(line,selected==index)){lut_toolbar_focus=-1;lut_category_focus=0;lut_list_cursor=first+j;choose(index);dirty=1;}
            }
            if(!total){lut_place(338,100,right-338,50);nk_label(ctx,"暂无收藏",NK_TEXT_LEFT);}
        }else{
            int first=lut_field>=8?8:0;
            for(int i=0;i<(first?TEX_FIELDS:8);i++)lut_slider_row(first+i,338,94+i*44,right-338);
        }
        const struct nk_user_font *main_font=ctx->style.font;
        nk_style_set_font(ctx,panel_hint_font());
        lut_place(338,444,right-472,30);
        /* Favorite feedback uses its own notice flag so a card-write problem
         * is visible without being misread as a LUT submission failure. */
        nk_label_colored(ctx,(lut_submit_failed||lut_favorite_notice)?status:lut_toolbar_focus>=0?"左右／转盘选择  OK操作  ↓分组":lut_category_focus?"左右切组  ↑工具栏  ↓回列表":!selected?"↑↓选风格  OK应用":lut_list_open?(lut_list_cursor?"↑↓选风格  OK应用  Fn微调":"↑选分组  再↑开关  Fn微调"):"↑↓选项  转盘调整  Fn保存回列表",NK_TEXT_LEFT,nk_rgb(158,171,188));
        static const char *scenes[]={"人像","街景","风景"};
        snprintf(line,sizeof line,"%s·%s  点按切图／按住原图",lut_reference_original?"原图":"参考",lut_live_valid&&!lut_reference_fixed?"取景":scenes[lut_reference_scene]);
        lut_place(0,436,308,32);nk_label_wrap(ctx,line);
        lut_place(right-120,437,120,32);
        if(nk_button_label(ctx,"MOD 菜单"))lut_toolbar_activate(4);
        nk_style_set_font(ctx,main_font);
        }
        nk_layout_space_end(ctx);
        if(lut_leave_dialog||child)nk_widget_disable_end(ctx);
    }
    nk_end(ctx);
    if(lut_leave_dialog){
        if(nk_begin(ctx,"LUT-save-question",nk_rect(110,148,580,196),NK_WINDOW_NO_SCROLLBAR)){
            nk_layout_row_dynamic(ctx,38,1);nk_label(ctx,"保存当前 LUT 调整？",NK_TEXT_LEFT);
            /* H5: while the dialog covers the panel footer, surface the save
             * failure reason here instead of only in the hidden status line. */
            nk_layout_row_dynamic(ctx,38,1);
            nk_label(ctx,lut_submit_failed&&*status?status:"保存会把全部未存调整写入卡并应用当前选择，硬件效果等待原厂更新。",NK_TEXT_LEFT);
            nk_layout_row_dynamic(ctx,50,3);
            const char *choices[]={"保存并退出","放弃修改","继续编辑"};
            for(int i=0;i<3;i++)if(lut_button(choices[i],lut_leave_option==i)){lut_leave_pick(i);break;}
        }nk_end(ctx);
    }
    ctx->style.button=saved_button;nk_xlib_render(window,nk_rgba(0,0,0,0));nx_cpu_flush(display);
}
