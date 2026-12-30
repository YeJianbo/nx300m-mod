/* Adapted from WApaperplane/metol ddbe8b1, AGPL-3.0; see ATTRIBUTION.md.
 * NX300M port: rotated panel, stock key names, native LUT staging backend.
 * NX-KS menus + persistent FilmLab strip. Nuklear / CPU XImage, no EFL.
 * The viewfinder stays on its existing camera plane: no frame capture or blit.
 * Rendering is event driven; the only timer is backend/debounce housekeeping.
 */
#define _POSIX_C_SOURCE 200809L
#define _LARGEFILE64_SOURCE 1
#define NK_INCLUDE_FIXED_TYPES
#define NK_INCLUDE_STANDARD_IO
#define NK_INCLUDE_STANDARD_VARARGS
#define NK_INCLUDE_DEFAULT_ALLOCATOR
#define NK_IMPLEMENTATION
#include "vendor/nuklear.h"
#include "nxui_ximage.h"
#include <X11/keysym.h>
#include <errno.h>
#include <stdarg.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <linux/ioprio.h>
#include "nxui_model.h"
#include "panel_input.h"
#include "nxui_services.h"
#include "mod_paths.h"
#include "lut_tune.h"
#include "nx_atomic_write.h"
#include "lut_reference_interp.h"
#include "nxui_preview_state.h"
#include "nxui_texture.h"
#include "nx_favorites_store.h"
#include "remote/custom_key_context.h"
extern Bool XTestFakeKeyEvent(Display *, unsigned int, Bool, unsigned long);
/* glibc 2.13 exposes the versioned ARM stat64 entry points. */
extern int __xstat64(int, const char *, struct stat64 *);
extern int __lxstat64(int, const char *, struct stat64 *);

static struct nx_recipe recipes[NXUI_MAX_LUT_CHOICES];
static struct nx_item items[NXUI_MAX_ITEMS];
static struct nx_queue queue;
static const char *root, *engine, *arm_runner;
static int count, item_count, selected, menu, page, live, dirty = 1, quit;
/* A successful LUT choice stays selected when the panel closes. */
static int lut_mode = 0;
static int mfw_services, mfw_selected, mfw_readonly, mfw_open_lut, mfw_preview, mfw_quick;
static int texture_from_home;
/* --srw direct entry (playback Fn hold): boot straight into the SRW page
 * instead of the home menu; MENU there returns to the stock camera. */
static int srw_direct;
static const char *mfw_menu_root, *mfw_menu_engine;
static int mfw_lut_quick, mfw_return_requested;
static int mfw_settings_direct;
static char mfw_menu_after_exit[NXUI_PATH];
static int lut_panel_preview, lut_panel_preview_requested, lut_panel_preview_ready, lut_panel_preview_fd=-1;
static pid_t lut_panel_preview_worker;
static long long lut_panel_preview_probe;
static char mfw_lut_root[NXUI_PATH], mfw_lut_engine[NXUI_PATH];
static long long lut_page_requested;
/* Continuous-input rasterization gate: paints during a drag/wheel burst are
 * scheduled from the previous frame's deadline, not from the moment its paint
 * started, so a paint that fits inside NX_UI_TARGET_MS does not lose the next
 * slot; a paint that overruns the target moves the hold just past itself so
 * sustained input cannot stack paints. 40 ms is the software paint slot, not a
 * body frame rate. Discrete keys, clicks and Fn/OK/MENU paint immediately. */
#ifndef NX_UI_TARGET_MS
#define NX_UI_TARGET_MS 40
#endif
/* A reference-image rebuild that overruns this budget drops to the slow cadence
 * for the rest of the burst: numbers keep updating at the paint cadence, the
 * last complete image stays on screen, and one final rebuild runs after the
 * burst ends. */
#ifndef NX_UI_REFERENCE_BUDGET_MS
#define NX_UI_REFERENCE_BUDGET_MS 18
#endif
#ifndef NX_UI_REFERENCE_SLOW_MS
#define NX_UI_REFERENCE_SLOW_MS 66
#endif
static long long lut_paint_hold;
/* Frame cap for non-burst updates (expose, backend status, list scrolling).
 * Kept equal to the paint target so one clock governs both paths. */
#define NX_UI_FRAME_MS NX_UI_TARGET_MS
static const char *mfw_stock_key;
static KeySym mfw_dial_key;
static char mfw_status[1024];
/* An applied control with a failed preference write must retry the same value,
 * rather than toggling the now-changed firmware state back again. */
static char mfw_fw_action[64],mfw_fw_retry[5][64],mfw_child_action[40];
static int mfw_fw_slot(const char *action) {
    if(!strncmp(action,"fw-mode-lock",12))return 0;
    if(!strncmp(action,"fw-animation",12))return 1;
    if(!strncmp(action,"fw-shutter-safe-",16))return 4;
    if(!strncmp(action,"fw-auto-iso-max",15))return 3;
    if(!strncmp(action,"fw-auto-iso",11))return 2;
    return -1;
}
static int lut_strength = 100;
static int lut_draft;
static int lut_leave_dialog,lut_leave_target,lut_leave_option,lut_submit_failed,lut_saved_config;
static int lut_confirm_durable;
static int lut_exit_after_save;
/* Leave intent scheduled behind a queued/in-flight request: after the current
 * task completes, all remaining drafts flush and only full success honors
 * this target (1=quit to viewfinder, 2=return to menu). 0=none scheduled. */
static int lut_leave_flush_after;
/* Favorite feedback state, defined here because leave/switch paths above the
 * panel header include clear it. Distinct from lut_submit_failed. */
static int lut_favorite_notice;
static long long lut_apply_tick;
/* lut_origin_* is the last request the camera accepted, not a row number. */
static int lut_origin_selected,lut_origin_strength;
static struct nx_lut_tune lut_origin_tune;
static unsigned lut_fx,lut_base_fx,lut_origin_fx,lut_sent_fx;
static int tex_save(const char *look,unsigned fx);
static int texture_save_jpeg(void);
static int lut_reference_scene,lut_reference_original,lut_reference_press,lut_list_open,lut_list_cursor;
static int lut_fn_down;
/* SRW held-key guard: last OK/MENU/Fn release identity, matched against
 * the next press (X11 autorepeat is release+press with one timestamp). */
static unsigned srw_rel_code;
static unsigned long srw_rel_time;
static int srw_rel_valid;
/* Playback HUD animation/idle runs only while the SRW develop strip is
 * actually operable (set every tick in nxui_srw.h); see lut_panel gates. */
static int srw_hud_active;
#define NX_HUD_H 224
#define NX_CAROUSEL_H 240
#define NX_HUD_SLIM_H 160
#define NX_HUD_PEEK_H 58
#define NX_HUD_TUNE_H 344
#define NX_HUD_EDIT_H 304
#define NX_HUD_BADGE_H 86
static int lut_hud,lut_hud_drawer,lut_hud_group_menu;
/* Fullscreen theme "minimal" is a two-page presentation of layout 0: a live
 * viewfinder instrument and a group/style catalogue. It is not a floating HUD
 * and does not change the saved 0/1 layout value. */
static int lut_full_minimal,lut_full_catalog,lut_full_param_focus;
static int lut_full_group_scroll,lut_full_list_scroll,lut_full_group_cursor;
static int lut_reference_sample=1;
static int lut_keep_awake=1;
static int lut_live_panel(void){return lut_hud||lut_full_minimal;}
enum nx_hud_theme { NX_HUD_THEME_CLASSIC, NX_HUD_THEME_CAROUSEL, NX_HUD_THEME_SLIM };
static enum nx_hud_theme lut_carousel;
static int lut_hud_compact,lut_hud_peek;
static void lut_hud_enter(void);
static void lut_hud_begin_exit(int applying);
static int mfw_menu_launch_path(char *path,size_t size);
static void lut_panel_preview_shutdown(void);
static void nx_apply_hud_surface_style(void);
/* HUD live preview: a 150 ms debounce coalesces wheel/touch bursts into one
 * mailbox hot transaction. Zero until a card or value actually changes, so a
 * preview-off session never spawns the engine. lut_hud_preview_used records
 * that the RAM selection was re-pointed and must be restored on discard;
 * lut_hud_restore_off means the re-point replaced a stock (LUT-off) view, so
 * the undo pauses S2 and returns control to native liveview. */
static long long lut_hud_preview_due;
static unsigned lut_hud_preview_seq,lut_hud_preview_due_seq,lut_hud_preview_active_seq;
static int lut_hud_preview_used,lut_hud_restore_off;
static int lut_hud_restore_pending;
/* Read the runtime selection ("generation path strength"). The panel only
 * needs the current table path and strength; the engine keeps the strict
 * copy. Missing, truncated and malformed files all read as "no selection",
 * which the caller treats as a stock start. */
static int lut_hud_read_runtime_ex(char *path,size_t size,int *strength,unsigned *generation) {
    FILE *in=fopen("/var/run/nx300m-lut-selection","r");
    if(!in)return 0;
    char body[512];size_t bytes=fread(body,1,sizeof body-1,in);
    int extra=fgetc(in),failed=ferror(in);fclose(in);
    if(extra!=EOF||failed||!bytes)return 0;
    body[bytes]=0;
    if(strlen(body)!=bytes)return 0;
    char *fields[3],*p=body;int count=0;
    while(*p){
        while(*p==' '||*p=='\t'||*p=='\n'||*p=='\r')p++;
        if(!*p)break;
        if(count==3)return 0;
        fields[count++]=p;
        while(*p&&*p!=' '&&*p!='\t'&&*p!='\n'&&*p!='\r')p++;
        if(*p)*p++=0;
    }
    if(count<2)return 0;
    unsigned long parsed_generation=0;
    for(const char *d=fields[0];*d;d++){
        if(*d<'0'||*d>'9'||parsed_generation>429496729UL)return 0;
        parsed_generation=parsed_generation*10+(*d-'0');
    }
    size_t length=strlen(fields[1]);
    if(length<2||length>=size)return 0;
    memcpy(path,fields[1],length+1);
    int parsed=100;
    if(count==3){
        parsed=0;
        for(const char *d=fields[2];*d;d++){
            if(*d<'0'||*d>'9'||parsed>100)return 0;
            parsed=parsed*10+(*d-'0');
        }
        if(parsed>100)return 0;
    }
    *strength=parsed;
    if(generation)*generation=(unsigned)parsed_generation;
    return 1;
}
static int lut_hud_read_runtime(char *path,size_t size,int *strength) {
    return lut_hud_read_runtime_ex(path,size,strength,NULL);
}
static long long lut_hud_preview_last;
static int lut_hud_last_sent_valid,lut_hud_last_sent_selected,lut_hud_last_sent_strength;
static struct nx_lut_tune lut_hud_last_sent_tune;
static char lut_hud_restore_path[512];
static int lut_hud_restore_strength;
static void lut_hud_schedule_preview(void);
static void lut_hud_preview_tick(void);
static int lut_hud_start_preview(void);
static int lut_hud_start_restore(int browsing_stock);
static void lut_hud_request_menu_restore(void);
/* 16-slot group-local source-table prefetch, implemented in nxui_lut_panel.h
 * after the HUD helpers it needs. */
static void lut_prefetch_schedule(void);
static void lut_prefetch_cancel(void);
static void lut_prefetch_tick(long long now);
static void lut_prefetch_postpone(void);
static void lut_prefetch_summary(void);
static int lut_tab_start=-1;
static long long lut_reference_pressed_at;
static void resize_panel(void);
static struct nx_lut_tune lut_tune;
static int lut_edit, lut_field, lut_category, lut_category_focus, lut_reference_dirty=1;
/* UI-25 schedule: one clock drives painting, and reference rebuilds carry their
 * own due time so a slow rebuild can never block a number update. */
static long long lut_reference_due, lut_reference_final;
static int lut_toolbar_focus=-1;
static int lut_preview_shown=-1;
/* Card-recorded applied state, refreshed with the preview snapshot. With the
 * LUT off there is no real live preview to toggle; the control stays hidden. */
static int lut_preview_lut_applied;
static long long lut_preview_due,lut_preview_until;
static unsigned lut_preview_reads;
static int lut_brand[NXUI_MAX_LUT_CHOICES],lut_favorite[NXUI_MAX_LUT_CHOICES];
static const char *lut_categories[]={"全部","收藏","富士","奥巴","宾得","松下","理光","索尼","自制","胶片模拟"};
enum { NX_LUT_BUILTIN_CATEGORY_COUNT=sizeof lut_categories/sizeof *lut_categories,
       NX_LUT_CUSTOM_GROUP_MAX=32,
       NX_LUT_CUSTOM_GROUP_BASE=NX_LUT_BUILTIN_CATEGORY_COUNT,
       NX_LUT_CATEGORY_COUNT=NX_LUT_CUSTOM_GROUP_BASE+NX_LUT_CUSTOM_GROUP_MAX };
static uint32_t lut_custom_group_mask[NXUI_MAX_LUT_CHOICES];
static char lut_custom_group_id[NX_LUT_CUSTOM_GROUP_MAX][48];
static char lut_custom_group_label[NX_LUT_CUSTOM_GROUP_MAX][96];
static int lut_custom_group_count;
static int lut_category_count[NX_LUT_CATEGORY_COUNT];
/* Per-look edit drafts keyed by the stable look id, never by row order. Only
 * looks whose buffer differs from their persisted baseline occupy a slot. */
#define NX_LUT_DRAFT_MAX 64
struct nx_lut_look_draft { char key[64]; struct nx_lut_tune tune; unsigned fx; int strength,durability_pending; };
static struct nx_lut_look_draft lut_look_drafts[NX_LUT_DRAFT_MAX];
static int lut_look_draft_count;
static pid_t child;
/* Preview child retired after the UI deadline. It is reaped here but never
 * signalled: preview-hot owns its SmartFilter control chain. No new preview
 * starts until this PID is gone, so timed-out children cannot pile up. */
static pid_t lut_hud_retired;
static struct nx_lut_tune lut_base_tune;  /* persisted baseline of the selected look */
static int lut_base_strength;
/* Confirmed LUT requests are immutable snapshots: pending = confirmed and
 * waiting for dispatch, inflight = owned by the running child. Parameters are
 * copied at confirm time and never re-read from the live edit buffer. */
struct nx_lut_request { char key[64]; struct nx_lut_tune tune; unsigned fx; int strength,exit_after,is_off; unsigned generation; };
static struct nx_lut_request lut_request_pending;
static struct nx_lut_request lut_request_inflight;
static int lut_request_pending_valid,lut_request_inflight_valid;
static unsigned lut_request_serial;
static void lut_init_groups(void);
static void lut_step(int delta);
static void confirm_lut(int target);
static void lut_request_leave(int target);
static void lut_save_navigation(void);
static void lut_hud_name_cache_reset(void);
static int lut_field_supported(int field);
static int lut_in_group(int index);
static int lut_item_in_category(int index,int category);
static int lut_category_available(int group);
static int lut_custom_group_index(const char *group_id);
static void feature_snapshot(void);
static void feature_wireless_qr_clear(void);
static void message(const char *s);
static int lut_draft_slot(const char *key);
static int lut_current_dirty(void) {
    if(selected<=0)return 0;
    int slot=lut_draft_slot(recipes[selected].key);
    return lut_fx!=lut_base_fx||lut_strength!=lut_base_strength||memcmp(&lut_tune,&lut_base_tune,sizeof lut_tune)||
        (slot>=0&&lut_look_drafts[slot].durability_pending);
}
static int lut_has_changes(void) {
    return lut_current_dirty()||lut_look_draft_count>0;
}
static int lut_matches_applied(void) {
    return selected==lut_origin_selected&&(!selected||
        (lut_fx==lut_origin_fx&&lut_strength==lut_origin_strength&&!memcmp(&lut_tune,&lut_origin_tune,sizeof lut_tune)));
}
static int lut_runtime_matches_recipe(const char *path,const char *key) {
    const char *looks=strstr(path,"/looks/");
    if(!looks||!key||!*key)return 0;
    looks+=sizeof "/looks/"-1;
    size_t length=strlen(key);
    return !strncmp(looks,key,length)&&looks[length]=='/';
}
/* A repeated OK/Fn with no edits used to stage the same selection, rewrite the
 * same tune and choice slots, and sync the directory again. When the runtime
 * selection, the card choice and this session's applied state all describe the
 * same generation, that transaction has no observable effect. Keep the full
 * path for any draft, failed/unconfirmed save, running child, changed card or
 * changed runtime; only the confirmed-equivalent case becomes a no-op. */
static int lut_confirm_dedupe(int target) {
    const char *off=getenv("NX_LUT_CONFIRM_DEDUPE");
    if(off&&off[0]=='0'&&!off[1])return 0;
    if(!lut_mode||target<0||target>2)return 0;
    if(child||queue.commit_requested||queue.close_requested||lut_leave_dialog)return 0;
    if(target&&lut_look_draft_count)return 0;
    if(lut_submit_failed||lut_has_changes())return 0;
    /* Already stock: confirming again closes/saves without queueing another
     * LUT Off transaction. This matters on the stock panel where Save/OK is
     * still offered even though there is nothing new to apply. */
    if(selected==0&&lut_origin_selected==0&&!lut_preview_lut_applied&&
       !lut_hud_preview_used&&!lut_hud_retired&&
       (lut_preview_shown==NX_PREVIEW_OFF||lut_preview_shown==NX_PREVIEW_SUSPENDED)){
        struct nx_lut_choice current;
        if(!nx_lut_choice_read_root(root,&current)||!current.valid||!current.off)return 0;
        fprintf(stderr,"LUT_CONFIRM noop=1 reason=stock-already-applied key=__off target=%d\n",target);
        return 1;
    }
    if(!lut_hud||!lut_confirm_durable||selected<=0)return 0;
    if(lut_preview_shown!=NX_PREVIEW_ON||!lut_matches_applied())return 0;
    if(!strcmp(recipes[selected].key,"__off"))return 0;
    struct nx_lut_choice saved;memset(&saved,0,sizeof saved);
    if(!nx_lut_choice_read_root(root,&saved)||!saved.valid||saved.off)return 0;
    char runtime[512];int strength=100;unsigned generation=0;
    if(!lut_hud_read_runtime_ex(runtime,sizeof runtime,&strength,&generation))return 0;
    if(saved.generation!=generation||saved.strength!=(unsigned)strength)return 0;
    if(strength!=lut_strength||strcmp(saved.table,runtime))return 0;
    if(!lut_runtime_matches_recipe(runtime,recipes[selected].key))return 0;
    fprintf(stderr,"LUT_CONFIRM noop=1 reason=persisted-equivalent key=%s strength=%d target=%d\n",
        recipes[selected].key,lut_strength,target);
    return 1;
}
static void close_choice(void) {
    if (lut_mode && lut_has_changes() && !queue.close_requested) lut_request_leave(1);
    else queue.close_requested = 1;
}
static int lut_draft_slot(const char *key) {
    for(int i=0;i<lut_look_draft_count;i++)if(!strcmp(lut_look_drafts[i].key,key))return i;
    return -1;
}
static void lut_draft_drop(const char *key) {
    int slot=lut_draft_slot(key);
    if(slot<0)return;
    memmove(lut_look_drafts+slot,lut_look_drafts+slot+1,(size_t)(lut_look_draft_count-slot-1)*sizeof *lut_look_drafts);
    lut_look_draft_count--;
}
/* Write one draft to the card with the same atomic layout the engine reads.
 * Keys that cannot be a safe filename stay memory-only. */
static int lut_draft_persist_one(struct nx_lut_look_draft *draft) {
    int saved=nx_tune_preset_save(root,draft->key,&draft->tune,(unsigned)draft->strength);
    if(saved&&!tex_save(draft->key,draft->fx))saved=0;
    if(saved)draft->durability_pending=saved!=1;
    if(saved!=1)fprintf(stderr,"LUT_DRAFT_PERSIST key=%s saved=%d\n",draft->key,saved);
    return saved==1;
}
/* Persist every stashed draft; successfully saved ones leave the table. */
static int lut_drafts_flush(void) {
    int failed=0;
    for(int i=0;i<lut_look_draft_count;) {
        if(lut_draft_persist_one(&lut_look_drafts[i]))
            lut_draft_drop(lut_look_drafts[i].key);
        else {failed++;i++;}
    }
    return failed;
}
/* H2: the engine reported PERSIST-UNCONFIRMED — content was published by
 * rename but directory durability is unproven. Keep the request's own draft
 * with durability_pending so an identical retry performs a real write, and
 * never treat the save as confirmed. */
static void lut_draft_mark_unconfirmed(const struct nx_lut_request *request) {
    int slot;
    if(request->is_off||strchr(request->key,'/')||strstr(request->key,".."))return;
    slot=lut_draft_slot(request->key);
    if(slot<0) {
        if(lut_look_draft_count>=NX_LUT_DRAFT_MAX)return;
        slot=lut_look_draft_count++;
        snprintf(lut_look_drafts[slot].key,sizeof lut_look_drafts[slot].key,"%s",request->key);
    }
    lut_look_drafts[slot].tune=request->tune;lut_look_drafts[slot].strength=request->strength;
    lut_look_drafts[slot].fx=request->fx;
    lut_look_drafts[slot].durability_pending=1;
    if(!strcmp(recipes[selected].key,request->key))lut_draft=1;
}
static int lut_baseline_load(int index) {
    struct nx_lut_tune disk={{0}};unsigned strength=100;
    int saved=index>0&&nx_tune_load(root,recipes[index].key,&disk,&strength);
    nx_tex_read(root,index>0?recipes[index].key:"identity",&lut_base_fx);
    lut_base_tune=disk;lut_base_strength=(int)strength;
    return saved;
}
/* Stash the selected look's edit buffer when navigation moves elsewhere. A
 * buffer matching its persisted baseline removes any draft instead. */
static int lut_draft_stash(void) {
    if(!lut_mode||selected<=0)return 1;
    const char *key=recipes[selected].key;
    int slot=lut_draft_slot(key);
    if(lut_fx==lut_base_fx&&lut_strength==lut_base_strength&&!memcmp(&lut_tune,&lut_base_tune,sizeof lut_tune)&&
       !(slot>=0&&lut_look_drafts[slot].durability_pending)) {
        lut_draft_drop(key);return 1;
    }
    if(slot<0) {
        if(lut_look_draft_count>=NX_LUT_DRAFT_MAX) {
            /* Retain every edit if the card cannot accept the oldest one.
             * Navigation stays on the current buffer until saving can retry. */
            if(!lut_draft_persist_one(&lut_look_drafts[0])) {
                fprintf(stderr,"LUT_DRAFT_OVERFLOW retained key=%s\n",lut_look_drafts[0].key);
                message("草稿已满且保存未确认 · 请先保存或放弃调整");
                return 0;
            }
            lut_draft_drop(lut_look_drafts[0].key);
        }
        slot=lut_look_draft_count++;
        lut_look_drafts[slot].durability_pending=0;
        snprintf(lut_look_drafts[slot].key,sizeof lut_look_drafts[slot].key,"%s",key);
    }
    lut_look_drafts[slot].tune=lut_tune;lut_look_drafts[slot].strength=lut_strength;
    lut_look_drafts[slot].fx=lut_fx;
    return 1;
}
/* Keep the outgoing look's edit, then restore the incoming look's own draft
 * or its persisted values. Browsing never commits anything to the camera.
 * The persisted state is read once per switch and doubles as the baseline. */
static int lut_select_look(int index) {
    if(index==selected)return 1;
    if(!lut_draft_stash())return 0;
    selected=index;
    lut_baseline_load(index);lut_fx=lut_base_fx;
    int slot=index>0?lut_draft_slot(recipes[index].key):-1;
    if(slot>=0) {
        lut_tune=lut_look_drafts[slot].tune;lut_strength=lut_look_drafts[slot].strength;
        lut_fx=lut_look_drafts[slot].fx;
        fprintf(stderr,"LUT_DRAFT_RESTORE key=%s strength=%d values=%d,%d,%d,%d,%d,%d,%d\n",recipes[index].key,lut_strength,
            lut_tune.value[0],lut_tune.value[1],lut_tune.value[2],lut_tune.value[3],
            lut_tune.value[4],lut_tune.value[5],lut_tune.value[6]);
    } else {lut_tune=lut_base_tune;lut_strength=lut_base_strength;}
    lut_reference_dirty=1;
    if(!lut_current_dirty()&&selected>0)lut_draft_drop(recipes[selected].key);
    lut_draft=lut_current_dirty();
    lut_favorite_notice=0;
    return 1;
}
static int lut_request_index(const struct nx_lut_request *request) {
    for(int i=0;i<count;i++)if(!strcmp(recipes[i].key,request->key))return i;
    return -1;
}
/* Parameter identity only: exit intent and generation may differ on reuse. */
static int lut_request_same(const struct nx_lut_request *a,const struct nx_lut_request *b) {
    return a->fx==b->fx&&!strcmp(a->key,b->key)&&a->strength==b->strength&&a->is_off==b->is_off&&
        !memcmp(&a->tune,&b->tune,sizeof a->tune);
}
static int touch_x, touch_active;
static long long close_flag_check;
static struct nx_panel_input panel_input = {.ev_fd = -1};
static int busy_kind, child_fd = -1, output_len, child_timed_out, child_slow;
static pid_t mfw_retired_child;
static int mfw_child_readonly, mfw_child_preview, mfw_child_wireless, mfw_child_back_focus;
/* Streamed texture-sync protocol flags (see read_output): retained after
 * the bounded output buffer fills, cleared at every child spawn. */
static int mfw_tex_active, mfw_tex_pending, mfw_tex_timeout, mfw_tex_tail_len;
static char mfw_tex_tail[96];
#ifdef NX_S01_VM
static int mfw_child_s01;
static long long s01_close_at;
#endif
static long long mfw_cancel_started;
static long long child_started, lifetime;
static long long service_due;
static struct nx_services services;
static const char *net_dir = "/proc/net";
static int backend_phase, busy_recipe = -1, pipe_eof;
static char output[4096], status[384] = "选择配方以预览 · 关闭后保留当前会话设置";
static char menu_path[NXUI_PATH];
static char pending_menu[NXUI_PATH];
static volatile sig_atomic_t interrupted;
static Display *display;
static Window window, panel_parent;
static int screen, width, height, panel_parent_height, panel_focus_revert = RevertToPointerRoot;
static struct nk_context *ctx;
static void nx_apply_hud_surface_style(void) {
    if (!ctx) return;
    int translucent = lut_live_panel();
    if (translucent) {
        ctx->style.window.background = nk_rgba(0, 0, 0, 0);
        ctx->style.window.fixed_background = nk_style_item_color(nk_rgba(0, 0, 0, 0));
        ctx->style.window.border_color = nk_rgba(0, 0, 0, 0);
        ctx->style.window.border = 0;
    } else {
        ctx->style.window.background = nk_rgb(23, 24, 26);
        ctx->style.window.fixed_background = nk_style_item_color(nk_rgb(23, 24, 26));
    }
    if (display && window) {
        XSetWindowBackground(display, window, translucent ? 0UL : BlackPixel(display, screen));
        /* Settings may have painted opaque pixels outside the new HUD. Clear
         * the old footprint while it is still addressable, before shrinking. */
        if (xlib.surf && translucent != xlib.surf->translucent) {
            if(translucent)XClearWindow(display, window);
            xlib.surf->force_full = 1;
        }
    }
    if (xlib.surf) xlib.surf->translucent = translucent;
}
static XFont *hint_font;
static XFont *lut_hud_title_font,*lut_hud_slim_title_font,*lut_hud_card_font,*lut_hud_ui_font;
static const char *panel_font_source;
static const struct nk_user_font *panel_hint_font(void) {
    return hint_font?&hint_font->handle:ctx->style.font;
}
static int panel_visibility = VisibilityFullyObscured, panel_raise_retry, panel_yielded;
/* Do not rely on a window manager to restore input after this panel closes.
 * Stock windows can also raise themselves or reclaim focus during a transition.
 * Camera navigation arrives as X KeyPress; an invisible panel must yield it. */
static void request_s1_close(void) {
    /* Shutter/focus preemption discards local edits and yields immediately.
     * The discard scope is explicit: every per-look draft, not just the
     * displayed one. */
    panel_yielded = 1;
    lut_prefetch_cancel();
    lut_leave_dialog=lut_draft=0;lut_look_draft_count=0;
    queue.close_requested=1;
    nx_panel_input_hide(&panel_input);
}

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* High-frequency browsing state (selection steps, group focus, successful hot
 * previews) belongs to a bounded tmpfs log. fn-panel.sh redirects this
 * process's stderr to logs/fn-key.log, so an unconditional line per wheel step
 * is an SD write. Failures and explicit commits stay on stderr. Setting
 * NX_LUT_UI_LOG=0 keeps the old stderr behavior for a same-binary A/B. */
#define NX_LUT_UI_LOG_PATH "/var/run/nx300m-lut-ui.log"
#define NX_LUT_UI_LOG_MAX 32768
static int nx_ui_log_fd=-2;
static unsigned long nx_ui_log_bytes,nx_ui_log_lines;
static int nx_ui_log_open(void) {
    if(nx_ui_log_fd!=-2)return nx_ui_log_fd>=0;
    const char *configured=getenv("NX_LUT_UI_LOG");
    if(configured&&configured[0]=='0'&&!configured[1]){nx_ui_log_fd=-1;return 0;}
    const char *path=configured&&*configured?configured:NX_LUT_UI_LOG_PATH;
    nx_ui_log_fd=open(path,O_WRONLY|O_CREAT|O_APPEND|O_NOFOLLOW|O_CLOEXEC,0600);
    if(nx_ui_log_fd<0){nx_ui_log_fd=-1;return 0;}
    struct stat64 st;
    if(__fxstat64(3,nx_ui_log_fd,&st)||!S_ISREG(st.st_mode)||st.st_size>NX_LUT_UI_LOG_MAX){
        if(ftruncate(nx_ui_log_fd,0)){close(nx_ui_log_fd);nx_ui_log_fd=-1;return 0;}
        nx_ui_log_bytes=0;
    }else nx_ui_log_bytes=(unsigned long)st.st_size;
    return 1;
}
static void nx_ui_log(const char *fmt,...) {
    if(!nx_ui_log_open()){
        const char *configured=getenv("NX_LUT_UI_LOG");
        if(!configured||strcmp(configured,"0"))return;
        va_list ap;va_start(ap,fmt);
        vfprintf(stderr,fmt,ap);fputc('\n',stderr);
        va_end(ap);return;
    }
    char line[640];
    int prefix=snprintf(line,sizeof line,"%lld %ld ",now_ms(),(long)getpid());
    if(prefix<0||prefix>=(int)sizeof line)return;
    va_list ap;va_start(ap,fmt);
    int body=vsnprintf(line+prefix,sizeof line-(size_t)prefix,fmt,ap);
    va_end(ap);
    if(body<0)return;
    size_t length=(size_t)prefix+(size_t)body;
    if(length>sizeof line-2)length=sizeof line-2;
    line[length++]='\n';
    if(nx_ui_log_bytes+length>NX_LUT_UI_LOG_MAX){
        if(ftruncate(nx_ui_log_fd,0)){close(nx_ui_log_fd);nx_ui_log_fd=-1;return;}
        nx_ui_log_bytes=0;
        static const char rotated[]="# LUT UI RAM log rotated\n";
        ssize_t n=write(nx_ui_log_fd,rotated,sizeof rotated-1);
        if(n>0)nx_ui_log_bytes+=(unsigned long)n;
    }
    ssize_t written=write(nx_ui_log_fd,line,length);
    if(written>0){nx_ui_log_bytes+=(unsigned long)written;nx_ui_log_lines++;}
    else {close(nx_ui_log_fd);nx_ui_log_fd=-1;}
}
static void nx_ui_log_summary(void) {
    if(nx_ui_log_fd<0)return;
    fprintf(stderr,"LUT_UI_LOG highfreq=ram bytes=%lu lines=%lu\n",nx_ui_log_bytes,nx_ui_log_lines);
    close(nx_ui_log_fd);nx_ui_log_fd=-2;
}
static void panel_stage(const char *stage) {
    fprintf(stderr, "PANEL_STAGE pid=%ld name=%s at_ms=%lld\n", (long)getpid(), stage, now_ms());
}
/* Reuse a short-lived snapshot during input bursts. Only an active boot
 * transition schedules wakeups; settled menus stay idle between inputs. */
static int lut_refresh_preview(void) {
    long long tick=now_ms();
    if(lut_preview_shown>=0&&tick<lut_preview_due)return 0;
    int applied=0;
    int observed=nx_preview_state_ex(root,&applied);
    int changed=observed!=lut_preview_shown||applied!=lut_preview_lut_applied;
    lut_preview_lut_applied=applied;
    lut_preview_reads++;
    if(changed)fprintf(stderr,"LUT_PREVIEW_STATE state=%d label=%s\n",observed,nx_preview_label(observed));
    lut_preview_shown=observed;lut_preview_due=tick+500;
    if(changed&&observed==NX_PREVIEW_ON)lut_prefetch_schedule();
    if(live&&(observed==NX_PREVIEW_WAIT||observed==NX_PREVIEW_BUSY)) {
        if(!lut_preview_until)lut_preview_until=tick+60000;
    } else lut_preview_until=0;
    return changed;
}
static void panel_visibility_event(const XEvent *event) {
    panel_visibility = event->xvisibility.state;
    fprintf(stderr, "PANEL_VISIBILITY state=%d serial=%lu\n", panel_visibility, event->xany.serial);
}
static void panel_drain_visibility(void) {
    XEvent event;
    while (XCheckTypedWindowEvent(display, window, VisibilityNotify, &event)) panel_visibility_event(&event);
}
static int panel_is_stock_parent(Window candidate) {
    XClassHint hint; XWindowAttributes attributes;
    memset(&hint, 0, sizeof hint);
    int match = 0;
    if (XGetClassHint(display, candidate, &hint)) {
        match = (hint.res_name && (!strcmp(hint.res_name, "di-camera-app") || !strcmp(hint.res_name, "di-camera-app-nx300"))) ||
            (hint.res_class && (!strcmp(hint.res_class, "di-camera-app") || !strcmp(hint.res_class, "di-camera-app-nx300")));
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
    }
    if (!match || !XGetWindowAttributes(display, candidate, &attributes) || attributes.map_state != IsViewable ||
            attributes.class != InputOutput || attributes.depth != DefaultDepth(display, screen) ||
            attributes.width < height || attributes.height < width) return 0;
    panel_parent_height = attributes.height;
    return 1;
}
static Window panel_stock_in_stack(Window parent, unsigned depth) {
    Window tree_root, returned_parent, *children = NULL, found = None; unsigned count = 0;
    if (depth >= 4 || !XQueryTree(display, parent, &tree_root, &returned_parent, &children, &count)) return None;
    /* XQueryTree orders siblings bottom to top. Prefer the currently raised
     * stock window when a dismissed transient left X focus at PointerRoot. */
    for (unsigned i = count; i > 0 && found == None; i--) {
        XWindowAttributes attributes;
        Window candidate = children[i-1];
        if (!XGetWindowAttributes(display, candidate, &attributes) || attributes.map_state != IsViewable) continue;
        if (panel_is_stock_parent(candidate)) found = candidate;
        else found = panel_stock_in_stack(candidate, depth+1);
    }
    if (children) XFree(children);
    return found;
}
static Window panel_stock_parent(void) {
    Window candidate, focus; int revert;
    XGetInputFocus(display, &focus, &revert);
    candidate = focus;
    XErrorHandler old = XSetErrorHandler(nx_panel_input_ignore_error);
    Window found = None;
    const char *source = "focus";
    for (unsigned depth = 0; depth < 16 && candidate != None && candidate != PointerRoot &&
            candidate != RootWindow(display, screen); depth++) {
        if (panel_is_stock_parent(candidate)) { found = candidate; break; }
        Window tree_root, parent, *children = NULL; unsigned count;
        if (!XQueryTree(display, candidate, &tree_root, &parent, &children, &count)) break;
        if (children) XFree(children);
        candidate = parent;
    }
    /* An actual focused foreign dialog still owns the display. Only recover
     * through the stock window tree when X has no concrete focused client. */
    if (found == None && (focus == None || focus == PointerRoot || focus == RootWindow(display, screen))) {
        source = "stock-stack";
        found = panel_stock_in_stack(RootWindow(display, screen), 0);
    }
    fprintf(stderr, "PANEL_PARENT_LOOKUP source=%s focus=0x%lx stock=0x%lx\n", source, focus, found);
    /* The window queries above complete before returning their replies. */
    XSetErrorHandler(old);
    return found;
}
static void panel_window_trace(const char *stage) {
    /* The caller has fenced the map/focus request and drained visibility.
     * Avoid synchronous X11 metadata queries on an unobstructed opening. */
    if (!nx_cpu_timing && !panel_raise_retry && panel_visibility == VisibilityUnobscured) {
        fprintf(stderr, "PANEL_WINDOW stage=%s window=0x%lx visibility=%d previous=0x%lx\n",
            stage, window, panel_visibility, panel_input.previous_focus);
        return;
    }
    Window current, tree_root, parent, *children = NULL; unsigned count = 0, above = 0;
    int revert, found = 0; XWindowAttributes attributes;
    XErrorHandler old = XSetErrorHandler(nx_panel_input_ignore_error);
    XGetInputFocus(display, &current, &revert);
    if (current != None && current != PointerRoot) {
        char *name = NULL; XClassHint hint;
        memset(&hint, 0, sizeof hint);
        XFetchName(display, current, &name); XGetClassHint(display, current, &hint);
        fprintf(stderr, "PANEL_FOCUS_TARGET stage=%s window=0x%lx name=%.96s class=%.96s\n",
            stage, current, name ? name : "", hint.res_class ? hint.res_class : "");
        if (name) XFree(name);
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
    }
    memset(&attributes, 0, sizeof attributes);
    XGetWindowAttributes(display, window, &attributes);
    if (XQueryTree(display, panel_parent, &tree_root, &parent, &children, &count)) {
        for (unsigned i = 0; i < count; i++) {
            if (children[i] == window) {found = 1; continue;}
            if (found) {
                XWindowAttributes sibling;
                if (XGetWindowAttributes(display, children[i], &sibling) && sibling.map_state == IsViewable) above++;
            }
        }
        if (children) XFree(children);
    }
    XSetErrorHandler(old);
    fprintf(stderr, "PANEL_WINDOW stage=%s window=0x%lx map=%d visibility=%d focus=0x%lx previous=0x%lx mapped_above=%u depth=%d\n",
        stage, window, attributes.map_state, panel_visibility, current, panel_input.previous_focus, above, attributes.depth);
}
static int panel_show(void) {
    /* On first entry the hidden LUT draw has already built both the full
     * rotated image and its command history. Check before blit sets them
     * valid and increments presents. A remap can still hold a stale row. */
    int prepared_first = lut_mode && live && !xlib.surf->presents &&
        xlib.surf->image_valid && xlib.surf->rotated_ready &&
        !xlib.surf->force_full && xlib.surf->previous.size;
    panel_visibility = VisibilityFullyObscured;
    panel_input.unmapped = 0;
    XMapRaised(display, window);
    XSetClipMask(display, xlib.surf->gc, None);
    nk_xsurf_blit(window, xlib.surf, (unsigned)width, (unsigned)height);
    if (!prepared_first) {
        xlib.surf->image_valid = 0;
        xlib.surf->force_full = 1;
    }
    panel_stage("visible-draw-fence-begin");
    XSync(display, False);
    panel_drain_visibility();
    panel_window_trace("before-focus");
    /* XSync confirms request processing, not window visibility or LCD scanout.
     * A hidden window must not take the camera's keyboard focus. */
    if (panel_visibility != VisibilityUnobscured && !panel_raise_retry++) {
        panel_stage("entry-single-raise");
        XRaiseWindow(display, window); XSync(display, False);
        panel_drain_visibility();
        panel_window_trace("entry-retry");
        /* The focus fence also orders this repaint after the raise. */
        if (panel_visibility == VisibilityUnobscured)
            nk_xsurf_blit(window, xlib.surf, (unsigned)width, (unsigned)height);
    }
    if (panel_visibility != VisibilityUnobscured) return 0;
    {
        /* 刚才已向刚映射的窗口完整贴图并 XSync，清理 XMapRaised 触发的初始 Expose 避免重复全屏传图。 */
        XEvent expose_ev;
        while (XCheckTypedWindowEvent(display, window, Expose, &expose_ev)) {}
    }
    panel_stage("visible-draw-ready");
    panel_input.unmapped = panel_input.focus_restored = 0;
    XSetInputFocus(display, window, panel_focus_revert, CurrentTime);
    panel_stage("focus-fence-begin");
    XSync(display, False);
    panel_drain_visibility();
    panel_window_trace("after-focus");
    panel_stage("focus-ready");
    return panel_visibility == VisibilityUnobscured;
}
static int panel_camera_task_counts(int pid,unsigned *videosrc,unsigned *udd) {
    char path[64],line[128],tasks[128][sizeof "2147483647/comm"];
    snprintf(path,sizeof path,"/proc/%d/task",pid);
    DIR *directory=opendir(path);if(!directory)return 0;
    *videosrc=*udd=0;
    int ok=0,root_fd=dirfd(directory);
    /* Stock creates the liveview workers late. Read each batch backwards
     * and stop at the required minimum counts. Never reuse TIDs across polls. */
    for(;;){
        unsigned count=0;
        struct dirent *entry;
        errno=0;
        while(count<sizeof tasks/sizeof tasks[0] && (entry=readdir(directory))){
            if(entry->d_name[0]=='.')continue;
            size_t len=strlen(entry->d_name);
            if(len+sizeof "/comm">sizeof tasks[0])goto done;
            memcpy(tasks[count],entry->d_name,len);
            memcpy(tasks[count++]+len,"/comm",sizeof "/comm");
        }
        if(errno)goto done;
        if(!count){ok=1;break;}
        while(count){
            int fd=openat(root_fd,tasks[--count],O_RDONLY|O_CLOEXEC);
            if(fd<0)goto done;
            ssize_t n;
            do n=read(fd,line,sizeof line);while(n<0&&errno==EINTR);
            close(fd);
            if(n<=0||line[n-1]!='\n')goto done;
            line[n-1]=0;
            if(!strcmp(line,"videosrc"))++*videosrc;
            else if(!strcmp(line,"udd_intr_handle"))++*udd;
            if(*videosrc>=1&&*udd>=2){ok=1;goto done;}
        }
    }
done:
    closedir(directory);return ok;
}
/* LCD Playback accepts XF86Tools except on CMM. HDMI uses a separate family. */
static int panel_playback_has_return_key(uint32_t ui_state) {
    return (ui_state>=18&&ui_state<=26)||ui_state==28;
}
static int panel_liveview_snapshot(struct custom_key_context *context,uint32_t *ui_state,
        uint32_t *native_state,unsigned *videosrc,unsigned *udd,unsigned long long *task_us,int can_return) {
    uint32_t application=0,state=0,page=0,preview=0,native=0;
    *ui_state=*native_state=0;*videosrc=*udd=0;
    if(!custom_key_context_identity(context)||
       !custom_key_context_read(context,0x4c9c5c,&application,4)||application!=0x24c0b8||
       !custom_key_context_read(context,0x4c9c64,&state,4)||
       !custom_key_context_read(context,0x4de4d4,&page,4))return -1;
    *ui_state=page;
    /* A page transition may last many polls without any liveview workers.
     * Walk task/ only when this poll could show the panel or send a key. */
    if(state==0x4c9f04){
        if(!custom_key_context_read(context,0x4c9f04,&preview,4)||preview!=0x24c838||
           !custom_key_context_read(context,preview+0x34,&native,4))return -1;
        *native_state=native;
        /* Stock 1.15 uses 2231780, the ARM fixture uses 7. */
        if(native!=7&&native!=2231780)return 2;
    }else if(!can_return||state!=0x4da0f0||!panel_playback_has_return_key(page))return 0;
    unsigned long long before=nx_cpu_us();
    int scanned=panel_camera_task_counts(context->pid,videosrc,udd);
    *task_us+=nx_cpu_us()-before;
    if(!scanned)return -1;
    /* The page can change while reading the worker names. */
    uint32_t again;
    if(!custom_key_context_read(context,0x4c9c64,&again,4)||again!=state)return -1;
    if(state==0x4da0f0){
        if(!custom_key_context_read(context,0x4de4d4,&again,4)||again!=page)return -1;
        return 3;
    }
    if(*videosrc<1||*udd<2)return 2;
    if(!custom_key_context_read(context,0x4c9f04,&again,4)||again!=preview||
       !custom_key_context_read(context,preview+0x34,&again,4)||again!=native)return -1;
    return 1;
}
static int panel_send_stock_key(const char *name) {
    Window target;int revert;XWindowAttributes attributes;
    XGetInputFocus(display,&target,&revert);
    KeyCode code=XKeysymToKeycode(display,XStringToKeysym(name));
    if(!code||target==None||target==PointerRoot||target==window||
       !XGetWindowAttributes(display,target,&attributes)||attributes.map_state!=IsViewable){
        target=panel_parent;
        if(target==None||!XGetWindowAttributes(display,target,&attributes)||attributes.map_state!=IsViewable)
            return 0;
        XSetInputFocus(display,target,RevertToParent,CurrentTime);
    }
    int down=XTestFakeKeyEvent(display,code,True,0);
    int up=XTestFakeKeyEvent(display,code,False,0);
    XSync(display,False);
    fprintf(stderr,"PANEL_LIVEVIEW key=%s press_sent=%d release_sent=%d\n",name,down,up);
    return down&&up;
}
static int panel_liveview_ready_before_show(void) {
    struct custom_key_context context;long long started=now_ms(),deadline=started+4000;
    int opened=custom_key_context_open(&context),sent=0,last_status=INT_MIN;
    long long context_ms=now_ms()-started;
    unsigned long long task_us=0;
    uint32_t start_state=0,last_page=0,last_native=0;unsigned last_videosrc=0,last_udd=0;
    unsigned wait_attempt=0;
    if(!opened){
        fprintf(stderr,"PANEL_LIVEVIEW context=unavailable stage=%d errno=%d address=%08x\n",
            context.failure,context.error,context.failed_address);
        return 0;
    }
    custom_key_context_read(&context,0x4c9c64,&start_state,4);
    for(;;){
        uint32_t page=0,native=0;unsigned videosrc=0,udd=0;
        int status=panel_liveview_snapshot(&context,&page,&native,&videosrc,&udd,&task_us,
                                           !sent&&start_state==0x4da0f0);
        if(status==1){
            fprintf(stderr,"PANEL_LIVEVIEW ready elapsed_ms=%lld ui_state=%u native_state=%u videosrc=%u udd_intr_handle=%u returned=%d context_ms=%lld task_us=%llu polls=%u\n",
                now_ms()-started,page,native,videosrc,udd,sent,context_ms,task_us,wait_attempt+1);
            custom_key_context_close(&context);return 1;
        }
        if(status!=last_status||page!=last_page||native!=last_native||videosrc!=last_videosrc||udd!=last_udd)
            fprintf(stderr,"PANEL_LIVEVIEW waiting status=%d ui_state=%u native_state=%u videosrc=%u udd_intr_handle=%u elapsed_ms=%lld\n",
                status,page,native,videosrc,udd,now_ms()-started);
        last_status=status;last_page=page;last_native=native;last_videosrc=videosrc;last_udd=udd;
        if(status==3){
            if(!panel_send_stock_key("XF86Tools")){
                fprintf(stderr,"PANEL_LIVEVIEW return_key=unavailable\n");
                custom_key_context_close(&context);return 0;
            }
            sent=1;
        }
        if(interrupted||now_ms()>=deadline){
            fprintf(stderr,"PANEL_LIVEVIEW timeout elapsed_ms=%lld reason=%s\n",now_ms()-started,
                interrupted?"interrupted":"deadline");
            custom_key_context_close(&context);return 0;
        }
        struct timespec pause={0,(long)(wait_attempt<10?2:wait_attempt<20?5:20)*1000000};
        while(nanosleep(&pause,&pause)&&errno==EINTR) {}
        wait_attempt++;
    }
}
static void panel_check_visibility(void) {
    if (panel_input.unmapped || queue.close_requested || panel_visibility == VisibilityUnobscured) return;
    Window current; int revert;
    XGetInputFocus(display, &current, &revert);
    /* A native MENU transition can raise its window just after ours maps.
     * Retry once, only while we still own focus. Never fight a stock dialog
     * that has taken focus, and never maintain a periodic raise loop. */
    if (current == window && !panel_raise_retry++) {
        panel_stage("occlusion-single-raise");
        XRaiseWindow(display, window); XSync(display, False);
        panel_drain_visibility();
        panel_window_trace("occlusion-retry");
        if (panel_visibility == VisibilityUnobscured) {
            XSetClipMask(display, xlib.surf->gc, None);
            nk_xsurf_blit(window, xlib.surf, (unsigned)width, (unsigned)height);
            XFlush(display); return;
        }
    }
    panel_stage("yield-obscured");
    request_s1_close();
}
static void log_resources(const char *stage) {
    struct rusage usage;
    if (!getrusage(RUSAGE_SELF, &usage))
        fprintf(stderr, "PANEL_RESOURCE pid=%ld stage=%s user_us=%lld system_us=%lld maxrss_kb=%ld voluntary=%ld involuntary=%ld\n",
            (long)getpid(), stage,
            (long long)usage.ru_utime.tv_sec*1000000 + usage.ru_utime.tv_usec,
            (long long)usage.ru_stime.tv_sec*1000000 + usage.ru_stime.tv_usec,
            usage.ru_maxrss, usage.ru_nvcsw, usage.ru_nivcsw);
}
static long long uptime_elapsed_ms(const char *value, long long boot_ms) {
    char *end; double seconds;
    if (!value || boot_ms < 0) return -1;
    errno = 0; seconds = strtod(value, &end);
    if (errno || end == value || *end || !(seconds >= 0 && seconds <= boot_ms/1000.0)) return -1;
    return boot_ms - (long long)(seconds*1000);
}
static void on_signal(int sig) { (void)sig; interrupted = 1; }
/* A stuck X11 request must not retain this panel indefinitely. Do not call
 * Xlib from a signal handler; closing the client destroys its own window.
 * This bounds a client wait, not a hung kernel/display server. */
static void on_display_timeout(int sig) {
    static const char message[] = "PANEL_DISPLAY_TIMEOUT exit=124\n";
    (void)sig; write(STDERR_FILENO, message, sizeof message-1);
    kill(getpid(), SIGTERM); _exit(124);
}
static void on_child(int sig) { (void)sig; } /* interrupt select; waitpid stays in the main loop */
static void message(const char *s) { snprintf(status, sizeof status, "%s", s); dirty = 1; }
static void mfw_status_message(const char *s) {
    snprintf(mfw_status, sizeof mfw_status, "%s", s);
    message("");
    fprintf(stderr, "MFW status=%s\n", mfw_status);
    resize_panel();
}
static const char *base_name(const char *p) {
    const char *last = strrchr(p, '/'); return last ? last + 1 : p;
}
/* ---------- sleep guard during panel interaction ----------
 * The stock camera arms its 45 s power-off timer from UI activity. Editing a
 * LUT or a tune value is not stock UI activity, so the screen would dim and the
 * camera would sleep mid-choice. The fix goes through the stock
 * UI_Set_Power_Timer, never through vconftool: settings_runtime installs a
 * power-only Ecore select wrapper that polls this request file, and the UI
 * writes "pt 1" while the user is interacting and "pt 0" on exit. The loader's
 * own 45 s watchdog releases the timer when the file stops being renewed, so a
 * crashed panel cannot hold power on.
 *
 * The wrapper is armed lazily, once per process, by a fire-and-forget child:
 * the panel must never block on ptrace, and an unarmed camera (offline VM, a
 * read-only card) simply has no file to write to. */
static int service_power_armed,service_power_active,service_power_leased;
static long long service_power_tick,service_power_written,service_display_due;
static int service_display_result;
#define SERVICE_DISPLAY_MS 5000
/* Stock 1.15 libpmapi pm_change_state(Normal). On an already normal
 * display, power_manager resets its own LCD timeout. No persistent lock:
 * stopping these datagrams restores the stock timeout even on process death.
 * Use MSG_DONTWAIT so a full PM queue cannot block input. */
static void service_display_refresh(long long tick) {
    service_display_due=tick+SERVICE_DISPLAY_MS;
    if(panel_input.unmapped||queue.close_requested||panel_visibility==VisibilityFullyObscured)return;
    if(access("/var/run/nx300m-interval/lcd.ledger",F_OK)==0||errno!=ENOENT)return;
    const struct sockaddr_un pm={.sun_family=AF_UNIX,.sun_path="/tmp/pm_sock"};
    const int32_t request[5]={0,2,0,(int32_t)getpid(),0};
    int fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_CLOEXEC,0);
    int sent=fd>=0&&sendto(fd,request,sizeof request,MSG_DONTWAIT|MSG_NOSIGNAL,
        (const struct sockaddr *)&pm,sizeof pm)==(ssize_t)sizeof request;
    int result=sent?1:-errno;
    if(fd>=0)close(fd);
    if(result!=service_display_result){
        fprintf(stderr,"PANEL_DISPLAY normal_sent=%d errno=%d\n",sent,sent?0:-result);
        service_display_result=result;
    }
    XResetScreenSaver(display);
    XFlush(display);
}
#define SERVICE_POWER_RENEW_MS 20000
#define SERVICE_POWER_LIMIT_MS 180000
/* Synchronous lease helpers must not inherit the main loop's display alarm:
 * a slow card can take longer than five seconds to reconcile or release. */
static void service_power_timer_stop(struct itimerval *saved) {
    struct itimerval off;
    memset(&off,0,sizeof off);
    if(setitimer(ITIMER_REAL,&off,saved))memset(saved,0,sizeof *saved);
}
static void service_power_timer_restore(const struct itimerval *saved) {
    if(saved&&(saved->it_value.tv_sec||saved->it_value.tv_usec||
               saved->it_interval.tv_sec||saved->it_interval.tv_usec))
        setitimer(ITIMER_REAL,saved,NULL);
}
static void service_power_arm(void) {
    if(service_power_armed)return;
    service_power_armed=1;
    /* NX300M_MFW_RAM_BASE is the PARENT of a staged service (<base>/runtime,
     * <base>/state); ram-stage.sh sets it that way and start_mfw_action reads
     * it the same. An unstaged launch has no base and root already is the
     * service tree. The loader sits next to nxui in bin/. */
    char path[NXUI_PATH];
    const char *base=getenv("NX300M_MFW_RAM_BASE");
    char service[NXUI_PATH];
    if(base&&*base) {
        if(!nx_mod_root_valid(base)||
           snprintf(service,sizeof service,"%s/runtime",base)>=(int)sizeof service)return;
    } else snprintf(service,sizeof service,"%s",root);
    if(!nx_mod_root_valid(service))return;
    if(snprintf(path,sizeof path,"%s/bin/settings_runtime.arm",service)>=(int)sizeof path)return;
    if(access(path,X_OK)){fprintf(stderr,"PANEL_POWER loader unavailable errno=%d\n",errno);return;}
    pid_t parent=getpid(),pid=fork();
    if(pid<0)return;
    if(!pid) {
        if(prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent)_exit(125);
        if(fork())_exit(0);
        setsid();
        if(display)close(ConnectionNumber(display));
        dup2(STDERR_FILENO,STDOUT_FILENO);
        execl(path,"settings_runtime.arm","--power-only","1",(char *)NULL);
        fprintf(stderr,"PANEL_POWER loader exec failed errno=%d\n",errno);
        _exit(127);
    }
    struct itimerval timer;service_power_timer_stop(&timer);
    int status;pid_t done;
    do done=waitpid(pid,&status,0); while(done<0&&errno==EINTR);
    service_power_timer_restore(&timer);
}
static void service_power_write(int on,long long tick) {
    char body[112];
    int n;
    if(on) {
        /* Direct fallback only. Use the same boot clock and process identity
         * as the lease manager, without opening the camera's memory. */
        struct custom_key_context camera;
        if(!custom_key_context_find(&camera)||!custom_key_context_identity(&camera))return;
        unsigned long up=0;
        FILE *clock_file=fopen("/proc/uptime","r");
        if(!clock_file)return;
        int read_ok=fscanf(clock_file,"%lu",&up);
        fclose(clock_file);
        if(read_ok!=1||!up)return;
        n=snprintf(body,sizeof body,"pt 1 %lld %lu %d %s\n",tick,up+45,camera.pid,camera.start);
    } else n=snprintf(body,sizeof body,"pt 0 %lld\n",tick);
    if(n<=0||n>=(int)sizeof body||!nx_atomic_text_write("/var/run","nx300m-settings-request",body,(size_t)n))
        fprintf(stderr,"PANEL_POWER request failed on=%d errno=%d\n",on,errno);
}
/* I01 lease coordination. Other holders (interval daemon, temporary
 * keep-awake) share the same pt request channel through
 * interval_power.sh leases. A blind "pt 0" on panel exit would cut
 * their hold until their next renewal (<=15 s), so when the manager
 * script is installed the panel holds its own panel-<pid> lease
 * (owner-checked against this process, renewed with the pt renewals)
 * and releases through the script's reconcile, which writes pt 0 only
 * when no holder remains. Without the script the direct pt writes
 * below are the whole behaviour, exactly as before. */
static int service_power_lease_path(char *path,size_t size) {
    const char *base=getenv("NX300M_MFW_RAM_BASE");
    char service[NXUI_PATH];
    if(base&&*base) {
        if(!nx_mod_root_valid(base)||
           snprintf(service,sizeof service,"%s/runtime",base)>=(int)sizeof service)return 0;
    } else snprintf(service,sizeof service,"%s",root);
    if(!nx_mod_root_valid(service))return 0;
    return snprintf(path,size,"%s/mfw-interval-power.sh",service)<(int)size&&access(path,R_OK)==0;
}
/* Acquisition can spend seconds checking the stock consumer. Collect it
 * without blocking input, and serialize release behind this same holder. */
static pid_t service_power_job;
static void service_power_collect(int wait) {
    if(!service_power_job)return;
    int status=0;
    pid_t done;
    do done=waitpid(service_power_job,&status,wait?0:WNOHANG);while(done<0&&errno==EINTR);
    if(!done)return;
    service_power_job=0;
    if(done>0&&WIFEXITED(status)&&WEXITSTATUS(status)==0)service_power_leased=1;
    else if(!wait&&service_power_active){
        service_power_write(1,now_ms());
        service_power_arm();
    }
}
static int service_power_lease(const char *op) {
    if(service_power_job)return 1;
    char path[NXUI_PATH],holder[32],pid_text[16];
    if(!service_power_lease_path(path,sizeof path))return 0;
    snprintf(holder,sizeof holder,"panel-%d",(int)getpid());
    snprintf(pid_text,sizeof pid_text,"%d",(int)getpid());
    pid_t parent=getpid(),pid=fork();
    if(pid<0)return 0;
    if(!pid) {
        if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent)_exit(125);
        char *slash=strrchr(path,'/');
        if(slash){*slash=0;setenv("NX300M_MOD_ROOT",path,1);*slash='/';}
        int devnull=open("/dev/null",O_RDWR);
        if(devnull>=0){dup2(devnull,0);dup2(devnull,1);dup2(devnull,2);}
        if(!strcmp(op,"acquire")&&display)close(ConnectionNumber(display));
        if(!strcmp(op,"acquire"))
            execl("/bin/sh","sh",path,"acquire",holder,"90",pid_text,(char *)0);
        else
            execl("/bin/sh","sh",path,"release",holder,(char *)0);
        _exit(127);
    }
    if(!strcmp(op,"acquire")){service_power_job=pid;return 1;}
    struct itimerval timer;service_power_timer_stop(&timer);
    int status=0;pid_t done;
    do done=waitpid(pid,&status,0); while(done<0&&errno==EINTR);
    service_power_timer_restore(&timer);
    return done==pid&&WIFEXITED(status)&&WEXITSTATUS(status)==0;
}
static int service_power_lease_held(void) {
    /* 1 when the lease manager reports any valid holder, 0 when none,
     * -1 when the manager cannot be asked. Used only on the release
     * fallback path, where our own acquire never succeeded. */
    char path[NXUI_PATH];int fds[2],status;char buf[256];size_t total=0;ssize_t n;
    if(!service_power_lease_path(path,sizeof path))return -1;
    if(pipe(fds))return -1;
    pid_t parent=getpid(),pid=fork();
    if(pid<0){close(fds[0]);close(fds[1]);return -1;}
    if(!pid) {
        if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent)_exit(125);
        char *slash=strrchr(path,'/');
        if(slash){*slash=0;setenv("NX300M_MOD_ROOT",path,1);*slash='/';}
        int devnull=open("/dev/null",O_RDWR);
        if(devnull>=0){dup2(devnull,0);dup2(devnull,2);}
        dup2(fds[1],1);close(fds[0]);close(fds[1]);
        execl("/bin/sh","sh",path,"status",(char *)0);
        _exit(127);
    }
    close(fds[1]);
    struct itimerval timer;service_power_timer_stop(&timer);
    while(total<sizeof buf-1&&(n=read(fds[0],buf+total,sizeof buf-1-total))>0)total+=(size_t)n;
    close(fds[0]);buf[total]=0;
    pid_t done;
    do done=waitpid(pid,&status,0); while(done<0&&errno==EINTR);
    service_power_timer_restore(&timer);
    if(done<0||!WIFEXITED(status)||WEXITSTATUS(status)!=0)return -1;
    if(strstr(buf,"power_leases=on"))return 1;
    if(strstr(buf,"power_leases=off"))return 0;
    return -1;
}
static void service_power_renew(long long tick) {
    service_power_written=tick;
    if(!service_power_lease("acquire")){
        service_power_write(1,tick);
        service_power_arm();
    }
}
static void service_power_touch(void) {
    if(lut_mode&&!lut_keep_awake)return;
    long long tick=now_ms();
    service_power_tick=tick;
    if(!service_power_active){
        service_power_active=1;
        service_display_due=0;
        service_power_renew(tick);
    }
}
static void service_power_release(void) {
    if(!service_power_active)return;
    service_power_active=0;
    if(service_power_job){
        struct itimerval timer;
        service_power_timer_stop(&timer);
        service_power_collect(1);
        service_power_timer_restore(&timer);
    }
    /* A failed acquisition may have used the direct fallback. Don't
     * cancel another holder when its status cannot be established. */
    char path[NXUI_PATH];
    if(service_power_lease_path(path,sizeof path)) {
        int was_leased=service_power_leased;
        int released=service_power_lease("release");
        service_power_leased=0;
        if(!released||was_leased||service_power_lease_held()!=0)return;
    }
    service_power_leased=0;
    service_power_write(0,now_ms());
}
static long long service_power_due(long long tick) {
    long long renew=service_power_written+SERVICE_POWER_RENEW_MS;
    if(service_power_job&&renew<=tick)renew=tick+250;
    if(lut_mode&&live)return service_display_due<renew?service_display_due:renew;
    long long idle=service_power_tick+SERVICE_POWER_LIMIT_MS;
    return renew<idle?renew:idle;
}
static void service_power_update(long long tick) {
    if(!service_power_active)return;
    service_power_collect(0);
    /* A visible LUT panel remains interactive even while comparing
     * a static scene. The idle limit still applies outside live LUT. */
    if(panel_input.unmapped || (!(lut_mode&&live)&&tick-service_power_tick>=SERVICE_POWER_LIMIT_MS)) {
        service_power_release();
        return;
    }
    if(lut_mode&&live&&tick>=service_display_due)service_display_refresh(tick);
    if(tick>=service_power_written+SERVICE_POWER_RENEW_MS&&!service_power_job)
        service_power_renew(tick);
}
static int services_visible(void) {
    int i;
    if (!menu) return 0;
    for (i = page*6; i < item_count && i < page*6+6; i++)
        if (!strcmp(base_name(items[i].command), "telnet_toggle.sh")) return 1;
    return 0;
}
static void refresh_services(int force) {
    struct nx_services next; char label[192];
    if (!force && (!services_visible() || now_ms() < service_due)) return;
    nx_services_read(&next, net_dir);
    service_due = now_ms() + 1000;
    if (!nx_services_equal(&services, &next)) {
        services = next; dirty = 1;
        nx_services_label(&services, label, sizeof label);
        fprintf(stderr, "SERVICES known=%d telnet=%d ftp=%d label=%s\n", services.known, services.telnet, services.ftp, label);
    }
}
static void preview_status(void) {
    if (lut_mode && !lut_matches_applied() && !queue.close_requested)
        snprintf(status, sizeof status, "已选择 %s · 按 OK 应用", recipes[selected].label);
    else if (child && busy_kind == 1 && queue.desired >= 0 && queue.desired != queue.running)
        snprintf(status, sizeof status, "已选择 %s · 等待当前预览完成", recipes[queue.desired].label);
    else if (child && busy_kind == 1 && busy_recipe >= 0)
        snprintf(status, sizeof status, "%s：%s", backend_phase == 2 ? "正在确认预览" : "正在应用", recipes[busy_recipe].label);
    else snprintf(status, sizeof status, "%s：%s", live ? "准备预览" : "演示选择", recipes[selected].label);
    dirty = 1;
}
static int checked(const char *name) {
    const char *base = base_name(name);
    char path[NXUI_PATH];
    /* This is the existing instruction wheel lock, separate from the physical
     * mode dial. Other acknowledged controls use explicit actions, not markers. */
    if (!strcmp(base, "toggle_dial_lock.sh")) {
        FILE *f = fopen("/var/run/nx300m-dial-lock", "r");
        if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) { fclose(f); return v == 1; } fclose(f); }
        return 0;
    }
    snprintf(path, sizeof path, "%s/auto/%s", root, base);
    return access(path, F_OK) == 0;
}
static int lut_hud_strip_height(void) {
    return lut_carousel==NX_HUD_THEME_SLIM?NX_HUD_SLIM_H:lut_carousel?NX_CAROUSEL_H:NX_HUD_H;
}
static void resize_panel(void) {
    int next_width = mfw_quick ? 560 : 800;
    if (next_width > panel_parent_height) next_width = panel_parent_height;
    int hud_height = lut_hud_drawer ? NX_HUD_EDIT_H : lut_hud_group_menu ? NX_HUD_TUNE_H :
        lut_hud_compact ? NX_HUD_BADGE_H : lut_hud_strip_height();
    if(lut_hud_peek)hud_height=NX_HUD_PEEK_H;
    int next = mfw_services ? (mfw_quick ? 240 : mfw_preview>=3?480:(*mfw_status ? 400 : mfw_preview?312:264))
                            : (menu ? 336 : (lut_mode ? (lut_hud ? hud_height : 480) : 216));
    if (next > DisplayWidth(display, screen)) next = DisplayWidth(display, screen);
    dirty = 1;
    if (next == height && next_width == width) return;
    height = next; width = next_width;
    /* x=0 is the physical bottom edge after the panel rotation; the window
     * height alone decides how much of the viewfinder stays uncovered. */
    XMoveResizeWindow(display, window, mfw_quick ? (DisplayWidth(display,screen)-height)/2 : 0, (panel_parent_height-width)/2,
        (unsigned)height, (unsigned)width);
    /* Resize only our CPU image alongside the native window. */
    nk_xsurf_resize(xlib.surf, (unsigned)width, (unsigned)height);
    /* A size change invalidates the retained damage history even when the
     * surface dimensions happen to match (the first draw of a short panel can
     * otherwise diff against the pre-resize command list and upload only a
     * sliver). Repaint the whole surface once. */
    xlib.surf->force_full=1;
    dirty = 1;
}
#include "nxui_prefs.h"
static int tex_save(const char *look,unsigned fx) {
    unsigned disk;
    if(nx_tex_read_raw(nx_ui_data_root(),look,&disk)>=0&&disk==fx)return 1;
    char name[96],value[16];
    snprintf(name,sizeof name,"texture-%s",look);
    snprintf(value,sizeof value,"%u\n",fx);
    return nx_ui_pref_write(name,value);
}
static int load_menu(const char *source) {
    static struct nx_item pending[NXUI_MAX_ITEMS];
    char next[NXUI_PATH]; int n;
    if (!nx_menu_path(root, source, next, sizeof next) ||
        (n = nx_load_menu(next, pending, NXUI_MAX_ITEMS)) <= 0) {
        message("菜单读取失败 · 详情见日志"); return 0;
    }
    memcpy(items, pending, (size_t)n * sizeof *items);
    snprintf(menu_path, sizeof menu_path, "%s", next);
    item_count = n; page = 0; menu = 1;
    fprintf(stderr, "MENU file=%s items=%d\n", menu_path, item_count);
    resize_panel(); return 1;
}
static int blend_name_valid(const char *name) {
    if (strlen(name) != 25 || strncmp(name, "nx-blend-", 9)) return 0;
    for (int i=9;i<25;i++) if (!((name[i]>='0'&&name[i]<='9')||(name[i]>='a'&&name[i]<='f'))) return 0;
    return 1;
}
static int blend_name_compare(const void *a,const void *b) {
    return strcmp((const char *)a,(const char *)b);
}
static void blend_label(const char *key,char *label,size_t size) {
    char path[NXUI_PATH],line[256],a[64]="",b[64]="";unsigned percent=50;
    snprintf(path,sizeof path,"%s/looks/%.25s/blend.txt",root,key);
    FILE *in=fopen(path,"r");
    if (in) {
        while (fgets(line,sizeof line,in)) {
            line[strcspn(line,"\r\n")]=0;
            if (!strncmp(line,"a=",2)) snprintf(a,sizeof a,"%.63s",line+2);
            else if (!strncmp(line,"b=",2)) snprintf(b,sizeof b,"%.63s",line+2);
            else if (!strncmp(line,"percent_b=",10)) {
                char *end;unsigned long value=strtoul(line+10,&end,10);
                if (end!=line+10&&!*end&&value<=100) percent=(unsigned)value;
            }
        }
        fclose(in);
    }
    if (*a&&*b) snprintf(label,size,"混合 %.63s + %.63s %u%%",a,b,percent);
    else snprintf(label,size,"混合 %.25s",key);
    label[size-1]=0;
}
/* Blend outputs have generated directories rather than looks.txt rows. Append
 * them after the deployed catalogue so a restored blend selection still maps
 * to a visible panel entry. */
static void load_blend_choices(void) {
    char directory[NXUI_PATH],names[NXUI_MAX_LUT_CHOICES][32];int found=0;
    if (snprintf(directory,sizeof directory,"%s/looks",root)>=(int)sizeof directory) return;
    DIR *dir=opendir(directory);if (!dir) return;
    struct dirent *entry;
    while ((entry=readdir(dir))&&found<NXUI_MAX_LUT_CHOICES)
        if (blend_name_valid(entry->d_name)) strcpy(names[found++],entry->d_name);
    closedir(dir);
    qsort(names,found,sizeof names[0],blend_name_compare);
    for (int i=0;i<found&&count<NXUI_MAX_LUT_CHOICES;i++) {
        int duplicate=0;
        for (int k=0;k<count;k++) if (!strcmp(recipes[k].key,names[i])) {duplicate=1;break;}
        if (duplicate) continue;
        char table[NXUI_PATH];struct stat64 state;
        if (snprintf(table,sizeof table,"%s/looks/%.25s/table.d4lut",root,names[i])>=(int)sizeof table||
            __lxstat64(3,table,&state)||!S_ISREG(state.st_mode)||S_ISLNK(state.st_mode)) continue;
        struct nx_recipe *recipe=&recipes[count++];
        memset(recipe,0,sizeof *recipe);
        snprintf(recipe->key,sizeof recipe->key,"%.25s",names[i]);
        blend_label(names[i],recipe->label,sizeof recipe->label);
    }
}
/* Wireless-import catalogue refresh (W04): the remote backend atomically
 * rewrites this RAM file (16 lowercase hex order_version + newline) after
 * every committed looks.txt publish. The panel only ever reads this
 * /var/run file on a 1 s cadence from its event loop -- never the SD
 * catalogue -- and reloads looks.txt solely when the version changes.
 * The path/root captured at panel open are reused, so a RAM-staged
 * runtime (root = RAM runtime, catalogue = SD data root) and a direct SD
 * launch resolve identically. */
extern int __fxstat64(int, int, struct stat64 *);
#define NX_LUT_CATALOG_CHANGED_PATH "/var/run/nx300m-lut-catalog.changed"
#define NX_LUT_CATALOG_CHECK_MS 1000
static char lut_catalog_path[NXUI_PATH];
static char lut_catalog_seen[17];
static long long lut_catalog_check_due;
static int lut_catalog_read_version(char version[17]) {
    int fd=open(NX_LUT_CATALOG_CHANGED_PATH,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return 0;
    struct stat64 state;
    if(__fxstat64(3,fd,&state)||!S_ISREG(state.st_mode)){close(fd);return 0;}
    char buffer[64];size_t used=0;int ok=1;
    while(used<sizeof buffer-1){
        ssize_t got=read(fd,buffer+used,sizeof buffer-1-used);
        if(got<0){if(errno==EINTR)continue;ok=0;break;}
        if(!got)break;
        used+=(size_t)got;
    }
    if(ok&&used<sizeof buffer-1){char probe;ok=read(fd,&probe,1)==0;}
    else ok=0;
    close(fd);
    if(!ok||used<16||used>17)return 0;
    if(memchr(buffer,'\0',used))return 0;
    for(int i=0;i<16;i++){
        char c=buffer[i];
        if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return 0;
    }
    if(used==17&&buffer[16]!='\n'&&buffer[16]!='\r')return 0;
    memcpy(version,buffer,16);version[16]=0;
    return 1;
}
/* Snapshot the current signal at panel open, before the catalogue load,
 * so an import landing during that load still refreshes afterwards while
 * an already-visible import from before the open does not reload twice. */
static void lut_catalog_note_current(void) {
    char version[17];
    lut_catalog_seen[0]=0;
    if(lut_catalog_read_version(version))snprintf(lut_catalog_seen,sizeof lut_catalog_seen,"%s",version);
    lut_catalog_check_due=now_ms()+NX_LUT_CATALOG_CHECK_MS;
}
/* This only reads the catalogue and choice. Loading the adapter, restoring a
 * saved look and synchronizing preview belong to explicit control events. */
static int load_lut_choices(const char *path) {
    int n = nx_load_recipes(path, recipes+1, NXUI_MAX_LUT_LOOKS);
    if (n < 0) return 0;
    memset(recipes, 0, sizeof *recipes);
    strcpy(recipes[0].key, "__off"); strcpy(recipes[0].label, "关");
    count = n+1;
    load_blend_choices();
    lut_hud_name_cache_reset();
    selected = lut_draft = lut_edit = lut_category_focus = 0; lut_strength = 100;lut_toolbar_focus=-1;
    lut_preview_shown=-1;lut_preview_lut_applied=nx_preview_lut_applied(root);
    lut_preview_due=lut_preview_until=0;
    memset(&lut_tune,0,sizeof lut_tune);
    nx_queue_init(&queue);
    snprintf(status, sizeof status, "当前选择：关 · 原厂拍摄");
    char session[NXUI_PATH] = "";
    FILE *in = fopen("/var/run/nx300m-lut-selection-session", "r");
    int session_present=in!=NULL;
    if(in){if(!fgets(session,sizeof session,in))session[0]=0;fclose(in);}
    session[strcspn(session,"\r\n")]=0;
    int own_session=session_present&&!strcmp(session,root);
    FILE *selection = (!session_present||own_session)?fopen("/var/run/nx300m-lut-selection", "r"):NULL;
    int saved = 0;
    /* The saved card record is read through the same dual-slot store as the
     * engine, boot and cache protection: a damaged or empty record is not a
     * selection at all, and a valid Off stays Off instead of matching a
     * stale table path by accident. */
    struct nx_lut_choice saved_choice; memset(&saved_choice,0,sizeof saved_choice);
    int have_saved = 0;
    if (!selection && !own_session) {
        saved = 1;
        have_saved = nx_lut_choice_read_root(root,&saved_choice);
    }
    int matched=0;
    char table[256]=""; unsigned int strength=100;
    if (selection) {
        unsigned int generation;
        if (fscanf(selection, "%u %255s %u", &generation, table, &strength) < 2) table[0]=0;
        fclose(selection);
    } else if (have_saved && saved_choice.valid && !saved_choice.off) {
        snprintf(table, sizeof table, "%s", saved_choice.table);
        strength = saved_choice.strength;
    }
    if (table[0]) {
        char candidate[256], base_id[64]="";
        char *slash=strrchr(table,'/');
        if(!strncmp(table,root,strlen(root))&&table[strlen(root)]=='/'&&slash && !strcmp(slash,"/table.d4lut")) {
            char meta[512];snprintf(meta,sizeof meta,"%.*s/tune.txt",(int)(slash-table),table);
            nx_tune_read(meta,base_id,&lut_tune,NULL);
        }
        for (int i = 1; i < count; i++) {
            int length = snprintf(candidate, sizeof candidate, "%s/looks/%.63s/table.d4lut", root, recipes[i].key);
            if (length < 0 || length >= (int)sizeof candidate) continue;
            if (!strcmp(table, candidate) || !strcmp(base_id,recipes[i].key)) {
                selected = i; matched=1; lut_strength = strength <= 100 ? (int)strength : 100;
                snprintf(status, sizeof status, "%s %s · 强度 %d%%%s", saved ? "上次选择" : "当前选择",
                    recipes[i].label, lut_strength, saved ? " · 按 OK 应用" : "");
                break;
            }
        }
    }
    /* Direct tables mean zero adjustments, including when a different preset
     * has since been saved with Fn. Never infer the active parameters from
     * that preset. Snapshot the camera choice before restoring edit drafts. */
    lut_origin_selected=saved?-1:selected;
    lut_origin_strength=lut_strength;lut_origin_tune=lut_tune;
    if(saved&&!matched)lut_origin_selected=-1;
    /* Fn saves a preset without changing the active table. Show that preset
     * on entry while keeping the camera snapshot above separate. */
    if(lut_baseline_load(selected)){lut_tune=lut_base_tune;lut_strength=lut_base_strength;}
    /* The persisted card state is the tuning baseline; a surviving draft from
     * an earlier panel visit still wins for its own look. */
    lut_origin_fx=lut_fx=lut_base_fx;
    if(selected>0) {
        int slot=lut_draft_slot(recipes[selected].key);
        if(slot>=0) {lut_fx=lut_look_drafts[slot].fx;lut_tune=lut_look_drafts[slot].tune;lut_strength=lut_look_drafts[slot].strength;}
    }
    lut_init_groups();
    lut_category=selected?lut_brand[selected]:0;
    char category_file[NXUI_PATH],category_text[64]="";int category_value=-1;
    snprintf(category_file,sizeof category_file,"%s/.state/lut-category",root);
    FILE *category_in=fopen(category_file,"r");
    if(category_in){if(fgets(category_text,sizeof category_text,category_in))category_text[strcspn(category_text,"\r\n")]=0;fclose(category_in);}
    char *category_end=NULL;long category_number=strtol(category_text,&category_end,10);
    if(category_end&&category_end!=category_text){while(*category_end==' '||*category_end=='\t')category_end++;if(!*category_end)category_value=(int)category_number;}
    else {int custom_group=lut_custom_group_index(category_text);if(custom_group>=0)category_value=NX_LUT_CUSTOM_GROUP_BASE+custom_group;}
    if(selected&&category_value>=0&&category_value<NX_LUT_CATEGORY_COUNT&&
       lut_category_available(category_value)&&lut_item_in_category(selected,category_value))lut_category=category_value;
    /* The remembered group/page must never highlight a different row or hide
     * the current look on entry. Opening the panel is not an apply operation. */
    lut_tab_start=-1;
    lut_draft=lut_current_dirty();
    lut_leave_dialog=lut_submit_failed=0;lut_list_open=1;lut_saved_config=saved;
    lut_confirm_durable=0;
    lut_list_cursor=0;for(int i=1;i<selected;i++)if(lut_in_group(i))lut_list_cursor++;
    lut_reference_dirty=1;
    const char *notice = getenv("NXUI_LUT_NOTICE");
    if (notice && *notice) snprintf(status, sizeof status, "%s", notice);
    fprintf(stderr, "LUT_ENTRY index=%d key=%s strength=%d saved=%d group=%d active=%d\n", selected, recipes[selected].key, lut_strength, saved,lut_category,lut_origin_selected);
    fprintf(stderr,"LUT_TUNE key=%s values=%d,%d,%d,%d,%d,%d,%d\n",recipes[selected].key,
        lut_tune.value[0],lut_tune.value[1],lut_tune.value[2],lut_tune.value[3],lut_tune.value[4],lut_tune.value[5],lut_tune.value[6]);
    return 1;
}
static void open_mfw_lut(void) {
    char catalogue[NXUI_PATH], identity[64]; struct stat64 source, asset;
    const char *service = getenv("NX_FN_SERVICE_ROOT"), *data = getenv("NX300M_MOD_SOURCE_ROOT");
    mfw_open_lut = 0;
    if (!service || !*service) service = root;
    if (!data || !*data) data = service;
    if (!nx_mod_root_valid(data) || __xstat64(3, data, &source) || !S_ISDIR(source.st_mode) ||
            snprintf(catalogue, sizeof catalogue, "%s/looks.txt", data) >= (int)sizeof catalogue ||
            snprintf(mfw_lut_engine, sizeof mfw_lut_engine, "%s/bin/lut_engine.arm", service) >= (int)sizeof mfw_lut_engine ||
            __lxstat64(3, mfw_lut_engine, &asset) || !S_ISREG(asset.st_mode) || access(mfw_lut_engine, X_OK)) {
        message("LUT 文件不可用 · 请检查卡上的滤镜库"); return;
    }
    lut_keep_awake=nx_ui_pref_read_switch("lut-keep-awake",1);
    if(!lut_keep_awake)service_power_release();
    snprintf(mfw_lut_root, sizeof mfw_lut_root, "%s", data);
    mfw_menu_root = root; mfw_menu_engine = engine; root = mfw_lut_root;
    lut_catalog_note_current();
    snprintf(lut_catalog_path,sizeof lut_catalog_path,"%s",catalogue);
    if (!load_lut_choices(catalogue)) { root = mfw_menu_root; mfw_menu_root = NULL; lut_catalog_path[0]=0; message("LUT 列表读取失败"); return; }
    snprintf(identity, sizeof identity, "%llu:%llu", (unsigned long long)source.st_dev, (unsigned long long)source.st_ino);
    setenv("NX300M_MOD_ROOT", root, 1);
    setenv("NX300M_MOD_SOURCE_ROOT", root, 1); setenv("NX300M_MOD_SOURCE_ID", identity, 1);
    engine = mfw_lut_engine; live = !mfw_readonly; lut_mode = 1;
    /* Sampled once on entry, like every other card preference: a mid-session
     * settings change must not resize an already open panel under the user. */
    int layout=nx_ui_pref_read_layout();
    lut_hud=layout==1;lut_hud_drawer=0;lut_hud_group_menu=0;
    lut_full_minimal=layout==2;
    lut_reference_sample=nx_ui_pref_read_switch("lut-reference-sample",1);
    lut_full_catalog=lut_full_param_focus=0;
    lut_full_group_scroll=lut_full_list_scroll=0;lut_full_group_cursor=-1;
    lut_carousel=lut_hud?nx_ui_pref_read_hud_theme():NX_HUD_THEME_CLASSIC;
    lut_panel_preview=lut_hud&&live&&nx_ui_pref_read_switch("lut-panel-preview",0);
    lut_panel_preview_requested=lut_panel_preview&&selected>0;
    lut_hud_preview_due=0;lut_hud_preview_used=0;
    lut_hud_preview_seq=lut_hud_preview_due_seq=lut_hud_preview_active_seq=0;
    lut_hud_last_sent_valid=0;
    lut_hud_restore_off=0;lut_hud_restore_pending=0;lut_hud_restore_path[0]=0;
    mfw_lut_quick = mfw_quick; mfw_services = mfw_quick = menu = 0;
    if(lut_carousel)lut_hud_enter();
    touch_active = 0; nx_apply_hud_surface_style(); resize_panel();
    lut_prefetch_schedule();
}
static void return_mfw_menu(void) {
    if (child || queue.close_requested) return;
    if(!mfw_menu_root){
        if(mfw_menu_launch_path(mfw_menu_after_exit,sizeof mfw_menu_after_exit))
            queue.close_requested=1;
        else {
            mfw_menu_after_exit[0]=0;
            lut_submit_failed=1;
            message("MOD 菜单未打开");
        }
        return;
    }
    root = mfw_menu_root; engine = mfw_menu_engine; mfw_menu_root = NULL;
    lut_catalog_path[0]=0;lut_catalog_seen[0]=0;
    setenv("NX300M_MOD_ROOT", root, 1);
    mfw_services = menu = 1; mfw_quick = mfw_lut_quick;
    lut_mode = live = lut_draft = 0; nx_queue_init(&queue);
    lut_hud=lut_hud_drawer=lut_hud_group_menu=0;
    lut_full_minimal=lut_full_catalog=lut_full_param_focus=0;
    lut_carousel=NX_HUD_THEME_CLASSIC;
    lut_hud_compact=lut_hud_peek=0;
    lut_panel_preview=lut_panel_preview_requested=0;
    lut_preview_lut_applied=0;
    lut_hud_preview_due=0;lut_hud_preview_used=0;
    lut_hud_preview_seq=lut_hud_preview_due_seq=lut_hud_preview_active_seq=0;
    lut_hud_last_sent_valid=0;
    lut_hud_restore_off=0;lut_hud_restore_pending=0;lut_hud_restore_path[0]=0;
    status[0] = 0; touch_active = 0; nx_apply_hud_surface_style(); resize_panel();
    feature_snapshot();
}
static void choose(int index) {
    if (count <= 0 || queue.close_requested) return;
    if (lut_mode) {
        /* While a confirmed request waits for its child, browsing is paused so
         * the applying indicator always names the request being applied. A
         * RAM-only hot preview (kind 6/7) owns no card state, so a new pick is
         * still local: it reschedules the debounce and the running child's
         * completion folds into it. Dropping those picks lost left/right taps
         * during preview. */
        if (queue.commit_requested || (child && busy_kind != 6 && busy_kind != 7)) return;
        int next=(index+count)%count;
        if(next!=selected){
            if(!lut_select_look(next))return;
            lut_prefetch_schedule();
            if(!selected){
                lut_list_open=1;lut_edit=lut_full_param_focus=0;
                lut_hud_schedule_preview();
            }
        }
        nx_ui_log("LUT_CHOICE event=select index=%d key=%s running=%d",
                          selected, recipes[selected].key, queue.running);
        /* Browsing is local: drafts move with their own look and nothing is
         * committed here. */
        lut_list_cursor=0;
        for(int i=1;i<selected;i++)if(lut_in_group(i))lut_list_cursor++;
        lut_reference_dirty=1;
        preview_status();
        return;
    }
    selected = (index + count) % count;
    queue.applied = -1;
    nx_queue_select(&queue, selected, now_ms());
    preview_status();
}
static void confirm_lut(int target) {
    if (count <= 0 || queue.close_requested) return;
    /* A duplicate Off confirmation while Off is already pending/running must
     * not queue a second control transaction. */
    if(selected==0&&((queue.commit_requested&&lut_request_pending_valid&&lut_request_pending.is_off)||
        (child&&busy_kind==1&&lut_request_inflight_valid&&lut_request_inflight.is_off)))return;
    /* An explicit commit or save owns the card and the preview now. */
    lut_prefetch_cancel();
    lut_hud_last_sent_valid=0;
    if(selected==0){
        /* Off itself restores native stock; do not also start a browsing undo
         * (kind 7) before or alongside that submit. */
        lut_hud_preview_due=0;
        lut_hud_restore_pending=0;
    }
    if(lut_confirm_dedupe(target)){
        lut_request_pending_valid=0;
        lut_exit_after_save=0;lut_leave_flush_after=0;
        lut_draft=0;lut_submit_failed=0;lut_saved_config=1;
        queue.applied=selected;queue.desired=-1;queue.commit_requested=0;
        if(target==1){
            /* Let the normal close path hide the panel and undo the hot
             * preview (kind 7) before exiting. */
            lut_hud_begin_exit(live&&lut_carousel==NX_HUD_THEME_SLIM);
            queue.close_requested=1;
        }else if(target==2){
            lut_hud_begin_exit(0);
            lut_hud_request_menu_restore();
            mfw_return_requested=dirty=1;
        }else{
            message("已保存");dirty=1;
        }
        return;
    }
    lut_confirm_durable=0;
    if(!lut_draft_stash())return;
    /* H1: exit-intent confirmations persist ALL unsaved drafts only after the
     * displayed request applies successfully; a failed apply keeps every draft
     * in RAM for retry. Fn (target 0) still saves the current look only. */
    if(target)lut_leave_flush_after=lut_look_draft_count?target:0;
    if(!target&&selected>0&&lut_fx!=lut_base_fx&&!tex_save(recipes[selected].key,lut_fx)){
        message("质感未保存");lut_submit_failed=1;dirty=1;return;
    }
    /* Freeze the confirmed request: identity, parameters and exit intent are
     * copied here and never re-read from the live edit buffer afterwards. */
    snprintf(lut_request_pending.key,sizeof lut_request_pending.key,"%s",recipes[selected].key);
    lut_request_pending.tune=lut_tune;
    lut_request_pending.fx=lut_fx;
    lut_request_pending.strength=lut_strength;
    lut_request_pending.exit_after=target;
    lut_request_pending.is_off=!strcmp(recipes[selected].key,"__off");
    lut_request_pending.generation=++lut_request_serial;
    lut_request_pending_valid=1;
    lut_exit_after_save=target;
    fprintf(stderr, "LUT_CHOICE event=confirm index=%d key=%s strength=%d tune=%d,%d,%d,%d,%d,%d,%d exit=%d generation=%u running=%d desired=%d\n",
            selected, lut_request_pending.key, lut_request_pending.strength,
            lut_request_pending.tune.value[0],lut_request_pending.tune.value[1],lut_request_pending.tune.value[2],
            lut_request_pending.tune.value[3],lut_request_pending.tune.value[4],lut_request_pending.tune.value[5],
            lut_request_pending.tune.value[6], target, lut_request_pending.generation, queue.running, queue.desired);
    /* OK confirms the displayed choice even while an earlier control drains.
     * Reuse only the identical request (same look AND parameters); the newest
     * exit intent wins. The same look with different tuning is a new task and
     * waits for the running one to finish. */
    if (child && busy_kind == 1 && lut_request_inflight_valid &&
        lut_request_same(&lut_request_inflight,&lut_request_pending)) {
        queue.committing = 1;
        queue.commit_requested = 0;
        queue.desired = -1;
        lut_request_inflight.exit_after = target;
    } else {
        queue.applied = -1;
        nx_queue_select(&queue, selected, now_ms()-NXUI_DEBOUNCE_MS);
        queue.commit_requested = 1;
    }
    queue.close_requested = 0;
    lut_draft = lut_current_dirty();
    lut_submit_failed=0;lut_leave_dialog=0;
    /* Give the viewfinder back while the confirmed request saves. The panel
     * stays alive to serialize with preview work and can reappear on failure. */
    if (lut_hud && target == 1) lut_hud_begin_exit(live);
    if (lut_hud && target == 2) lut_hud_begin_exit(0);
}
static void change_lut_strength(int delta) {
    /* Strength edits stay in the selected look's own draft; a confirmed
     * request owns its parameter copy, so no live value can reach it. */
    int next;
    /* The fullscreen carousel edits strength in place while its RAM-only
     * preview child runs; a real commit or close still owns the lock. */
    int preview_child=(busy_kind==6||busy_kind==7)&&
        ((lut_hud&&lut_hud_drawer)||lut_full_minimal);
    if (!lut_mode || (child&&!preview_child) || queue.commit_requested || queue.close_requested || count <= 0 ||
        !strcmp(recipes[selected].key, "__off")) return;
    next = lut_strength + delta;
    if (next < 0) next = 0;
    if (next > 100) next = 100;
    if (next == lut_strength) return;
    lut_strength = next;
    lut_draft=lut_current_dirty();lut_reference_dirty=1;
    lut_prefetch_postpone();
    preview_status();
}
static const char *mfw_tex_find(const char *scan,size_t len,const char *needle) {
    size_t needle_len=strlen(needle);
    if(needle_len>len)return NULL;
    for(size_t i=0;i+needle_len<=len;i++)
        if(!memcmp(scan+i,needle,needle_len))return scan+i;
    return NULL;
}
/* True loader timeout is rc 124 only. The wrapper prints the same
 * "操作失败或超时 rc=N" line for every failure, so the digit run after
 * rc= must be exactly 124 (never 1240); an unterminated run at a read
 * boundary is deferred and rescanned from the retained tail. */
static int mfw_tex_timeout_in(const char *scan,size_t len,int final) {
    static const char *prefixes[]={"NX_PREVIEW_FAILURE command=texture-sync rc=","操作失败或超时 rc="};
    for(unsigned int p=0;p<sizeof prefixes/sizeof *prefixes;p++){
        size_t prefix_len=strlen(prefixes[p]),offset=0;
        while(offset+prefix_len<=len){
            const char *found=mfw_tex_find(scan+offset,len-offset,prefixes[p]);
            if(!found)break;
            const char *digits=found+prefix_len,*end=scan+len,*q=digits;
            while(q<end&&*q>='0'&&*q<='9')q++;
            if(q>digits&&!(q==end&&!final)&&(size_t)(q-digits)==3&&!memcmp(digits,"124",3))return 1;
            offset=(size_t)(found-scan)+prefix_len;
        }
    }
    return 0;
}
static void read_output(void) {
    char buf[512]; ssize_t n;
    if (child_fd < 0) return;
    while ((n = read(child_fd, buf, sizeof buf)) > 0) {
        if (mfw_tex_active) {
            /* Streamed protocol recognition for texture-sync only: the
             * bounded output buffer keeps just the head, so a marker past
             * it, or split across reads, would be lost. The tail carries
             * a split marker into the next read; flags persist until this
             * child is reaped and are cleared at the next spawn. */
            char scan[sizeof mfw_tex_tail + sizeof buf];
            memcpy(scan,mfw_tex_tail,(size_t)mfw_tex_tail_len);
            memcpy(scan+mfw_tex_tail_len,buf,(size_t)n);
            size_t scan_len=(size_t)mfw_tex_tail_len+(size_t)n;
            if(mfw_tex_find(scan,scan_len,"LUT_PREVIEW_BUSY_PENDING")||
               mfw_tex_find(scan,scan_len,"LUT_PREVIEW_DEFERRED"))mfw_tex_pending=1;
            if(mfw_tex_timeout_in(scan,scan_len,0))mfw_tex_timeout=1;
            size_t keep_tail=scan_len<sizeof mfw_tex_tail-1?scan_len:sizeof mfw_tex_tail-1;
            memcpy(mfw_tex_tail,scan+scan_len-keep_tail,keep_tail);
            mfw_tex_tail_len=(int)keep_tail;
        }
        /* Control progress must survive power-off even if the native worker
         * never returns. Do not wait for poll_child's final summary to log it. */
        if ((busy_kind == 1 && lut_mode) || (busy_kind == 5 && mfw_child_preview)) {
            fwrite(buf, 1, (size_t)n, stderr);
            fflush(stderr);
        }
        int keep = (int)n;
        if (keep > (int)sizeof(output)-1-output_len) keep = (int)sizeof(output)-1-output_len;
        if (keep > 0) { memcpy(output + output_len, buf, (size_t)keep); output_len += keep; }
    }
    if (n == 0) {
        pipe_eof = 1;
        /* A digit run ending exactly at EOF is complete here. */
        if(mfw_tex_active&&mfw_tex_tail_len&&mfw_tex_timeout_in(mfw_tex_tail,(size_t)mfw_tex_tail_len,1))mfw_tex_timeout=1;
    }
    output[output_len] = 0;
    if (busy_kind == 1 && backend_phase != 2 && strstr(output, "NXUI_STAGE preview")) {
        backend_phase = 2; preview_status();
    }
}
static void exec_lut_engine(const char *action, const char *key) {
    if (lut_mode && !strcmp(action, "apply") && key && !strcmp(key, "__off")) {
        if (arm_runner && *arm_runner)
            execl(arm_runner, arm_runner, "-cpu", "cortex-a9", "-L", "/", engine, "disable", (char *)0);
        else execl(engine, engine, "disable", (char *)0);
        return;
    }
    if (lut_mode && !strcmp(action, "apply")) {
        /* Only the immutable inflight snapshot reaches the engine argv. */
        const struct nx_lut_request *request=&lut_request_inflight;
        /* The draft is persisted after apply succeeds. Its preview sync must
         * use the confirmed settings even if OK beat the 150 ms debounce. */
        char fx[16];
        snprintf(fx,sizeof fx,"%u",request->fx);
        if(setenv("NX300M_TEXTURE_PREVIEW",fx,1))_exit(126);
        char strength[4],v[NX_TUNE_FIELDS][8];
        snprintf(strength, sizeof strength, "%d", request->strength);
        for(int i=0;i<NX_TUNE_FIELDS;i++)snprintf(v[i],sizeof v[i],"%d",request->tune.value[i]);
        if (arm_runner && *arm_runner)
            execl(arm_runner, arm_runner, "-cpu", "cortex-a9", "-L", "/", engine, action, request->key, strength,
                v[0],v[1],v[2],v[3],v[4],v[5],v[6],(char *)0);
        else execl(engine, engine, action, request->key, strength,v[0],v[1],v[2],v[3],v[4],v[5],v[6],(char *)0);
        return;
    }
    if (arm_runner && *arm_runner)
        execl(arm_runner, arm_runner, "-cpu", "cortex-a9", "-L", "/", engine, action, key, (char *)0);
    else execl(engine, engine, action, key, (char *)0);
}
static int start_child(int kind, int index, const char *command) {
    int pipefd[2]; pid_t pid;
    if (child) return 0;
    if (kind == 1 && lut_mode) {
        /* The dispatch adopts the confirmed snapshot before forking. A row
         * index that disagrees with the request is refused, never guessed. */
        if (!lut_request_pending_valid || strcmp(recipes[index].key, lut_request_pending.key)) {
            fprintf(stderr, "LUT_SUBMIT request_mismatch index=%d key=%s request=%s\n",
                    index, recipes[index].key, lut_request_pending_valid ? lut_request_pending.key : "(none)");
            queue.commit_requested = 0; queue.desired = -1;
            nx_queue_done(&queue, 0);
            message("确认请求与所选不一致 · 请重新确认");
            return 1;
        }
        lut_request_inflight = lut_request_pending;
        lut_request_inflight_valid = 1;
        fprintf(stderr, "LUT_SUBMIT index=%d key=%s strength=%d tune=%d,%d,%d,%d,%d,%d,%d committing=%d generation=%u\n",
                index, lut_request_inflight.key, lut_request_inflight.strength,
                lut_request_inflight.tune.value[0],lut_request_inflight.tune.value[1],lut_request_inflight.tune.value[2],
                lut_request_inflight.tune.value[3],lut_request_inflight.tune.value[4],lut_request_inflight.tune.value[5],
                lut_request_inflight.tune.value[6], queue.committing, lut_request_inflight.generation);
        /* Persist the submitted identity before the engine can save its choice.
         * A battery pull must not leave a newer choice with only an older
         * transaction in the on-card log. Pipes used by fixtures cannot sync. */
        if (live && queue.committing) {
            fflush(stderr);
            if (fsync(STDERR_FILENO) && errno != EINVAL && errno != EROFS)
                fprintf(stderr,"LUT_LOG_SYNC phase=submit errno=%d\n",errno);
        }
    }
    if (!live) {
        if (kind == 1) {
            nx_queue_done(&queue, 1);
            message("演示模式 · 已选择，未写入相机");
            if (queue.committing) {
                if(!lut_mode||lut_request_inflight.exit_after==1)quit=1;
                else if(lut_request_inflight.exit_after==2)mfw_return_requested=1;
                if(lut_mode){
                    lut_draft_drop(lut_request_inflight.key);
                    lut_baseline_load(index);
                    lut_origin_selected=index;lut_origin_strength=lut_request_inflight.strength;
                    lut_origin_tune=lut_request_inflight.tune;
                    lut_origin_fx=lut_request_inflight.fx;
                    lut_draft=lut_current_dirty();lut_exit_after_save=0;
                }
            }
        } else message("演示模式 · 未执行菜单命令");
        return 1;
    }
    if (kind == 1 && lut_mode) lut_save_navigation();
    if (pipe(pipefd) < 0) return 0;
    pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return 0; }
    if (pid == 0) {
        char envpath[1024]; const char *old = getenv("PATH");
        setpriority(PRIO_PROCESS, 0, kind == 1 && lut_mode ? 0 : 19);
        setpgid(0, 0);
        close(pipefd[0]); dup2(pipefd[1], STDOUT_FILENO); dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]); close(ConnectionNumber(display));
        if (chdir(root) != 0) _exit(126);
        snprintf(envpath, sizeof envpath, "%s:%s", root, old ? old : "/usr/bin:/bin");
        setenv("PATH", envpath, 1);
        if (kind == 1) {
            /* Both native engines apply session state. Dry-run exits above
             * before forking, including when the close action is selected. */
            const char *action = lut_mode ? "apply"
                                : (queue.committing ? "commit" : "preview");
            if(lut_mode&&lut_panel_preview&&setenv("NX300M_LUT_SKIP_PREVIEW_SYNC","1",1))_exit(126);
            exec_lut_engine(action, recipes[index].key);
        }
        else execl("/bin/bash", "bash", "-c", command, (char *)0);
        _exit(127);
    }
    setpgid(pid, pid);
    close(pipefd[1]); fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    child_fd = pipefd[0]; child = pid; busy_kind = kind;
    busy_recipe = index; backend_phase = 0; pipe_eof = 0;
    child_started = now_ms(); child_timed_out = child_slow = 0; output_len = 0;
    output[0] = 0;
    mfw_tex_active = 0; mfw_tex_pending = mfw_tex_timeout = 0; mfw_tex_tail_len = 0;
    if (kind == 1) preview_status(); else message("正在执行…");
    return 1;
}
/* Only a running SmartFilter preview can accept a mailbox hot update. With
 * the preview off this is a no-op by construction: no child, no selection
 * write, no card write. The debounce coalesces a wheel burst into one
 * transaction; the tune snapshot is taken when the child starts. */
static void lut_hud_schedule_preview(void) {
    if(!lut_live_panel()||!lut_mode||queue.commit_requested||queue.close_requested)return;
    if(selected<=0&&!lut_hud_preview_used){lut_hud_preview_due=0;return;}
    if(lut_preview_shown!=NX_PREVIEW_ON&&lut_preview_shown!=NX_PREVIEW_SUSPENDED)return;
    /* Debounce from the last input, even when the previous preview is still
     * running. Reaping it must not start another full debounce interval. */
    if(child&&busy_kind!=6&&busy_kind!=7)return;
    lut_hud_preview_due_seq=++lut_hud_preview_seq;
    lut_hud_preview_due=now_ms()+((lut_sent_fx&3)!=(lut_fx&3)?35:150);
}
static void lut_hud_capture_restore(void) {
    /* Remember what the camera was actually showing before this session
     * re-pointed the RAM selection, so a discard restores that exact state
     * without touching the card. The runtime selection file is the authority:
     * lut_origin_selected only mirrors the card record and is -1 (or 0) for
     * a stock start, and it never knows about a composed nx-tune-* directory. */
    if(!lut_hud_preview_used){
        lut_hud_restore_off=1;
        lut_hud_restore_path[0]=0;
        lut_hud_restore_strength=lut_origin_strength;
        char path[256];int strength=100;
        if(lut_hud_read_runtime(path,sizeof path,&strength)){
            /* accept only a plausible d4lut path from our own data root */
            size_t length=strlen(path);
            size_t suffix_len=sizeof "/table.d4lut"-1;
            if(length>suffix_len&&!strcmp(path+length-suffix_len,"/table.d4lut")){
                snprintf(lut_hud_restore_path,sizeof lut_hud_restore_path,"%s",path);
                lut_hud_restore_strength=(int)strength;
                lut_hud_restore_off=0;
            }
        }
        /* A stock start has no table to restore. */
        if(lut_origin_selected>0&&lut_hud_restore_off){
            snprintf(lut_hud_restore_path,sizeof lut_hud_restore_path,
                "%s/looks/%s/table.d4lut",root,recipes[lut_origin_selected].key);
            lut_hud_restore_strength=lut_origin_strength;
            lut_hud_restore_off=0;
        }
    }
}
static void lut_hud_preview_tick(void) {
    if(!lut_hud_preview_due||child||now_ms()<lut_hud_preview_due)return;
    lut_hud_preview_due=0;
    if(!lut_live_panel()||!lut_mode||queue.commit_requested||queue.close_requested||mfw_return_requested)return;
    if(lut_preview_shown!=NX_PREVIEW_ON&&lut_preview_shown!=NX_PREVIEW_SUSPENDED)return;
    /* Browsing stock cancels the unsaved preview. Only confirmation changes
     * the saved selection and hands both pipelines back to the camera. */
    if(selected<=0){
        lut_hud_start_restore(1);
        return;
    }
    /* Skip a redundant fork+exec when a drawer toggle, group cancel, or clamped
     * dial press schedules a preview with the exact state already dispatched. */
    if(lut_sent_fx==lut_fx&&lut_hud_last_sent_valid&&lut_hud_last_sent_selected==selected&&
       lut_hud_last_sent_strength==lut_strength&&
       !memcmp(&lut_hud_last_sent_tune,&lut_tune,sizeof lut_tune))return;
    lut_hud_preview_active_seq=lut_hud_preview_due_seq;
    lut_hud_start_preview();
}
/* Fork the engine for a RAM-only hot preview (kind 6) or its undo (kind 7).
 * Neither path persists a choice: the card is written only by confirm_lut. */
static int lut_hud_spawn(int kind,char *const argv[]) {
    int pipefd[2];pid_t pid;
    if(child||lut_hud_retired||!live)return 0;
    if(pipe(pipefd)<0)return 0;
    pid=fork();
    if(pid<0){close(pipefd[0]);close(pipefd[1]);return 0;}
    if(pid==0){
        char envpath[1024];const char *old=getenv("PATH");
        setpriority(PRIO_PROCESS,0,0);setpgid(0,0);
        close(pipefd[0]);dup2(pipefd[1],STDOUT_FILENO);dup2(pipefd[1],STDERR_FILENO);
        close(pipefd[1]);close(ConnectionNumber(display));
        if(chdir(root))_exit(126);
        snprintf(envpath,sizeof envpath,"%s:%s",root,old?old:"/usr/bin:/bin");
        setenv("PATH",envpath,1);
        if(kind==6) {
            char value[16];snprintf(value,sizeof value,"%u",lut_fx);
            if(setenv("NX300M_TEXTURE_PREVIEW",value,1))_exit(126);
        }
        char *args[7+3+NX_TUNE_FIELDS];
        size_t used=0;
        if(arm_runner&&*arm_runner) {
            args[used++]=(char *)arm_runner;
            args[used++]=(char *)"-cpu";
            args[used++]=(char *)"cortex-a9";
            args[used++]=(char *)"-L";
            args[used++]=(char *)"/";
        }
        args[used++]=(char *)engine;
        for(size_t i=0;argv[i];i++)args[used++]=argv[i];
        args[used]=NULL;
        execv(args[0],args);
        _exit(127);
    }
    setpgid(pid,pid);
    close(pipefd[1]);fcntl(pipefd[0],F_SETFL,O_NONBLOCK);
    child_fd=pipefd[0];child=pid;busy_kind=kind;busy_recipe=selected;
    backend_phase=0;pipe_eof=0;
    child_started=now_ms();child_timed_out=child_slow=0;output_len=0;output[0]=0;
    mfw_tex_active=0;mfw_tex_pending=mfw_tex_timeout=0;mfw_tex_tail_len=0;
    return 1;
}
static int lut_hud_start_preview(void) {
    char strength[4],v[NX_TUNE_FIELDS][8];
    char *argv[4+NX_TUNE_FIELDS]={0};
    if(!lut_live_panel()||!lut_mode||selected<=0)return 0;
    lut_hud_capture_restore();
    snprintf(strength,sizeof strength,"%d",lut_strength);
    for(int i=0;i<NX_TUNE_FIELDS;i++)snprintf(v[i],sizeof v[i],"%d",lut_tune.value[i]);
    argv[0]=(char *)"preview-hot";argv[1]=recipes[selected].key;argv[2]=strength;
    for(int i=0;i<NX_TUNE_FIELDS;i++)argv[3+i]=v[i];
    if(!lut_hud_spawn(6,argv))return 0;
    lut_hud_preview_used=1;
    if((lut_sent_fx&3)!=(lut_fx&3))
        fprintf(stderr,"LUT_HUD mist=%u fx=%u preview_pid=%ld\n",lut_fx&3,lut_fx,(long)child);
    lut_hud_last_sent_valid=1;lut_hud_last_sent_selected=selected;
    lut_hud_last_sent_strength=lut_strength;lut_hud_last_sent_tune=lut_tune;
    lut_sent_fx=lut_fx;
    return 1;
}
static int lut_hud_start_restore(int browsing_stock) {
    char strength[4];
    if(!lut_hud_preview_used)return 0;
    if(lut_panel_preview&&!browsing_stock&&!lut_hud_restore_off){lut_hud_preview_used=0;return 0;}
    lut_hud_last_sent_valid=0;
    /* A session with no committed table returns to native liveview.
     * Neither branch writes .state. */
    if(lut_hud_restore_off||!lut_hud_restore_path[0]){
        lut_hud_preview_used=0;
        return lut_hud_spawn(7,(char *const[]){(char *)"preview-hot-off",NULL});
    }
    snprintf(strength,sizeof strength,"%d",lut_hud_restore_strength);
    lut_hud_preview_used=0;
    return lut_hud_spawn(7,(char *const[]){
        (char *)"preview-hot-restore",lut_hud_restore_path,strength,NULL});
}
/* Ensure any RAM-only hot preview is restored before returning to the MFW menu.
 * Mirrors the shutter-close defer logic when a kind-6 hot update still owns
 * the mailbox, so the viewfinder never keeps an unsaved preview. */
static void lut_hud_request_menu_restore(void) {
    if(!lut_mode||!lut_live_panel()||!lut_hud_preview_used||(lut_panel_preview&&!lut_hud_restore_off))return;
    if(child&&busy_kind==6){
        lut_hud_restore_pending=1;
        fprintf(stderr,"LUT_HUD menu_restore deferred busy=6\n");
    }else if(!child){
        if(lut_hud_start_restore(0)){
            lut_hud_restore_pending=1;
            fprintf(stderr,"LUT_HUD menu_restore started\n");
        }else
            fprintf(stderr,"LUT_HUD menu_restore skipped engine=unavailable\n");
    }
}
/* Single completion path for a RAM-only hot preview (kind 6), whether it was
 * reaped normally or abandoned at the UI deadline. A deferred menu/shutter
 * undo must start in both cases. A timeout only drops the expired due when
 * no newer request was scheduled while it ran. */
static void lut_hud_hot_complete(int timed_out) {
    lut_hud_preview_last=now_ms();
    if(lut_hud_restore_pending){
        lut_hud_restore_pending=0;
        lut_hud_preview_due=0;
        if(lut_hud_start_restore(0))
            fprintf(stderr,"LUT_HUD shutter_restore started stage=after-hot\n");
        else
            fprintf(stderr,"LUT_HUD shutter_restore skipped stage=after-hot engine=unavailable\n");
    }else if(timed_out && lut_hud_preview_due_seq<=lut_hud_preview_active_seq){
        lut_hud_preview_due=0;
    }
    dirty=1;
}
static int mfw_action_allowed(const char *action) {
    const char *allowed[] = {"status", "network-info", "lut", "menu", "gallery",
        "disable-autostart", "enable-autostart", "nxmod-autostart-on", "nxmod-autostart-off",
        "nxmod-autostart-status", "close",
        "lenses","exposure","connection","settings", "preview", "debug", "back", "lens-cs-on","lens-cs-off","lens-cs-status","lens-cs-probe", "preview-toggle", "preview-enable", "preview-s2-enable", "preview-preference", "preview-probe-once", "preview-identity", "preview-monochrome", "preview-monochrome-timing", "preview-sync", "texture-sync", "preview-stop", "preview-restore", "preview-status", "preview-diag-export", "preview-panel-configure",
        "hotspot-status","hotspot-toggle","hotspot-stop","hotspot-credentials","hotspot-band-2g","hotspot-band-5g","hotspot-band-5g-ht40","hotspot-probe-5g","telnet-status","telnet-toggle","telnet-password","telnet-disable","body-status","view-assist-sync","view-assist-status","srw",
        "remote-auth-on","remote-auth-off","remote-auth-key",
        "fw-mode-lock-on","fw-mode-lock-off","fw-animation-0","fw-animation-1","fw-animation-2",
        "texture-export",
        "fw-auto-iso-0","fw-auto-iso-6400","fw-auto-iso-max-6400","fw-auto-iso-max-12800","fw-auto-iso-max-25600","fw-auto-iso-max-3200","fw-mode-P","fw-mode-A","fw-mode-S","fw-mode-M","fw-shutter-safe-0","fw-shutter-safe-1","fw-shutter-safe-2","fw-shutter-safe-3","fw-shutter-safe-4","fw-shutter-safe-5","interval-start","interval-stop","interval-status","keepawake-on","keepawake-off","highiso-nr-0","highiso-nr-1","highiso-nr-2","back-focus-on","back-focus-off"
#ifdef NX_S01_VM
        ,"s01-capture"
#endif
        };    for (unsigned int i = 0; i < sizeof allowed / sizeof *allowed; i++)
        if (!strcmp(action, allowed[i])) return 1;
    return 0;
}
static void mfw_child_close_fds(void) {
    /* The launcher keeps fd 8 locked across exec into the UI. A status shell
     * and its subprocesses must not inherit that lock or other UI resources. */
    DIR *directory = opendir("/proc/self/fd");
    if (!directory) _exit(126);
    int scan_fd = dirfd(directory); struct dirent *entry;
    while ((entry = readdir(directory))) {
        char *end; long fd = strtol(entry->d_name, &end, 10);
        if (*entry->d_name && !*end && fd > 2 && fd != scan_fd) close((int)fd);
    }
    closedir(directory);
}
/* The UI's data can live on SD while controls belong to the RAM runtime. */
static const char *mfw_control_root(char runtime[NXUI_PATH],char state[NXUI_PATH]) {
    const char *base=getenv("NX300M_MFW_RAM_BASE"), *service=getenv("NX_FN_SERVICE_ROOT");
    state[0]=0;
    if(base&&*base){
        if(!nx_mod_root_valid(base)||snprintf(runtime,NXUI_PATH,"%s/runtime",base)>=NXUI_PATH||
           snprintf(state,NXUI_PATH,"%s/state",base)>=NXUI_PATH)return NULL;
        return runtime;
    }
    return service&&*service?service:root;
}
static int mfw_menu_launch_path(char *path,size_t size) {
    char runtime[NXUI_PATH],state[NXUI_PATH];
    const char *service=mfw_control_root(runtime,state);
    return service&&snprintf(path,size,"%s/mfw-panel.sh",service)<(int)size&&!access(path,R_OK);
}
static int panel_card_matches(void) {
    const char *expected=getenv("NX300M_MOD_CARD_CID");
    if(!expected)return 1;
    char cid[36];
    FILE *in=fopen("/sys/block/mmcblk0/device/cid","r");
    if(!in)return 0;
    int ok=fgets(cid,sizeof cid,in)!=NULL;
    fclose(in);
    if(!ok)return 0;
    cid[strcspn(cid,"\r\n")]=0;
    return strlen(cid)==32&&!strcmp(cid,expected);
}
/* A resident key helper can predate the last FAT remount. Adopt only the
 * source verified by RAM staging, once per panel, never at write time. */
static void panel_refresh_source(void) {
    const char *base=getenv("NX300M_MFW_RAM_BASE"),*data=getenv("NX300M_MOD_SOURCE_ROOT");
    const char *old=getenv("NX300M_MOD_SOURCE_ID");
    char path[NXUI_PATH],line[NXUI_PATH],id[64];
    struct stat64 st;
    if(!base||!data||!old||!*old||!nx_mod_root_valid(base)||!nx_mod_root_valid(data))return;
    if(__lxstat64(3,data,&st)||!S_ISDIR(st.st_mode))return;
    snprintf(id,sizeof id,"%llu:%llu",(unsigned long long)st.st_dev,(unsigned long long)st.st_ino);
    if(!strcmp(old,id)||!panel_card_matches())return;
    if(snprintf(path,sizeof path,"%s/state/verify.snapshot",base)>=(int)sizeof path)return;
    FILE *in=fopen(path,"r");
    if(!in)return;
    snprintf(path,sizeof path,"manifest root=%s\n",data);
    int match=fgets(line,sizeof line,in)&&!strcmp(line,path);
    snprintf(path,sizeof path,"manifest source_id=%s\n",id);
    match=match&&fgets(line,sizeof line,in)&&!strcmp(line,path);
    fclose(in);
    if(match&&!setenv("NX300M_MOD_SOURCE_ID",id,1))
        fprintf(stderr,"MFW_SOURCE refreshed verified directory after remount\n");
}
/* The wireless action runs in a child. Keep the media lease through
 * publication and readback, even when the panel runs from RAM. */
static int save_hotspot_band(const char *action,const char *service) {
    const char *data=nx_ui_data_root(),*state=getenv("NX_STATE_DIR");
    const char *source_id=getenv("NX300M_MOD_SOURCE_ID");
    const char *value=!strcmp(action,"hotspot-band-5g-ht40")?"5g_ht40\n":
                      !strcmp(action,"hotspot-band-5g")?"5g\n":"2g\n";
    char path[NXUI_PATH],id[64],actual[16];
    struct stat64 st;
    if(!nx_mod_root_valid(data))return 0;
    if(getenv("NX300M_MFW_RAM_BASE")&&(!getenv("NX300M_MOD_SOURCE_ROOT")||!source_id||!*source_id))return 0;
    if(snprintf(path,sizeof path,"%s%s",state&&*state?state:service,
                state&&*state?"":"/.state")>=(int)sizeof path)return 0;
    int dir=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(dir<0)return 0;
    int lease=openat(dir,"media-io.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(lease<0||flock(lease,LOCK_SH|LOCK_NB))return 0;
    if(openat(dir,"media-paused",O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC)>=0||errno!=ENOENT)return 0;
    if(__lxstat64(3,data,&st)||!S_ISDIR(st.st_mode))return 0;
    snprintf(id,sizeof id,"%llu:%llu",(unsigned long long)st.st_dev,(unsigned long long)st.st_ino);
    if(!panel_card_matches()||(source_id&&*source_id&&strcmp(id,source_id))){
        fprintf(stderr,"MFW_SOURCE band save rejected: card or directory changed\n");
        return 0;
    }
    if(!nx_ui_pref_write("hotspot-band",value))return 0;
    if(snprintf(path,sizeof path,"%s/.state/hotspot-band",data)>=(int)sizeof path)return 0;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return 0;
    ssize_t n=read(fd,actual,sizeof actual);
    return n==(ssize_t)strlen(value)&&!memcmp(actual,value,(size_t)n);
}
static int start_mfw_action(const char *action) {
    int pipefd[2]; pid_t pid; char launcher[NXUI_PATH], runtime[NXUI_PATH], state_dir[NXUI_PATH];
    const char *service=mfw_control_root(runtime,state_dir);
    int readonly = !strcmp(action, "status") || !strcmp(action, "network-info") || !strcmp(action, "preview-status") ||
        !strcmp(action, "hotspot-status") || !strcmp(action, "hotspot-probe-5g") ||
        !strcmp(action, "telnet-status") || !strcmp(action, "lens-cs-probe") ||
        !strcmp(action, "body-status");
    if (child || mfw_retired_child || !mfw_action_allowed(action)) return 0;
    if(!service)return 0;
    if (snprintf(launcher, sizeof launcher, "%s/mfw-panel-actions.sh", service) >= (int)sizeof launcher || pipe(pipefd) < 0) return 0;
    pid_t parent = getpid();
    pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return 0; }
    if (!pid) {
        if (setpgid(0, 0) || (readonly && prctl(PR_SET_PDEATHSIG, SIGKILL)) || getppid() != parent) _exit(126);
        setpriority(PRIO_PROCESS, 0, readonly ? 19 : 0);
        signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGCHLD, SIG_DFL);
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO); dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]); mfw_child_close_fds();
        if(!strcmp(action,"texture-export"))_exit(texture_save_jpeg());
        if(!strncmp(action,"hotspot-band-",13))_exit(save_hotspot_band(action,service)?0:1);
        if(setenv("NX300M_MOD_ROOT",service,1)||setenv("NX_MOD_ROOT",service,1)||
           setenv("NX_FN_SERVICE_ROOT",service,1)||
           (*state_dir&&setenv("NX_STATE_DIR",state_dir,1)))_exit(126);
#ifdef NX_S01_VM
        if(!strcmp(action,"s01-capture")){execl("/tmp/s01-capture","/tmp/s01-capture",(char *)0);_exit(127);}
#endif
        execl("/bin/sh", "sh", launcher, action, (char *)0);
        _exit(127);
    }
    setpgid(pid, pid); close(pipefd[1]); fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    snprintf(mfw_fw_action,sizeof mfw_fw_action,"%s",!strncmp(action,"fw-",3)?action:"");
    snprintf(mfw_child_action,sizeof mfw_child_action,"%s",action);
    child_fd = pipefd[0]; child = pid; busy_kind = 5;
    /* texture-sync runs the same preview loader/drain as preview-* (its
     * script budget is 30 s), so it must not take the generic 12 s UI kill.
     * Completion below still distinguishes it by exact action name. */
    mfw_child_preview = !strncmp(action, "preview-", 8) || !strcmp(action, "texture-sync");
    /* Driver load plus two daemon starts is the slowest control action; the
     * VM measurement of the real script is 24.7 s under TCG. Keep the 12 s
     * cap for the rest and bound wireless to 30 s. Back-focus gets 45 s:
     * its bounded worst path (install guard, send poll, settle wait, then
     * a rollback with its own send+wait) must finish proving its end
     * state instead of being killed mid-rollback by the generic cap. */
    mfw_child_wireless = !strncmp(action, "hotspot-", 8) || !strncmp(action, "telnet-", 7);
    mfw_child_back_focus = !strncmp(action, "back-focus-", 11);
#ifdef NX_S01_VM
    mfw_child_s01 = !strcmp(action, "s01-capture");
#endif
    mfw_child_readonly = readonly;
    mfw_cancel_started = 0;
    pipe_eof = child_timed_out = child_slow = output_len = 0; output[0] = 0; child_started = now_ms();
    mfw_tex_active = !strcmp(action,"texture-sync"); mfw_tex_pending = mfw_tex_timeout = 0; mfw_tex_tail_len = 0;
    if(!strcmp(action,"texture-export"))mfw_status_message("正在另存 JPEG…");
    else if(mfw_preview==15&&mfw_child_preview)mfw_status_message("正在更新取景质感…");
    else if (mfw_child_preview) mfw_status_message(mfw_child_readonly ? "正在读取预览状态…" : mfw_preview == 5 ? "正在更新预览帧率…" : "正在更新预览，完成后返回取景…");
#ifdef NX_S01_VM
    else if (!strcmp(action, "s01-capture")) mfw_status_message("正在拍摄…");
#endif
    else if (mfw_child_readonly)
        mfw_status_message(!strcmp(action, "status") ? "正在读取机身服务状态…" :
                           !strcmp(action, "hotspot-status") ? "正在读取热点状态…" :
                           !strcmp(action, "hotspot-probe-5g") ? "正在检测 5G 硬件能力…" :
                           !strcmp(action, "telnet-status") ? "正在读取 Telnet 状态…" :
                           !strcmp(action, "lens-cs-probe") ? "正在采集镜头与 CS 状态…" :
                           !strcmp(action, "body-status") ? "正在读取机身状态…" :
                           "正在读取网络连接信息…");
    return 1;
}
/* A pipe ties the temporary preview to the panel lifetime. Closing the
 * writer on exit (including a crash) wakes the control worker for restore. */
static void lut_panel_preview_shutdown(void) {
    if(lut_panel_preview_fd<0)return;
    close(lut_panel_preview_fd);
    lut_panel_preview_fd=-1;
    lut_panel_preview_ready=0;
}
static void lut_panel_preview_tick(long long now) {
    if(lut_panel_preview_worker){
        int code;
        pid_t result=waitpid(lut_panel_preview_worker,&code,WNOHANG);
        if(result==lut_panel_preview_worker||(result<0&&errno==ECHILD)){
            if(lut_panel_preview_fd>=0)message("面板预览未开启");
            lut_panel_preview_shutdown();
            lut_panel_preview_worker=0;
            lut_preview_due=0;
            if(lut_mode)lut_refresh_preview();
            dirty=1;
        }
    }
    if(!lut_mode||!lut_panel_preview||queue.close_requested||mfw_return_requested)return;
    if(lut_panel_preview_fd>=0&&!lut_panel_preview_ready&&now>=lut_panel_preview_probe){
        lut_panel_preview_probe=now+250;
        if(lut_refresh_preview())dirty=1;
        if(lut_preview_shown==NX_PREVIEW_ON){
            lut_panel_preview_ready=1;
            lut_hud_schedule_preview();
        }
    }
    if(!lut_panel_preview_requested||selected<=0||lut_panel_preview_worker||child||queue.commit_requested)return;
    lut_panel_preview_requested=0;
    char runtime[NXUI_PATH],state[NXUI_PATH],script[NXUI_PATH];
    const char *service=mfw_control_root(runtime,state);
    int lease[2];
    if(!service||snprintf(script,sizeof script,"%s/smartfilter-preview.sh",service)>=(int)sizeof script||
       access(script,R_OK)||pipe(lease)<0){
        message("面板预览未开启");return;
    }
    if(fcntl(lease[1],F_SETFD,FD_CLOEXEC)<0){
        close(lease[0]);close(lease[1]);message("面板预览未开启");return;
    }
    pid_t pid=fork();
    if(pid==0){
        close(lease[1]);
        if(dup2(lease[0],STDIN_FILENO)<0)_exit(126);
        mfw_child_close_fds();
        if(*state&&setenv("NX_STATE_DIR",state,1))_exit(126);
        execl("/bin/sh","sh",script,"panel-session",(char *)0);
        _exit(127);
    }
    close(lease[0]);
    if(pid<0){close(lease[1]);message("面板预览未开启");return;}
    lut_panel_preview_worker=pid;
    lut_panel_preview_fd=lease[1];
    lut_panel_preview_probe=now;
}
/* SRW develop page (mfw_preview==12) lives in nxui_srw.h, included after
 * the feature draw helpers it uses. Its entry points are prototyped here
 * because feature pages, mfw_step and activate_mfw_item sit above it. */
static void srw_page_init(void);
static void srw_step(int delta, int wheel);
static void srw_activate(void);
static void srw_back(void);
static void srw_tick(void);
static int srw_needs_tick(void);
static int srw_key(KeySym key);
static void draw_srw_page(void);
#include "nxui_feature_pages.h"
#include "nxui_feature_lenses.h"

/* Locked 67..76 must stay blank. Borrow one unused non-dial key only for
 * the explicit menu request, after the stock window has regained focus. */
static int panel_send_dial_key(KeySym symbol) {
    Window focus;int revert,first,last,columns=0,sent=0;
    XGetInputFocus(display,&focus,&revert);
    if(focus!=panel_parent||!panel_is_stock_parent(focus))return 0;
    int fd=open("/var/run/nx300m-mode-dial-x11.lock",O_RDONLY|O_CREAT|O_NOFOLLOW,0600);
    if(fd<0)return 0;
    if(flock(fd,LOCK_EX|LOCK_NB)){close(fd);return 0;}
    int locked=nx_mode_dial_status(display);
    KeyCode code=0;
    KeySym *keys=NULL;
    if(locked==0)code=NX_MODE_DIAL_FIRST+(symbol-XK_F1);
    if(locked==1){
        XDisplayKeycodes(display,&first,&last);
        if(last<240||first>240)goto done;
        keys=XGetKeyboardMapping(display,240,last-239,&columns);
        if(!keys||columns<=0)goto done;
        char down[32];XQueryKeymap(display,down);
        for(int k=last;k>=240;k--){
            if(down[k/8]&(1<<(k%8)))continue;
            int i=0;while(i<columns&&keys[(k-240)*columns+i]==NoSymbol)i++;
            if(i==columns){code=k;break;}
        }
        if(!code)goto done;
        XChangeKeyboardMapping(display,code,1,&symbol,1);
        XSync(display,False);
    }
    if(code){
        XGetInputFocus(display,&focus,&revert);
        if(focus==panel_parent&&!interrupted){
            int press=XTestFakeKeyEvent(display,code,True,0);
            int release=XTestFakeKeyEvent(display,code,False,0);
            XSync(display,False);
            sent=press&&release;
        }
        if(locked){
            /* The receiver looks up the symbol when it consumes the event. */
            struct timespec pause={0,150000000};
            while(nanosleep(&pause,&pause)&&errno==EINTR){}
            XChangeKeyboardMapping(display,code,columns,keys+(code-240)*columns,1);
            XSync(display,False);
        }
    }
done:
    if(keys)XFree(keys);
    fprintf(stderr,"MFW mode=%s locked=%d keycode=%u sent=%d delivery_only=1\n",
            XKeysymToString(symbol),locked,code,sent);
    close(fd);return sent;
}
static int mfw_home(void) {
    return mfw_services&&!mfw_quick&&!mfw_preview&&!*mfw_status;
}
static void mfw_step(int delta,int wheel) {
    if(feature_lens_modal_active()){feature_lens_modal_step(delta);return;}
    if(mfw_preview==12){srw_step(delta,wheel);return;}
    if(item_count<=0||child)return;
    if(feature_popup_open){
        /* The popup owns ▲▼/◄►/wheel while it is open; the page list behind it
         * must not move under the user. */
        if(feature_popup_count>1){
            feature_popup_selected=(feature_popup_selected+delta+feature_popup_count)%feature_popup_count;
            dirty=1;
        }
        return;
    }
    if(item_count==1)return;
    mfw_selected=(mfw_selected+delta+item_count)%item_count;
    if(!wheel||nx_cpu_timing)
        fprintf(stderr,"MFW_SELECT page=%d index=%d action=%s\n",mfw_preview,mfw_selected,items[mfw_selected].command);
    dirty=1;
}
static void mfw_focus_action(const char *action) {
    if(!action)return;
    for(int i=0;i<item_count;i++)
        if(!strcmp(items[i].command,action)){mfw_selected=i;return;}
}
static void activate_mfw_item(int index) {
    if(feature_lens_modal_active()){if(index<0)feature_lens_modal_cancel();else feature_lens_modal_ok();return;}
    static const char *parent_row[]={NULL,"preview","debug","lenses","exposure",
        "settings","lens-select","connection","modules","lens-info","capture-options","body-status","srw","view-assist","interval","texture","texture-files"};
    if (index < -1 || index >= item_count) return;
    if(index>=0&&mfw_preview>=3&&feature_disabled[index])return;
    /* Copy the pressed command: feature_action() may rebuild the page
     * (feature_page overwrites items[]), which would otherwise rewrite
     * this pointer to whatever row now sits at the same index. */
    char action_copy[sizeof items[0].command];
    snprintf(action_copy,sizeof action_copy,"%s",index==-1?"back":items[index].command);
    const char *action = action_copy;
    int backing=!strcmp(action,"back");
    const char *previous=backing&&mfw_preview>=0&&mfw_preview<(int)(sizeof parent_row/sizeof parent_row[0])?parent_row[mfw_preview]:NULL;
    /* The SRW page owns its keys and rows; the generic back/menu logic
     * below must not rebuild it as a list page. Its export worker is a
     * separate pid, so `child` (engine transactions) never blocks it. */
    if(mfw_preview==12){if(index==-1)srw_back();else srw_activate();return;}
    if(child)return;
    if(feature_lens_activate(index))return;
    if(feature_action(action))return;
    if(backing&&mfw_preview==5&&mfw_settings_direct){
        queue.close_requested=1;
        return;
    }
    if(backing&&mfw_preview==11){
        /* 机身状态页从系统调试菜单进入，返回同一调试页并聚焦其行。 */
        if(load_menu("gui_debug.NX300M")){mfw_preview=2;mfw_selected=0;mfw_focus_action("body-status");mfw_status_message("");}
        return;
    }
    if(backing&&mfw_preview>=2){
        int parent=mfw_preview==16?15:mfw_preview==6||mfw_preview==9?3:mfw_preview==2||mfw_preview==8||mfw_preview==10||mfw_preview==13||mfw_preview==14||(mfw_preview==15&&!texture_from_home)?5:0;
        if(parent){feature_page(parent);mfw_focus_action(previous);return;}
    }
    if (!mfw_action_allowed(action)) { message("此操作不可用"); return; }
    if (!strcmp(action, "close")) { queue.close_requested = 1; return; }
    if (child) return;
    if (!strcmp(action, "preview") || !strcmp(action, "debug") || !strcmp(action, "back")) {
        int next_preview = !strcmp(action, "debug") ? 2 : !strcmp(action, "preview");
        int was_quick = mfw_quick;
        mfw_quick = 0;
        if (load_menu(next_preview == 2 ? "gui_debug.NX300M" : next_preview ? "gui_preview.NX300M" : "gui_mfw.NX300M")) {
            if(mfw_preview==7)feature_wireless_qr_clear();
            mfw_preview = next_preview; mfw_selected = 0;
            memset(feature_hotspot_password,0,sizeof feature_hotspot_password);
            mfw_focus_action(previous);
            mfw_status_message("");
        } else mfw_quick = was_quick;
        return;
    }
    if (mfw_readonly && strcmp(action, "status") && strcmp(action, "network-info") && strcmp(action, "preview-status") &&
        strcmp(action, "hotspot-status") && strcmp(action, "telnet-status")) { message("截图模式不执行操作"); return; }
    if (!strcmp(action, "lut")) {
        lut_page_requested = now_ms(); mfw_open_lut = dirty = 1; return;
    }
    if (!strcmp(action, "menu") || !strcmp(action, "gallery")) {
        mfw_stock_key = !strcmp(action, "menu") ? "Menu" : "XF86Tools";
        queue.close_requested = 1;
        return;
    }
    if (!start_mfw_action(action)) {
        if (!strcmp(action, "status") || !strcmp(action, "network-info") ||
            !strcmp(action, "hotspot-status") || !strcmp(action, "telnet-status"))
            mfw_status_message("信息读取未能启动 · 请重试");
        else message("操作未能启动");
    }
}
static void poll_child(void) {
    int code, success, was_commit; pid_t result;
#ifdef NX_S01_VM
    if(s01_close_at&&now_ms()>=s01_close_at){s01_close_at=0;queue.close_requested=1;}
#endif
    if (mfw_retired_child) {
        result = waitpid(mfw_retired_child, &code, WNOHANG);
        if (result == mfw_retired_child || (result < 0 && errno == ECHILD)) {
            fprintf(stderr, "MFW cancelled_child_reaped pid=%ld\n", (long)mfw_retired_child);
            mfw_retired_child = 0;
        }
    }
    if (lut_hud_retired) {
        result = waitpid(lut_hud_retired, &code, WNOHANG);
        if (result == lut_hud_retired || (result < 0 && errno == ECHILD)) {
            fprintf(stderr, "LUT_HUD_PREVIEW_REAPED pid=%ld\n", (long)lut_hud_retired);
            lut_hud_retired = 0;
            dirty = 1;
        }
    }
    if (!child) return;
    read_output(); result = waitpid(child, &code, WNOHANG);
    if (result == 0) {
        long long age = now_ms() - child_started;
        if (busy_kind == 5 && mfw_child_readonly) {
            if (queue.close_requested || age > 12000) {
                if (!mfw_cancel_started) {
                    mfw_cancel_started = now_ms(); child_timed_out = 1;
                    kill(-child, SIGTERM);
                    fprintf(stderr, "MFW readonly_cancel_requested pid=%ld\n", (long)child);
                }
                long long cancelled_for = now_ms() - mfw_cancel_started;
                if (cancelled_for >= 250) kill(-child, SIGKILL);
                if (cancelled_for >= 500) {
                    /* An uninterruptible kernel read may not reap promptly.
                     * It owns no UI lock. Keep one PID for later reaping and
                     * reject another task until that completion is observed. */
                    fprintf(stderr, "MFW readonly_cancel_pending_kernel pid=%ld signal=KILL\n", (long)child);
                    mfw_retired_child = child; child = 0;
                    close(child_fd); child_fd = -1;
                    mfw_status_message(queue.close_requested ? "读取已取消 · 等待系统结束任务" : "读取超时 · 等待系统结束任务");
                }
            }
            return;
        }
        /* LUT/preview controls own drain and ptrace recovery. A UI deadline
         * must not kill their process group while the camera is paused. The
         * shutter undo is the exception: it runs after the panel is already
         * hidden, so a wedged engine must not keep this process (and the
         * launcher lock) alive forever. Stop waiting, log it, and let the
         * child be reaped by init. */
        if (busy_kind == 7 && age > 8000) {
            fprintf(stderr,"LUT_HUD_PREVIEW_RESTORE abandoned pid=%ld elapsed_ms=%lld\n",
                (long)child, age);
            lut_hud_restore_pending=0;
            if(!lut_hud_retired)lut_hud_retired=child;
            close(child_fd); child_fd=-1; child=0;
            dirty=1;
            return;
        }
        if (busy_kind == 6 && age > 8000) {
            fprintf(stderr,"LUT_HUD_PREVIEW_HOT_TIMEOUT abandoned pid=%ld elapsed_ms=%lld\n",
                (long)child, age);
            lut_hud_last_sent_valid=0;
            if(!lut_hud_retired)lut_hud_retired=child;
            close(child_fd); child_fd=-1; child=0;
            lut_hud_hot_complete(1);
            return;
        }
        if (busy_kind == 5 && (!strcmp(mfw_child_action,"lens-cs-on") ||
                               !strcmp(mfw_child_action,"lens-cs-off"))) return;
        if (busy_kind == 6 || busy_kind == 7) return;
        if ((busy_kind == 1 && lut_mode) || (busy_kind == 5 && mfw_child_preview)) {
            if (age > 12000 && !child_slow) {
                child_slow = 1;
                fprintf(stderr, "BACKEND waiting_for_control pid=%ld elapsed_ms=%lld\n", (long)child, age);
                message(!strcmp(mfw_child_action,"texture-sync")
                        ? "质感已保存 · 同步仍在完成"
                        : "切换仍在完成，可关闭面板返回取景");
            }
            return;
        }
        long long timeout = (busy_kind == 5 && mfw_child_preview) ? 20000 :
            ((busy_kind == 5 && mfw_child_wireless) ? 30000 :
             ((busy_kind == 5 && mfw_child_back_focus) ? 45000 : 12000));
        if(busy_kind==5&&!strcmp(mfw_child_action,"texture-export"))timeout=120000;
#ifdef NX_S01_VM
        if(busy_kind==5&&mfw_child_s01)timeout=240000;
#endif
        if (age > timeout && !child_timed_out) {
            child_timed_out = 1; kill(-child, SIGTERM);
            message("后端超时 · 正在停止，请检查相机状态");
        }
        if (age > timeout + 1000) kill(-child, SIGKILL);
        return;
    }
    if (result < 0 && errno == EINTR) return;
    if (busy_kind == 5 && mfw_child_readonly && mfw_cancel_started)
        kill(-child, SIGKILL); /* Reap/stop descendants even if their shell exited first. */
    read_output(); close(child_fd); child_fd = -1; child = 0;
    if(lut_mode&&(busy_kind==1||(busy_kind==5&&mfw_child_preview)))lut_preview_due=0;
    success = result > 0 && !child_timed_out && WIFEXITED(code) && WEXITSTATUS(code) == 0 &&
        !strstr(output, "VERIFY-FAIL") && !strstr(output, "REJECT");
    int browse_wait=busy_kind==6&&result>0&&WIFEXITED(code)&&
        (WEXITSTATUS(code)==75||WEXITSTATUS(code)==76);
    /* Credentials ride this pipe as HOTSPOT_CREDENTIALS / TELNET_CREDENTIALS
     * lines for on-screen display only. The log copy masks every password
     * value so service logs never contain a live credential. */
    if(!browse_wait) {
     char log_output[sizeof output];
     size_t out=0;
     for(const char *p=output;*p&&out+1<sizeof log_output;) {
         if(!strncmp(p,"password=",9)) {
             const char *value_end=p+9+strcspn(p+9," \r\n");
             if(out+12>=sizeof log_output)break;
             memcpy(log_output+out,"password=***",12);out+=12;
             p=value_end;
             continue;
         }
         log_output[out++]=*p++;
     }
     log_output[out]=0;
     if (((busy_kind == 1 && lut_mode) || (busy_kind == 5 && mfw_child_preview)) && out > 160)
         fprintf(stderr, "BACKEND kind=%d ok=%d elapsed_ms=%lld output_streamed=%zu\n",
                 busy_kind, success, now_ms()-child_started, out);
     else if(success&&(busy_kind==6||busy_kind==7))
         nx_ui_log("BACKEND kind=%d ok=1 elapsed_ms=%lld",busy_kind,now_ms()-child_started);
     else
         fprintf(stderr, "BACKEND kind=%d ok=%d elapsed_ms=%lld output=%s\n",
                 busy_kind, success, now_ms()-child_started, log_output);}
    if (busy_kind == 1 && live) {
        fflush(stderr);
        if (fsync(STDERR_FILENO) && errno != EINVAL && errno != EROFS)
            fprintf(stderr,"LUT_LOG_SYNC phase=backend-done errno=%d\n",errno);
    }
    if (busy_kind == 5) {
        int fw_slot=mfw_fw_slot(mfw_fw_action);
        char auth_key[sizeof feature_auth_key]={0};
        if(!strncmp(mfw_child_action,"remote-auth-",12)){
            char *key=strstr(output,"password=");
            if(key){
                key+=9;
                size_t n=strcspn(key," \r\n");
                if(success&&mfw_preview==7&&n==sizeof auth_key-1&&
                   strspn(key,"0123456789abcdef")==n)memcpy(auth_key,key,n);
                memset(key,'*',n);
            }
        }
        /* H3: the fixed FW_MOD result line may legally be preceded by shell
         * diagnostics; locate the protocol marker anywhere in the output
         * instead of trusting the first line. Exit 75 plus the marker pair
         * still means "applied, preference not saved". */
        const char *fw_result=strstr(output,"FW_MOD ");
        int applied_unsaved=result>0&&!child_timed_out&&WIFEXITED(code)&&WEXITSTATUS(code)==75&&
            fw_slot>=0&&fw_result&&strstr(output,"PERSIST-WARNING");
        if(applied_unsaved) {
            snprintf(mfw_fw_retry[fw_slot],sizeof mfw_fw_retry[fw_slot],"%s",mfw_fw_action);
            if(mfw_preview==4||mfw_preview==5)feature_page(mfw_preview);
            snprintf(mfw_status,sizeof mfw_status,"%.*s",(int)sizeof mfw_status-1,output);
            message("已应用、未保存 · 再选此项重试保存");
        } else
        if (success) {
            if(fw_slot>=0)mfw_fw_retry[fw_slot][0]=0;
            snprintf(mfw_status, sizeof mfw_status, "%.*s", (int)sizeof mfw_status-1, output);
            if (mfw_preview==3 && (strstr(output, "已追加保存到 logs/lens-cs-probe.log") || strstr(output, "电子镜头："))) {
                char summary[160] = "";
                snprintf(summary,sizeof summary,"%.*s",(int)strcspn(output,"\r\n"),output);
                message(summary);
            } else message("");
            /* A firmware control answered with read-back state: rebuild the
             * settings/exposure page from the fresh response, keeping the
             * result text visible. */
            if ((mfw_preview==4 || mfw_preview==5) && fw_result) {
                int selected_row=mfw_selected;
                char keep[sizeof mfw_status];snprintf(keep,sizeof keep,"%s",mfw_status);
                feature_page(mfw_preview);
                if(selected_row>=0&&selected_row<item_count)mfw_selected=selected_row;
                snprintf(mfw_status,sizeof mfw_status,"%s",keep);
            }
            /* The autostart preference is written by the real panel action on
             * the SD source. Rebuild the settings page from that source so the
             * row value is the just-confirmed value, not the pre-toggle copy. */
            if (!strncmp(mfw_child_action,"nxmod-autostart-",16) && mfw_preview==5) {
                char keep[sizeof mfw_status];int keep_selected=mfw_selected;
                snprintf(keep,sizeof keep,"%.*s",(int)sizeof keep-1,output);
                feature_page(5);
                if(keep_selected>=0&&keep_selected<item_count)mfw_selected=keep_selected;
                snprintf(mfw_status,sizeof mfw_status,"%s",keep);
                message("已保存 · 下次开机生效");
            }
            /* Back-focus verified by panel-actions: rebuild page 5 from a
             * fresh status query so the row names the live switch state. */
            if (!strncmp(mfw_child_action,"back-focus-",11) && mfw_preview==5) {
                char keep[sizeof mfw_status];int keep_selected=mfw_selected;
                snprintf(keep,sizeof keep,"%.*s",(int)sizeof keep-1,output);
                feature_page(5);
                if(keep_selected>=0&&keep_selected<item_count)mfw_selected=keep_selected;
                snprintf(mfw_status,sizeof mfw_status,"%s",keep);
                message(!strcmp(mfw_child_action,"back-focus-on")?"REC 后键对焦已开":"REC 后键对焦已关");
            }
            /* Wireless pages are rebuilt from the state files the scripts
             * (hotspot.sh status/start/stop) rewrote, so a toggle or a bounded
             * status query updates rows, the password entry and the focus
             * instead of leaving the pre-toggle sampling on screen. */
            if (mfw_preview==7) {
                char keep[sizeof mfw_status];snprintf(keep,sizeof keep,"%s",mfw_status);
                int keep_selected=mfw_selected;
                feature_page(7);
                snprintf(mfw_status,sizeof mfw_status,"%s",keep);
                if(item_count>0)mfw_selected=keep_selected>=0&&keep_selected<item_count?keep_selected:item_count-1;
                if(auth_key[0]){
                    for(int i=0;i<item_count;i++)if(!strcmp(items[i].command,"remote-auth-key")){
                        memcpy(feature_auth_key,auth_key,sizeof auth_key);
                        mfw_selected=i;
                        break;
                    }
                }
                /* Translate the machine-readable probe line into the one fact
                 * the user needs; the raw line stays in mfw_status/logs. */
                if(!strcmp(mfw_child_action,"hotspot-probe-5g"))
                    message(strstr(output,"status=driver-unloaded")?"5G 检测：请先开启热点加载无线驱动":
                            strstr(output,"supported=yes")?"5G 检测：硬件支持 5G 频段":
                            strstr(output,"supported=no")?"5G 检测：未发现 5G 信道":
                            "5G 检测：无法确认（缺少 iw/iwlist 或无数据）");
                else if(!strncmp(mfw_child_action,"hotspot-band-",13))
                    message("已保存 · 重启热点后生效");
            }
            /* Body status: the helper's key=value lines become the page 11
             * row values; a garbled output keeps the last good sample. */
            if (!strcmp(mfw_child_action,"body-status") && mfw_preview==11) {
                int keep_selected=mfw_selected;
                if(feature_body_parse(output)){
                    feature_page(11);
                    if(keep_selected>=0&&keep_selected<item_count)mfw_selected=keep_selected;
                    message("已刷新机身状态");
                }else message("机身状态读取失败 · 请重试");
            }
            /* Interval start confirmed by the daemon spawn: hand the
             * camera back to stock viewfinder so the shutter helper sees
             * stock focus (the daemon gates every shot on it). A daemon
             * that already published a failure keeps the panel open on
             * the failure row instead. */
            if (!strcmp(mfw_child_action,"interval-start") && mfw_preview==14) {
                char pressed[64];
                snprintf(pressed,sizeof pressed,"%s",mfw_selected>=0&&mfw_selected<item_count?items[mfw_selected].command:"");
                feature_page(14);
                feature_interval_restore_focus(pressed);
                if(feature_interval_failure())message("间隔拍摄失败");
                else queue.close_requested=1;
            }
            /* Interval stop / temporary keep-awake ran to completion in
             * the panel-action child: rebuild page 14 from the daemon /
             * lease files it rewrote, keeping the focused row, instead
             * of leaving the pre-action snapshot on screen. */
            if ((!strcmp(mfw_child_action,"interval-stop")||
                 !strcmp(mfw_child_action,"keepawake-on")||
                 !strcmp(mfw_child_action,"keepawake-off")) && mfw_preview==14) {
                char pressed[64];
                snprintf(pressed,sizeof pressed,"%s",mfw_selected>=0&&mfw_selected<item_count?items[mfw_selected].command:"");
                feature_page(14);
                feature_interval_restore_focus(pressed);
                message(!strcmp(mfw_child_action,"interval-stop")?"间隔拍摄已停止":
                        !strcmp(mfw_child_action,"keepawake-on")?"临时防休眠已开":"临时防休眠已关");
            }
#ifdef NX_S01_VM
            if(!strcmp(mfw_child_action,"s01-capture")){
                message("已拍摄");
                s01_close_at=now_ms()+1200;
            }
#endif
            if (!strcmp(mfw_child_action,"preview-panel-configure")) {
                if(nx_ui_pref_write("lut-panel-preview","1\n")){
                    if(mfw_preview==5)feature_page(5);
                    message("已保存");
                }else message("预览设置未保存");
            } else if (mfw_child_preview && !mfw_child_readonly) {
                if(lut_mode&&!strcmp(mfw_child_action,"preview-preference")){
                    mfw_status[0]=0;
                    lut_hud_preview_due=0;
                    lut_hud_last_sent_valid=0;
                    lut_refresh_preview();
                    if(nx_ui_pref_read_switch("lut-preview",0)){
                        lut_hud_schedule_preview();
                    }else if(lut_hud_preview_used){
                        lut_hud_start_restore(1);
                    }
                    dirty=1;
                }
                else if(!strcmp(mfw_child_action,"texture-sync")){
                    /* The save already landed before this sync launched.
                     * BUSY_PENDING (loader rc 76, converted to panel exit 0
                     * by the script) and DEFERRED both mean saved but not
                     * yet applied: never report those as synced. The
                     * streamed flags cover markers past the output buffer
                     * head. Raw sync output stays in the log/stream. */
                    mfw_status[0]=0;
                    if(mfw_tex_timeout)
                        message("质感已保存 · 同步超时，请重启相机");
                    else
                        message(mfw_tex_pending||strstr(output,"LUT_PREVIEW_DEFERRED")||strstr(output,"LUT_PREVIEW_BUSY_PENDING")
                                ?"质感已保存 · 等待生效":"质感已保存 · 同步成功");
                }
                else if(mfw_preview==15)message("质感已保存");
                else if(lut_mode){
                    mfw_status[0]=0;
                    lut_preview_shown=nx_preview_state(root);
                    if(lut_live_panel() && lut_preview_shown==NX_PREVIEW_ON){
                        message("实时预览已开启");
                        lut_hud_schedule_preview();
                    }else if(lut_live_panel()){
                        message("实时预览已关闭");
                    }else{
                        message("LUT 预览设置已更新");
                    }
                }
                else if(mfw_preview==5){
                    mfw_status[0]=0;
                    feature_page(mfw_preview);
                    message(strstr(output,"LUT_PREVIEW_DEFERRED")||strstr(output,"LUT_PREVIEW_BUSY_PENDING")
                            ?"已保存 · 返回取景后生效":"LUT 取景帧率已更新");
                }
                else queue.close_requested = 1;
            }
            if(!strcmp(mfw_child_action,"texture-export"))message(texture_output_name());
            if(!strcmp(mfw_child_action,"view-assist-sync") && mfw_preview==13) {
                int keep_selected=mfw_selected;
                char notice[sizeof feature_view_sync_notice];
                snprintf(notice,sizeof notice,"%s",feature_view_sync_notice);
                feature_view_sync_notice[0]=0;
                feature_page(13);
                if(keep_selected>=0&&keep_selected<item_count)mfw_selected=keep_selected;
                if(notice[0])message(notice);
            }
        } else if (mfw_child_readonly) {
            mfw_status_message(mfw_cancel_started
                ? (queue.close_requested ? "读取已取消" : "读取超时 · 请重试")
                : !strcmp(mfw_child_action,"body-status") ? "机身状态读取失败 · 请重试"
                : "服务信息读取失败 · 请重试");
            if (mfw_preview==7) feature_page(7); /* keep rows honest even when the query fails */
        } else if (!strcmp(mfw_child_action,"texture-sync")) {
            /* tex_save already succeeded before texture-sync launched, so
             * every failure here is saved-but-not-synced, never a plain
             * save failure. A direct rc 76 is the loader's honest pending
             * (see the script's 76-to-0 conversion), not a failure. */
            mfw_status[0]=0;
            if (result>0&&WIFEXITED(code)&&WEXITSTATUS(code)==76)
                message("质感已保存 · 等待生效");
            else if (child_timed_out||mfw_tex_timeout||
                     (result>0&&WIFEXITED(code)&&WEXITSTATUS(code)==124)||
                     strstr(output,"操作失败或超时 rc=124；")||
                     strstr(output,"NX_PREVIEW_FAILURE command=texture-sync rc=124 "))
                /* True loader timeout (rc 124): the uncertainty guard is
                 * left on the camera, so recovery is a restart, not an
                 * immediate reselect/retry. The wrapper's generic line for
                 * every other rc also contains 超时 and must not land here.
                 * The trailing separators above keep rc=1240 from matching. */
                message("质感已保存 · 同步超时，请重启相机");
            else
                message("质感已保存 · 同步失败，请重选");
        } else if (mfw_child_preview) {
            snprintf(mfw_status, sizeof mfw_status, "%.*s", (int)sizeof(mfw_status)-1, output);
            if(lut_mode)lut_preview_shown=nx_preview_state(root);
            else feature_snapshot();
            if (strstr(output, "LUT_OFF ")) {
                for (int i = 0; i < item_count; ++i)
                    if (!strcmp(items[i].command, "lut")) { mfw_selected = i; break; }
                message("当前 LUT 为关 · 请先选择 LUT，再开启预览");
                fprintf(stderr, "MFW preview_needs_selection status=%s\n", status);
            } else message("预览操作失败 · 详情见 logs/fn-key.log");
        } else {
            if(!strcmp(mfw_child_action,"texture-export"))message("另存失败 · 请检查照片和卡内空间");
            else if (!strncmp(mfw_child_action,"hotspot-band-",13))
                message("频段保存未确认，请重试");
            else if (!strncmp(mfw_child_action,"nxmod-autostart-",16))
                message("未修改 · 菜单入口未就绪或保存失败");
            else
                message("服务操作失败 · 请查看面板日志");
#ifdef NX_S01_VM
            if(!strcmp(mfw_child_action,"s01-capture"))
                message(child_timed_out?"电子快门拍摄超时":"电子快门拍摄失败");
#endif
            /* A failed toggle still rewrote state (stop_service recovery or
             * a persisted failed:<stage>): rebuild so the failure shows and
             * the start row is retryable. */
            if (mfw_preview==7) {
                char notice[sizeof status];
                snprintf(notice,sizeof notice,"%s",status);
                feature_page(7);
                if(!strncmp(mfw_child_action,"hotspot-band-",13))mfw_focus_action("hotspot-band");
                if(notice[0])message(notice);
            }
            if(!strcmp(mfw_child_action,"view-assist-sync") && mfw_preview==13) {
                int keep_selected=mfw_selected;
                char notice[sizeof feature_view_sync_notice];
                snprintf(notice,sizeof notice,"%s",feature_view_sync_notice);
                feature_view_sync_notice[0]=0;
                feature_page(13);
                if(keep_selected>=0&&keep_selected<item_count)mfw_selected=keep_selected;
                if(notice[0]){
                    char text[96];
                    snprintf(text,sizeof text,"%s · 叠层未同步",notice);
                    message(text);
                }
            }
            if (!strncmp(mfw_child_action,"back-focus-",11) && mfw_preview==5) {
                char keep[sizeof status];int keep_selected=mfw_selected;
                snprintf(keep,sizeof keep,"%s",status);
                feature_page(5);
                if(keep_selected>=0&&keep_selected<item_count)mfw_selected=keep_selected;
                message(keep);
            }
            /* A failed stop / keep-awake still rewrote (or failed to
             * rewrite) the daemon/lease files: rebuild page 14 so the
             * rows and any published failure stay visible and retryable. */
            if ((!strcmp(mfw_child_action,"interval-stop")||
                 !strcmp(mfw_child_action,"keepawake-on")||
                 !strcmp(mfw_child_action,"keepawake-off")) && mfw_preview==14) {
                char pressed[64];
                snprintf(pressed,sizeof pressed,"%s",mfw_selected>=0&&mfw_selected<item_count?items[mfw_selected].command:"");
                feature_page(14);
                feature_interval_restore_focus(pressed);
                message(!strcmp(mfw_child_action,"interval-stop")?"间隔拍摄停止失败":"临时防休眠操作失败");
            }
            /* A failed interval start stays on page 14 like the toggles
             * above: rebuild so the published failure is visible, keep
             * the start/stop toggle row focused and retryable. */
            if (!strcmp(mfw_child_action,"interval-start") && mfw_preview==14) {
                char keep[sizeof status],pressed[64];
                snprintf(keep,sizeof keep,"%s",status);
                snprintf(pressed,sizeof pressed,"%s",mfw_selected>=0&&mfw_selected<item_count?items[mfw_selected].command:"");
                feature_page(14);
                feature_interval_restore_focus(pressed);
                message(keep);
            }
        }
    } else if (busy_kind == 6) {
        /* A hot preview is best-effort: a failure keeps the local preview and
         * the card state untouched, so it must not raise the submit banner.
         * Confirmation is handled by the separate apply child. */
        const char *tag="LUT_HUD_PREVIEW_HOT";
        /* Successful hot updates are browsing state, not commit evidence:
         * keep them in the bounded RAM log. A repeated identical failure
         * keeps the first full stderr record and only reports changes (new
         * recipe, recovery, or a power-of-two repeat count). */
        static int hot_fail_recipe=-2;
        static unsigned hot_fail_count;
        static long long hot_fail_at;
        long long hot_now=now_ms();
        if(success||browse_wait){
            const char *transaction=strstr(output,"Hot transaction:");
            int len=transaction?(int)strcspn(transaction,"\r\n"):0;
            if(browse_wait)lut_hud_last_sent_valid=0;
            nx_ui_log("%s rc=%d recipe=%d elapsed_ms=%lld %.*s",tag,WEXITSTATUS(code),
                busy_recipe,hot_now-child_started,len,transaction?transaction:"");
            if(success&&hot_fail_count){
                fprintf(stderr,"%s recovered repeats=%u\n",tag,hot_fail_count);
                hot_fail_count=0;hot_fail_recipe=-2;
            }
        }else if(hot_fail_recipe!=busy_recipe||hot_now-hot_fail_at>5000){
            lut_hud_last_sent_valid=0;
            hot_fail_recipe=busy_recipe;hot_fail_count=1;hot_fail_at=hot_now;
            char detail[192];size_t used=0;
            for(const char *p=output;*p&&used<sizeof detail-1;p++)
                detail[used++]=(*p=='\n'||*p=='\r')?' ':*p;
            detail[used]=0;
            fprintf(stderr,"%s failed elapsed_ms=%lld recipe=%d detail=%.160s\n",
                tag,hot_now-child_started,busy_recipe,detail);
        }else{
            lut_hud_last_sent_valid=0;
            hot_fail_count++;hot_fail_at=hot_now;
            if(!(hot_fail_count&(hot_fail_count-1)))
                nx_ui_log("%s failed repeat=%u recipe=%d elapsed_ms=%lld",
                    tag,hot_fail_count,busy_recipe,hot_now-child_started);
        }
        /* Reaped normally: the shared tail handles lut_hud_restore_pending
         * and starts lut_hud_start_restore() when an undo was deferred. */
        if(lut_hud_restore_off){lut_preview_due=0;lut_refresh_preview();}
        lut_hud_hot_complete(0);
    } else if (busy_kind == 7) {
        if(success)nx_ui_log("LUT_HUD_PREVIEW_RESTORE ok=1");
        else fprintf(stderr,"LUT_HUD_PREVIEW_RESTORE ok=0\n");
        if(lut_hud_restore_off){lut_preview_due=0;lut_refresh_preview();}
        lut_hud_restore_pending=0;
        dirty=1;
    } else if (busy_kind == 1) {
        was_commit = queue.committing;
        int request_index = lut_mode && lut_request_inflight_valid ? lut_request_index(&lut_request_inflight) : busy_recipe;
        if (request_index < 0) request_index = busy_recipe;
        /* H2: four distinct persistence outcomes — applied+saved (plain
         * success), PERSIST-WARNING (not saved), PERSIST-UNCONFIRMED
         * (published by rename, directory durability unproven) and plain
         * failure. Each keeps its own draft/retry semantics. */
        int persist_unconfirmed=lut_mode&&strstr(output,"PERSIST-UNCONFIRMED");
        nx_queue_done(&queue, success);
        if (queue.desired >= 0 && queue.desired != request_index) preview_status();
        else if (success) {
            if (lut_mode && lut_request_inflight_valid && lut_request_inflight.is_off) {
                snprintf(status, sizeof status, "LUT 已关闭 · 原厂拍摄%s",
                    persist_unconfirmed ? " · 保存耐久未确认" : strstr(output, "PERSIST-WARNING") ? " · 未保存到卡" : "");
            }
            else if (lut_mode && persist_unconfirmed) snprintf(status, sizeof status, "已应用 %s · 保存耐久未确认，可重试", recipes[request_index].label);
            else if (lut_mode && strstr(output, "PERSIST-WARNING")) snprintf(status, sizeof status, "已暂存 %s · 未保存到卡，仅本次有效", recipes[request_index].label);
            else if (lut_mode && strstr(output, "LUT_PREVIEW_DEFERRED")) snprintf(status, sizeof status, "已保存 %s · 强度 %d%% · 取景恢复后同步预览", recipes[request_index].label, lut_request_inflight.strength);
            else if (lut_mode && strstr(output, "LUT_PREVIEW_BUSY_PENDING")) snprintf(status, sizeof status, "已保存 %s · 强度 %d%% · 拍摄结束后生效", recipes[request_index].label, lut_request_inflight.strength);
            else if (lut_mode) snprintf(status, sizeof status, "已暂存 %s · 强度 %d%% · 等待原厂 LUT 重载", recipes[request_index].label, lut_request_inflight.strength);
            else snprintf(status, sizeof status, "预览已应用：%s", recipes[busy_recipe].label);
            dirty = 1;
        } else message(lut_mode && strstr(output, "PREVIEW-WARNING")
                       ? "照片 LUT 已选择，预览更新失败 · 可重新选择以重试"
                       : "应用失败 · 可重新选择以重试");
        if(lut_mode&&!success){
            lut_submit_failed=1;lut_exit_after_save=0;lut_leave_flush_after=0;
            /* Failure keeps every draft for an explicit retry and drops any
             * queued redispatch, so stale parameters can never run alone. */
            queue.desired=-1;queue.commit_requested=0;
            if(lut_request_inflight_valid)lut_draft_mark_unconfirmed(&lut_request_inflight);
        }
        if(was_commit&&success&&lut_mode&&!strstr(output,"PERSIST-WARNING")&&!persist_unconfirmed&&lut_request_inflight_valid) {
            int flush_target=lut_leave_flush_after,flush_failed=0;
            /* All drafts (including the committed look's texture) persist only
             * after the engine apply succeeded. A partial failure keeps the
             * failed drafts and leaves the panel interactive for retry. */
            if(flush_target&&lut_look_draft_count&&lut_drafts_flush())flush_failed=1;
            /* The engine applied and persisted exactly this request; the
             * writeback credits the request, never the live edit buffer. */
            if(!flush_failed)lut_draft_drop(lut_request_inflight.key);
            lut_baseline_load(request_index);
            lut_hud_preview_used=0;
            lut_preview_due=0;
            lut_refresh_preview();
            lut_origin_selected=request_index;lut_origin_strength=lut_request_inflight.strength;
            lut_origin_tune=lut_request_inflight.tune;
            lut_origin_fx=lut_request_inflight.fx;
            lut_confirm_durable=!flush_failed;
            lut_draft=lut_current_dirty();lut_saved_config=!flush_failed;dirty=1;
            if(flush_failed){
                lut_submit_failed=1;lut_leave_flush_after=0;lut_exit_after_save=0;
                fprintf(stderr,"LUT_LEAVE_FLUSH_FAILED remaining=%d target=%d\n",lut_look_draft_count,flush_target);
                message("部分调整保存未确认 · 请重试或继续编辑");
                if(!panel_yielded){
                    queue.close_requested=0;queue.commit_requested=0;
                    if(panel_input.unmapped && !panel_show())request_s1_close();
                }
            } else {
                lut_submit_failed=0;
                if(flush_target){
                    fprintf(stderr,"LUT_LEAVE_FLUSH_OK target=%d\n",flush_target);
                    if(flush_target==1){
                        if(lut_panel_preview_worker||(lut_carousel&&!panel_input.unmapped))queue.close_requested=1;
                        else quit=1;
                    }
                    else if(flush_target==2)mfw_return_requested=1;
                    lut_leave_flush_after=0;
                } else {
                    if(lut_request_inflight.exit_after==1){
                        if(lut_panel_preview_worker||(lut_carousel&&!panel_input.unmapped))queue.close_requested=1;
                        else quit=1;
                    }
                    else if(lut_request_inflight.exit_after==2)mfw_return_requested=1;
                }
                lut_exit_after_save=0;
            }
            lut_request_inflight_valid=0;
        }else if(was_commit&&success&&!lut_mode)quit=1;
        if(lut_mode&&success&&strstr(output,"PERSIST-WARNING")){
            lut_submit_failed=2;lut_exit_after_save=0;lut_leave_flush_after=0;
            /* The engine could not save the per-look tuning: keep the
             * committed look's own draft recoverable for an explicit retry. */
            if(lut_request_inflight_valid)lut_draft_mark_unconfirmed(&lut_request_inflight);
        }
        if(lut_mode&&success&&persist_unconfirmed&&lut_request_inflight_valid) {
            /* H2: the camera received the request and the file content is
             * live, but directory durability is unproven. Credit the applied
             * request, keep its draft as durability_pending for a real
             * same-value retry, and stay in the panel. */
            lut_draft_mark_unconfirmed(&lut_request_inflight);
            lut_baseline_load(request_index);
            lut_origin_selected=request_index;lut_origin_strength=lut_request_inflight.strength;
            lut_origin_tune=lut_request_inflight.tune;
            lut_origin_fx=lut_request_inflight.fx;
            lut_submit_failed=1;lut_exit_after_save=0;lut_leave_flush_after=0;lut_saved_config=0;dirty=1;
            queue.close_requested=0;queue.commit_requested=0;
            fprintf(stderr,"LUT_PERSIST_UNCONFIRMED key=%s generation=%u\n",
                lut_request_inflight.key,lut_request_inflight.generation);
            if (panel_input.unmapped && !panel_show()) request_s1_close();
        }
        if (was_commit && success && lut_mode && strstr(output, "PERSIST-WARNING") && !panel_yielded) {
            queue.close_requested = 0; queue.commit_requested = 0;
            if (panel_input.unmapped && !panel_show()) request_s1_close();
        }
        if (!success && !panel_yielded) {
            queue.close_requested = 0; queue.commit_requested = 0;
            if (panel_input.unmapped) {
                if (!panel_show()) request_s1_close();
            }
        }
    } else if (busy_kind == 3) {
        if (success && load_menu(pending_menu)) message("请选择菜单项");
        else message("子菜单生成失败 · 可重新进入");
        pending_menu[0] = 0;
    } else if (busy_kind == 4) {
        refresh_services(1);
        if (!services.known) message("服务状态读取失败 · 请重试");
        else {
            snprintf(status, sizeof status, "%sTelnet 已%s · FTP 已%s", success ? "" : "未完全成功 · ",
                services.telnet ? "开启" : "关闭", services.ftp ? "开启" : "关闭");
            dirty = 1;
        }
    } else {
        message(success ? "命令已完成" : "命令失败 · 详情见日志");
    }
    dirty = 1;
}
static int copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb"), *out; char buf[4096]; size_t n; int ok = 1;
    if (!in) return 0;
    out = fopen(to, "wb");
    if (!out) { fclose(in); return 0; }
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    if (ferror(in)) ok = 0;
    fclose(in); if (fclose(out) != 0) ok = 0;
    if (ok && chmod(to, 0755) != 0) ok = 0;
    if (!ok) unlink(to);
    return ok;
}
static void activate_item(int index) {
    struct nx_item *it = &items[index];
    char source[NXUI_PATH], target[NXUI_PATH], command[1024];
    const char *name = base_name(it->command); size_t i;
    fprintf(stderr, "ACTION item=%d checkbox=%d\n", index, it->checkbox);
    if (child) { message("请等待当前操作完成"); return; }
    if (strstr(it->command, "gui_exit.sh")) { queue.close_requested = 1; return; }
    if (it->command[0] == '@') {
        if (strstr(it->command, "gui_filmlab1b")) { menu = 0; resize_panel(); return; }
        if (live && (!strncmp(it->command, "@/tmp/gui_br.", 13) ||
                     !strncmp(it->command, "@/tmp/gui_ramp.", 15))) {
            /* The legacy generator runs six global syncs. These volatile menu
             * files need no disk flush, and need not delay every UI opening. */
            snprintf(pending_menu, sizeof pending_menu, "%s", it->command);
            if (!start_child(3, -1, "sed '/^sync;/d' ./br_menu.sh | /bin/bash"))
                message("无法生成子菜单");
            return;
        }
        load_menu(it->command); return;
    }
    if (!strcmp(it->command, " ") || !*it->command) return;
    /* A menu operation supersedes any browsing request not yet dispatched. */
    queue.desired = queue.applied = -1;
    if (!it->checkbox && !strcmp(name, "telnet_toggle.sh")) {
        if (!live) { message("演示模式 · 未更改服务"); return; }
        refresh_services(1);
        if (!services.known) { message("无法读取服务状态 · 请重试"); return; }
        snprintf(command, sizeof command, "./telnet_toggle.sh --ui %s", services.telnet && services.ftp ? "disable" : "enable");
        if (start_child(4, -1, command)) message(services.telnet && services.ftp ? "正在关闭 Telnet/FTP…" : "正在开启 Telnet/FTP…");
        else message("服务操作启动失败");
        return;
    }
    if (!it->checkbox) { start_child(2, -1, it->command); return; }
    if (!strcmp(name, "toggle_dial_lock.sh")) {
        if (!live) { message("演示模式 · 未更改开关"); return; }
        snprintf(command, sizeof command, "./%stoggle_dial_lock.sh", checked(name) ? "off_" : "");
        start_child(2, -1, command);
        return;
    }
    /* Legacy checkbox semantics: auto/<script> is a copy, off_<script> stops it. */
    for (i = 0; name[i]; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= 'A' && name[i] <= 'Z') ||
            (name[i] >= '0' && name[i] <= '9') || name[i] == '_' || name[i] == '-' || name[i] == '.')) return;
    if (!i || strstr(name, "..") || !strcmp(name, "a_init.sh")) return;
    if (!live) { message("演示模式 · 未更改开关"); return; }
    snprintf(target, sizeof target, "%s/auto/%s", root, name);
    if (checked(name)) {
        if (unlink(target) != 0) { message("无法关闭开关"); return; }
        snprintf(source, sizeof source, "%s/off_%s", root, name);
        snprintf(command, sizeof command, "./off_%s", name);
        if (access(source, R_OK) == 0) start_child(2, -1, command);
        else message("已关闭自动执行");
    } else {
        snprintf(source, sizeof source, "%s/%s", root, name);
        snprintf(command, sizeof command, "./auto/%s", name);
        if (!copy_file(source, target)) { fprintf(stderr, "COPY failed errno=%d\n", errno); message("无法启用开关"); return; }
        start_child(2, -1, command);
    }
    dirty = 1;
}
#define NX_TABLE_CACHE_SLOTS 72
#include "nxui_qr.h"
#include "nxui_lut_panel.h"
#include "nxui_feature_wireless.h"
#include "nxui_feature_draw.h"
#include "nxui_srw.h"
#include "../../runtime/nx_texture_jpeg.h"
static char texture_src[NXUI_PATH],texture_dst[NXUI_PATH];
static void texture_list_jpegs(void) {
    int n=srwui_scan_media(1);
    srwui_collect_free();
    if(!n)feature_add("没有 JPEG 照片","unavailable","",0);
    for(int i=0;i<n&&i<NXUI_MAX_ITEMS;i++){
        const char *path=srwui_files[i];
        const char *slash=strrchr(path,'/');
        const char *name=slash?slash+1:path;
        char cmd[40],dir[80]="";
        if(name>path){
            const char *p=name-1;
            while(p>path&&p[-1]!='/')--p;
            snprintf(dir,sizeof dir,"%.*s",(int)(name-p-1),p);
        }
        snprintf(cmd,sizeof cmd,"texture-photo-%d",i);
        feature_add(name,cmd,dir,1);
    }
}
static int texture_choose_jpeg(int index) {
    if(index<0||index>=srwui_file_count||!nx_tex_active(feature_tex_fx))return 0;
    snprintf(texture_src,sizeof texture_src,"%s",srwui_files[index]);
    return srwui_next_output(texture_src,texture_dst,sizeof texture_dst)==0;
}
static int texture_save_jpeg(void) {
    return nx_texture_jpeg_recode_file(texture_src,texture_dst,feature_tex_fx,
            (unsigned)now_ms(),94,NX_TEXTURE_JPEG_COPY_APP)?1:0;
}
static const char *texture_output_name(void) {
    static char notice[96];
    snprintf(notice,sizeof notice,"已另存 %.64s",srwui_display_name(texture_dst));
    return notice;
}
/* ---- W04: in-place catalogue refresh for an already-open LUT panel ----
 * load_lut_choices() resets selection, queue, tune and preview state, so
 * a refresh snapshots every index-bearing field by stable look id (never
 * by row number), reloads, then remaps. The per-look draft table is keyed
 * by id and survives the reload itself; the selected look's strength,
 * micro-tune and persisted baseline are restored explicitly. A failed
 * reload keeps the previous recipe snapshot untouched. While a child,
 * a commit, a panel preview worker or the leave dialog owns the panel,
 * the refresh is deferred (the signal is not consumed) so no in-flight
 * or unsubmitted preview can be duplicated or re-pointed. */
static int lut_catalog_index_of(const char *key) {
    if(!key||!*key)return -1;
    for(int i=0;i<count;i++)if(!strcmp(recipes[i].key,key))return i;
    return -1;
}
static int lut_catalog_remap_saved(int saved,const char *key) {
    if(saved<0)return -1;
    return lut_catalog_index_of(key);
}
static void lut_catalog_refresh(const char *version) {
    static struct nx_recipe backup[NXUI_MAX_LUT_CHOICES];
    static char memory_keys[NX_LUT_CATEGORY_COUNT][64];
    static unsigned char memory_valid[NX_LUT_CATEGORY_COUNT];
    if(!lut_catalog_path[0]||count<=0)return;
    if(child||queue.commit_requested||queue.close_requested||lut_request_pending_valid||
       lut_panel_preview_worker||lut_leave_dialog||panel_input.unmapped)return;
    int old_count=count,selected_saved=selected;
    memcpy(backup,recipes,sizeof recipes);
    char selected_key[64]="__off",origin_key[64]="",desired_key[64]="",applied_key[64]="",
        running_key[64]="",sent_key[64]="",reference_key[64]="",tuned_key[64]="",
        list_cursor_key[64]="",row_cursor_key[64]="";
    if(selected_saved>=0&&selected_saved<old_count)
        snprintf(selected_key,sizeof selected_key,"%s",recipes[selected_saved].key);
    if(lut_origin_selected>=0&&lut_origin_selected<old_count)
        snprintf(origin_key,sizeof origin_key,"%s",recipes[lut_origin_selected].key);
    if(queue.desired>=0&&queue.desired<old_count)
        snprintf(desired_key,sizeof desired_key,"%s",recipes[queue.desired].key);
    if(queue.applied>=0&&queue.applied<old_count)
        snprintf(applied_key,sizeof applied_key,"%s",recipes[queue.applied].key);
    if(queue.running>=0&&queue.running<old_count)
        snprintf(running_key,sizeof running_key,"%s",recipes[queue.running].key);
    if(lut_hud_last_sent_valid&&lut_hud_last_sent_selected>=0&&lut_hud_last_sent_selected<old_count)
        snprintf(sent_key,sizeof sent_key,"%s",recipes[lut_hud_last_sent_selected].key);
    if(lut_reference_index>=0&&lut_reference_index<old_count)
        snprintf(reference_key,sizeof reference_key,"%s",recipes[lut_reference_index].key);
    if(lut_reference_tuned_index>=0&&lut_reference_tuned_index<old_count)
        snprintf(tuned_key,sizeof tuned_key,"%s",recipes[lut_reference_tuned_index].key);
    lut_ensure_filtered();
    if(lut_list_cursor>=0&&lut_list_cursor<lut_filtered_count)
        snprintf(list_cursor_key,sizeof list_cursor_key,"%s",recipes[lut_filtered[lut_list_cursor]].key);
    if(lut_full_row_cursor>=0&&lut_full_row_cursor<lut_filtered_count)
        snprintf(row_cursor_key,sizeof row_cursor_key,"%s",recipes[lut_filtered[lut_full_row_cursor]].key);
    for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++){
        memory_valid[g]=0;
        if(lut_hud_group_pick_memory[g]>0&&lut_hud_group_pick_memory[g]<old_count){
            memory_valid[g]=1;
            snprintf(memory_keys[g],sizeof memory_keys[g],"%s",recipes[lut_hud_group_pick_memory[g]].key);
        }
    }
    int origin_saved=lut_origin_selected,desired_saved=queue.desired,applied_saved=queue.applied,
        running_saved=queue.running,sent_saved=lut_hud_last_sent_selected,
        reference_saved=lut_reference_index,tuned_saved=lut_reference_tuned_index;
    int strength_saved=lut_strength,base_strength_saved=lut_base_strength,origin_strength_saved=lut_origin_strength;
    unsigned fx_saved=lut_fx,base_fx_saved=lut_base_fx,origin_fx_saved=lut_origin_fx;
    struct nx_lut_tune tune_saved=lut_tune,base_tune_saved=lut_base_tune,origin_tune_saved=lut_origin_tune,
        last_sent_tune_saved=lut_hud_last_sent_tune;
    int category_saved=lut_category,category_focus_saved=lut_category_focus,toolbar_focus_saved=lut_toolbar_focus;
    int edit_saved=lut_edit,field_saved=lut_field,list_open_saved=lut_list_open;
    int hud_drawer_saved=lut_hud_drawer,hud_group_menu_saved=lut_hud_group_menu;
    int full_catalog_saved=lut_full_catalog,full_param_focus_saved=lut_full_param_focus,full_column_saved=lut_full_column;
    int full_group_scroll_saved=lut_full_group_scroll,full_list_scroll_saved=lut_full_list_scroll;
    int list_cursor_saved=lut_list_cursor,row_cursor_saved=lut_full_row_cursor;
    struct nx_queue queue_saved=queue;
    int preview_shown_saved=lut_preview_shown;
    long long preview_due_saved=lut_preview_due,preview_until_saved=lut_preview_until,hud_preview_due_saved=lut_hud_preview_due;
    unsigned hud_preview_seq_saved=lut_hud_preview_seq,hud_preview_due_seq_saved=lut_hud_preview_due_seq,
        hud_preview_active_seq_saved=lut_hud_preview_active_seq;
    int hud_preview_used_saved=lut_hud_preview_used,
        hud_restore_off_saved=lut_hud_restore_off,hud_restore_strength_saved=lut_hud_restore_strength;
    char hud_restore_path_saved[512];
    snprintf(hud_restore_path_saved,sizeof hud_restore_path_saved,"%s",lut_hud_restore_path);
    int hud_last_sent_valid_saved=lut_hud_last_sent_valid,hud_last_sent_strength_saved=lut_hud_last_sent_strength;
    int submit_failed_saved=lut_submit_failed,saved_config_saved=lut_saved_config,confirm_durable_saved=lut_confirm_durable;
    int favorite_notice_saved=lut_favorite_notice,reference_dirty_saved=lut_reference_dirty;
    char status_saved[sizeof status];
    snprintf(status_saved,sizeof status_saved,"%s",status);
    lut_prefetch_cancel();
    if(!load_lut_choices(lut_catalog_path)){
        memcpy(recipes,backup,sizeof recipes);count=old_count;
        snprintf(status,sizeof status,"%s",status_saved);
        fprintf(stderr,"LUT_CATALOG_REFRESH failed version=%s keeping snapshot count=%d\n",version,old_count);
        dirty=1;
        lut_prefetch_schedule();
        return;
    }
    int found_selected=lut_catalog_index_of(selected_key);
    if(found_selected>=0){
        selected=found_selected;
        lut_tune=tune_saved;lut_strength=strength_saved;
        lut_fx=fx_saved;lut_base_fx=base_fx_saved;lut_origin_fx=origin_fx_saved;
        lut_base_tune=base_tune_saved;lut_base_strength=base_strength_saved;
        lut_origin_tune=origin_tune_saved;lut_origin_strength=origin_strength_saved;
        lut_edit=edit_saved;lut_field=field_saved;
    }else{
        /* The browsed look left the catalogue: load the clamped row's own
         * preset, draft and texture baseline instead of keeping the state
         * loaded for the old active look. */
        selected=selected_saved>=0&&selected_saved<count?selected_saved:count-1;
        if(selected<0)selected=0;
        lut_baseline_load(selected);
        lut_fx=lut_base_fx;
        int slot=selected>0?lut_draft_slot(recipes[selected].key):-1;
        if(slot>=0){
            lut_tune=lut_look_drafts[slot].tune;lut_strength=lut_look_drafts[slot].strength;
            lut_fx=lut_look_drafts[slot].fx;
        }else{
            lut_tune=lut_base_tune;lut_strength=lut_base_strength;
        }
    }
    lut_origin_selected=lut_catalog_remap_saved(origin_saved,origin_key);
    lut_draft=lut_current_dirty();
    queue=queue_saved;
    queue.desired=lut_catalog_remap_saved(desired_saved,desired_key);
    queue.applied=lut_catalog_remap_saved(applied_saved,applied_key);
    queue.running=lut_catalog_remap_saved(running_saved,running_key);
    lut_category=category_saved;
    if(!lut_category_available(lut_category))lut_category=selected>0?lut_brand[selected]:0;
    if(selected>0&&!lut_in_group(selected)&&lut_category_available(lut_brand[selected]))
        lut_category=lut_brand[selected];
    lut_category_focus=category_focus_saved;lut_toolbar_focus=toolbar_focus_saved;
    lut_list_open=list_open_saved;
    lut_hud_drawer=hud_drawer_saved;lut_hud_group_menu=hud_group_menu_saved;
    lut_full_catalog=full_catalog_saved;lut_full_param_focus=full_param_focus_saved;
    lut_preview_shown=preview_shown_saved;lut_preview_due=preview_due_saved;lut_preview_until=preview_until_saved;
    lut_hud_preview_due=hud_preview_due_saved;lut_hud_preview_used=hud_preview_used_saved;
    lut_hud_preview_seq=hud_preview_seq_saved;
    lut_hud_preview_due_seq=hud_preview_due_seq_saved;
    lut_hud_preview_active_seq=hud_preview_active_seq_saved;
    lut_hud_restore_off=hud_restore_off_saved;
    lut_hud_restore_strength=hud_restore_strength_saved;
    snprintf(lut_hud_restore_path,sizeof lut_hud_restore_path,"%s",hud_restore_path_saved);
    lut_hud_last_sent_valid=hud_last_sent_valid_saved;lut_hud_last_sent_strength=hud_last_sent_strength_saved;
    lut_hud_last_sent_tune=last_sent_tune_saved;
    if(lut_hud_last_sent_valid){
        int remapped=lut_catalog_remap_saved(sent_saved,sent_key);
        if(remapped>=0)lut_hud_last_sent_selected=remapped;else lut_hud_last_sent_valid=0;
    }
    lut_submit_failed=submit_failed_saved;lut_saved_config=saved_config_saved;
    lut_confirm_durable=confirm_durable_saved;lut_favorite_notice=favorite_notice_saved;
    lut_reference_dirty=found_selected>=0?reference_dirty_saved:1;
    lut_reference_index=lut_catalog_remap_saved(reference_saved,reference_key);
    lut_reference_tuned_index=lut_catalog_remap_saved(tuned_saved,tuned_key);
    for(int g=0;g<NX_LUT_CATEGORY_COUNT;g++)
        if(memory_valid[g]){
            int remapped=lut_catalog_index_of(memory_keys[g]);
            lut_hud_group_pick_memory[g]=remapped>=0?remapped:-1;
        }
    lut_filtered_category=-1;lut_ensure_filtered();
    lut_list_cursor=list_cursor_saved;
    {
        int cursor_pos=-1;
        for(int i=0;i<lut_filtered_count;i++)
            if(!strcmp(recipes[lut_filtered[i]].key,list_cursor_key)){cursor_pos=i;break;}
        if(cursor_pos>=0)lut_list_cursor=cursor_pos;
        else{lut_list_cursor=0;for(int i=1;i<selected;i++)if(lut_in_group(i))lut_list_cursor++;}
    }
    if(lut_hud){lut_hud_build_cards();lut_hud_follow();}
    if(lut_full_minimal){
        lut_full_sync_catalog();
        int row_pos=-1;
        for(int i=0;i<lut_filtered_count;i++)
            if(!strcmp(recipes[lut_filtered[i]].key,row_cursor_key)){row_pos=i;break;}
        if(row_pos>=0){
            lut_full_row_cursor=row_pos;
            lut_full_clamp_scroll(&lut_full_list_scroll,row_pos,lut_filtered_count,LUT_FULL_ROWS_VISIBLE);
        }else{
            lut_full_list_scroll=full_list_scroll_saved;
            if(lut_full_list_scroll<0)lut_full_list_scroll=0;
        }
        (void)row_cursor_saved;
        {
            int groups[NX_LUT_CATEGORY_COUNT],ng=lut_full_group_array(groups);
            for(int i=0;i<ng;i++)if(groups[i]==category_saved)lut_full_group_cursor=i;
            lut_full_clamp_scroll(&lut_full_group_scroll,lut_full_group_cursor,ng,LUT_FULL_GROUPS_VISIBLE);
        }
        (void)full_group_scroll_saved;
        lut_full_column=full_column_saved;
    }
    snprintf(status,sizeof status,"%s",status_saved);
    fprintf(stderr,"LUT_CATALOG_REFRESH version=%s count=%d selected=%s found=%d\n",
            version,count,recipes[selected].key,found_selected>=0);
    dirty=1;
    lut_prefetch_schedule();
}
static void lut_catalog_tick(long long now) {
    if(!lut_mode||!lut_catalog_path[0])return;
    if(now<lut_catalog_check_due)return;
    lut_catalog_check_due=now+NX_LUT_CATALOG_CHECK_MS;
    if(child||queue.commit_requested||queue.close_requested||lut_request_pending_valid||
       lut_panel_preview_worker||lut_leave_dialog||panel_input.unmapped)return;
    char version[17];
    if(!lut_catalog_read_version(version))return;
    if(!strcmp(version,lut_catalog_seen))return;
    /* Consume the version even if the reload fails: the previous snapshot
     * stays on screen and the next publish (a new version) retries, so a
     * persistently invalid catalogue can never turn this into SD polling. */
    snprintf(lut_catalog_seen,sizeof lut_catalog_seen,"%s",version);
    lut_catalog_refresh(version);
}
static void draw_mfw_home(void) {
    int activate=-1,open_texture=0;
    struct nk_style_button saved=ctx->style.button;
    ctx->style.button.rounding=8;
    ctx->style.button.border=0;
    ctx->style.button.text_alignment=NK_TEXT_CENTERED;
    ctx->style.button.hover=nk_style_item_color(nk_rgb(48,54,62));
    if(nk_begin(ctx,"NXWA",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)) {
        const float area=(float)width-32;
        const struct nk_user_font *font=ctx->style.font;
        const struct nk_user_font *small=panel_hint_font();
        nk_layout_space_begin(ctx,NK_STATIC,(float)height-18,12);
        int tex_on=nx_tex_enabled(nx_ui_data_root());
        lut_place(4,0,area-(tex_on?332:132),46);
        nk_label(ctx,"NX300M",NK_TEXT_LEFT);
        if(tex_on){
            lut_place(area-312,0,192,46);
            open_texture=nk_button_label(ctx,"柔光与颗粒");
        }
        lut_place(area-112,0,116,46);
        if(nk_button_label(ctx,"关闭"))queue.close_requested=1;

        if(item_count>0) {
            const float gap=8;
            const float card=(area-(item_count-1)*gap)/item_count;
            struct nk_command_buffer *c=nk_window_get_canvas(ctx);
            for(int i=0;i<item_count;i++) {
                const char *label=items[i].label;
                if(!strcmp(items[i].command,"preview-toggle"))
                    label=feature_preview_enabled?"取景预览 开":"取景预览 关";
                float cx=4+i*(card+gap);
                int focused=i==mfw_selected;
                lut_place(cx,58,card,106);
                struct nk_rect box=nk_widget_bounds(ctx);
                if(lut_button("",focused)) {
                    mfw_selected=i;activate=i;
                }
                char first[sizeof items[i].label],second[sizeof items[i].label];
                lut_hud_split_name(label,(int)box.w-24,small,first,sizeof first,second,sizeof second,1);
                struct nk_color ink=focused?nk_rgb(255,255,255):saved.text_normal;
                if(*second){
                    float step=small->height+4;
                    box.y-=step*.5f;
                    lut_hud_center_ink(c,box,first,small,ink);
                    box.y+=step;
                    lut_hud_center_ink(c,box,second,small,ink);
                }else lut_hud_center_ink(c,box,first,small,ink);
                if(focused)
                    nk_fill_rect(c,nk_layout_space_rect_to_screen(ctx,nk_rect(cx+8,58,card-16,3)),1,nk_rgb(56,182,255));
            }
        }

        char lens[32]="未记录";
        if(feature_lens_selected>=0)snprintf(lens,sizeof lens,"%d mm",feature_focal);
        const char *labels[]={"实时预览","模式拨盘","当前镜头"};
        const char *values[]={feature_preview_enabled?"开":"关",
            feature_mode_locked<0?"未确认":feature_mode_locked?"已锁定":"未锁定",lens};
        struct nk_color val_colors[]={
            feature_preview_enabled?nk_rgb(150,232,186):nk_rgb(165,178,193),
            feature_mode_locked==1?nk_rgb(150,232,186):feature_mode_locked==0?nk_rgb(240,190,120):nk_rgb(165,178,193),
            feature_lens_selected>=0?nk_rgb(224,233,241):nk_rgb(165,178,193)
        };
        float cell=(area-16)/3;
        struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
        for(int i=0;i<3;i++) {
            struct nk_rect box=nk_layout_space_rect_to_screen(ctx,nk_rect(4+i*(cell+8),178,cell,40));
            nk_fill_rect(canvas,box,6,nk_rgb(36,41,49));
            nk_stroke_rect(canvas,box,6,1,nk_rgba(255,255,255,18));
            struct nk_rect text=nk_rect(box.x+10,box.y+(box.h-small->height)/2,box.w-20,small->height);
            int len=(int)strlen(values[i]);
            float value_width=small->width(small->userdata,small->height,values[i],len);
            struct nk_rect value=nk_rect(text.x+text.w-value_width,text.y,value_width+1,text.h);
            nk_draw_text(canvas,text,labels[i],(int)strlen(labels[i]),small,nk_rgba(0,0,0,0),nk_rgb(165,178,193));
            nk_draw_text(canvas,value,values[i],len,small,nk_rgba(0,0,0,0),val_colors[i]);
        }
        nk_style_set_font(ctx,small);
        lut_place(4,223,area,24);
        nk_label_colored(ctx,child?"● 正在执行…":*status?status:"◀ ▶ 选择    OK 进入    MENU 关闭",
            NK_TEXT_LEFT,nk_rgb(165,178,193));
        nk_style_set_font(ctx,font);
        nk_layout_space_end(ctx);
    }
    nk_end(ctx);ctx->style.button=saved;
    nk_xlib_render(window,nk_rgb(23,24,26));nx_cpu_flush(display);
    if(open_texture&&!child&&!queue.close_requested)feature_action("texture");
    else if(activate>=0&&!queue.close_requested)activate_mfw_item(activate);
}
static void draw(void) {
    char line[320]; int i, start;
    struct nk_color accent = nk_rgb(88, 174, 255);
    if(lut_mode){draw_lut_panel();return;}
    if (mfw_services) {
        if(mfw_preview==12){draw_srw_page();return;}
        if(mfw_preview>=3){draw_feature_page();return;}
        if(mfw_home()){draw_mfw_home();return;}
        int activate=-2;
        struct nk_style_button saved=ctx->style.button;
        const struct nk_user_font *font=ctx->style.font;
        ctx->style.button.rounding=8;
        ctx->style.button.border=0;
        ctx->style.button.text_alignment=NK_TEXT_CENTERED;
        if (nk_begin(ctx, "NXWA", nk_rect(0, 0, (float)width, (float)height), NK_WINDOW_NO_SCROLLBAR)) {
            nk_layout_row_begin(ctx, NK_STATIC, 46, 2);
            nk_layout_row_push(ctx, (float)(width-148));
            nk_label(ctx,mfw_preview==2?"调试":mfw_preview==1||mfw_quick?"取景预览":"NX300M",NK_TEXT_LEFT);
            nk_layout_row_push(ctx, 116);
            if (nk_button_label(ctx, mfw_preview ? "返回" : "关闭")) {
                if (mfw_preview && !child) activate=-1;
                else if (!mfw_preview) queue.close_requested = 1;
            }
            nk_layout_row_end(ctx);
            if (!mfw_quick && *mfw_status) {
              nk_style_set_font(ctx,panel_hint_font());
              nk_layout_row_dynamic(ctx, 96, 1);
              if (nk_group_begin(ctx, "mfw-status", 0)) {
                const char *begin = mfw_status;
                while (*begin) {
                    const char *end = strchr(begin, '\n');
                    int length = end ? (int)(end - begin) : (int)strlen(begin);
                    if (length && begin[length-1] == '\r') length--;
                    nk_layout_row_dynamic(ctx, 24, 1);
                    nk_text(ctx, begin, length, NK_TEXT_LEFT);
                    if (!end) break;
                    begin = end + 1;
                }
                nk_group_end(ctx);
              }
              nk_style_set_font(ctx,font);
            }
            nk_layout_row_dynamic(ctx, 46, mfw_quick ? 1 : 2);
            for (i = 0; i < item_count; i++) {
                if (!strcmp(items[i].command, "preview-toggle"))
                    snprintf(line, sizeof line,"取景预览  %s",feature_preview_enabled?"开":"关");
                else snprintf(line, sizeof line,"%s",items[i].label);
                if (lut_button(line,i==mfw_selected)) { mfw_selected=i; activate=i; }
            }
            nk_style_set_font(ctx,panel_hint_font());
            nk_layout_row_dynamic(ctx, 25, 1);
            nk_label_colored(ctx, child ? (mfw_child_readonly ? "正在读取…" : "正在执行…")
                : *status?status:mfw_preview?"方向键选择    OK 确认    MENU 返回":"方向键选择    OK 确认    MENU 关闭",
                NK_TEXT_LEFT,nk_rgb(165,178,193));
            nk_style_set_font(ctx,font);
        }
        nk_end(ctx);ctx->style.button=saved;
        nk_xlib_render(window,nk_rgb(23,24,26));nx_cpu_flush(display);
        if(activate>=-1&&!queue.close_requested)activate_mfw_item(activate);
        return;
    }
    if (nk_begin(ctx, "NXWA", nk_rect(0, 0, (float)width, (float)height), NK_WINDOW_NO_SCROLLBAR)) {
        nk_layout_row_begin(ctx, NK_STATIC, 24, 3);
        nk_layout_row_push(ctx, (float)(width-260));
        nk_label_colored(ctx, menu ? "NX300M  /  系统设置"
                            : (lut_mode ? "LUT  /  3D 滤镜" : (live ? "FILMLAB  /  滤镜预览" : "FILMLAB  /  配方浏览")),
                         NK_TEXT_LEFT, accent);
        nk_layout_row_push(ctx, 104);
        if (nk_button_label(ctx, mfw_menu_root ? "返回" : menu ? "胶片" : "设置")) {
            if (mfw_menu_root) { lut_hud_request_menu_restore(); mfw_return_requested = dirty = 1; }
            else if (menu) { menu = 0; resize_panel(); }
            else { char p[64]; snprintf(p, sizeof p, "gui_ini.NX300M"); load_menu(p); }
        }
        nk_layout_row_push(ctx, 104);
        if (nk_button_label(ctx, "关闭")) queue.close_requested = 1;
        nk_layout_row_end(ctx);
        if (menu) {
            start = page * 6;
            nk_layout_row_dynamic(ctx, 55, 2);
            for (i = start; i < start + 6; i++) {
                if (i >= item_count) { nk_spacing(ctx, 1); continue; }
                if (!strcmp(base_name(items[i].command), "telnet_toggle.sh"))
                    nx_services_label(&services, line, sizeof line);
                else if (!strcmp(base_name(items[i].command), "cycle_shutter_limit.sh")) {
                    char cur[32] = "关闭";
                    FILE *f = fopen("/var/run/nx300m-shutter-limit-request", "r");
                    if (f) {
                        char tmp[32];
                        if (fscanf(f, "%31s", tmp) == 1 && strcmp(tmp, "off") != 0) {
                            snprintf(cur, sizeof cur, "%s", tmp);
                        }
                        fclose(f);
                    }
                    snprintf(line, sizeof line, "最快快门: %s", cur);
                }
                else snprintf(line, sizeof line, "%s%s", items[i].checkbox ? (checked(items[i].command) ? "[开] " : "[关] ") : "", items[i].label);
                if (nk_button_label(ctx, line)) { activate_item(i); break; }
            }
            nk_layout_row_dynamic(ctx, 32, 3);
            if (nk_button_label(ctx, "上一页")) { page = page > 0 ? page - 1 : (item_count-1)/6; dirty = 1; }
            snprintf(line, sizeof line, "%d / %d", page + 1, (item_count+5)/6);
            nk_label(ctx, line, NK_TEXT_CENTERED);
            if (nk_button_label(ctx, "下一页")) { page = (page+1) % ((item_count+5)/6); dirty = 1; }
        } else if (count > 0) {
            int gi, win = 5, first, idx;
            nk_layout_row_dynamic(ctx, 84, win);
            first = selected - win / 2;
            if (first < 0) first = 0;
            if (first > count - win) first = count - win;
            if (first < 0) first = 0;
            for (gi = 0; gi < win; gi++) {
                idx = first + gi;
                if (idx >= count) { nk_spacing(ctx, 1); continue; }
                nk_bool picked = (idx == selected);
                snprintf(line, sizeof line, "%s%s", idx == selected ? "● " : "", recipes[idx].label);
                /* A repeated tap also selects a fresh application on OK. */
                if (nk_selectable_label(ctx, line, NK_TEXT_CENTERED, &picked))
                    choose(idx);
            }
            snprintf(line, sizeof line, "%d/%d   R%d G%d B%d   H%d S%d 锐%d 对比%d", selected+1, count,
                recipes[selected].value[0], recipes[selected].value[1], recipes[selected].value[2],
                recipes[selected].value[3], recipes[selected].value[4], recipes[selected].value[5], recipes[selected].value[6]);
            if (lut_mode) snprintf(line, sizeof line, "%d/%d%s", selected+1, count,
                !strcmp(recipes[selected].key, "__off") ? "   原厂拍摄" : "");
            nk_layout_row_dynamic(ctx, 16, 1);
            nk_label_colored(ctx, line, NK_TEXT_LEFT, nk_rgb(171, 182, 190));
            if (lut_mode) {
                int locked = child || queue.close_requested || !strcmp(recipes[selected].key, "__off");
                int minus_disabled = locked || lut_strength == 0;
                nk_layout_row_dynamic(ctx, 34, 3);
                if (minus_disabled) nk_widget_disable_begin(ctx);
                if (nk_button_label(ctx, "− 5") && !locked) change_lut_strength(-5);
                if (minus_disabled) nk_widget_disable_end(ctx);
                snprintf(line, sizeof line, "LUT 强度  %d%%", lut_strength);
                nk_label_colored(ctx, line, NK_TEXT_CENTERED, accent);
                int plus_disabled = locked || lut_strength == 100;
                if (plus_disabled) nk_widget_disable_begin(ctx);
                if (nk_button_label(ctx, "+ 5") && !locked) change_lut_strength(5);
                if (plus_disabled) nk_widget_disable_end(ctx);
            }
            nk_layout_row_dynamic(ctx, 26, 3);
            if (nk_button_label(ctx, "‹ 上一个")) choose(selected-1);
            if (nk_button_label(ctx, lut_mode ? "确定" : (live ? "应用并关闭" : "选择并关闭")) && !queue.close_requested) {
                if (lut_mode) {
                    confirm_lut(1);
                } else {
                /* Confirm the selected recipe through the same batch path,
                 * including after a previous preview. No flash save occurs. */
                    nx_queue_select(&queue, selected, now_ms()-NXUI_DEBOUNCE_MS);
                    queue.commit_requested = 1;
                    queue.close_requested = 1;
                }
            }
            if (nk_button_label(ctx, "下一个 ›")) choose(selected+1);
        } else {
            /* Say where to look. The generic message cost an hour of guessing
             * once: three uppercase look names had silently voided the list. */
            nk_layout_row_dynamic(ctx, 60, 1);
            nk_label(ctx, lut_mode ? "滤镜库为空 · 见 /tmp/nxui.log 与 /mnt/mmc/looks"
                                   : "配方表不可用 · 见 /tmp/nxui.log",
                     NK_TEXT_LEFT);
        }
        nk_layout_row_dynamic(ctx, 23, 1);
        nk_label_colored(ctx, live ? status : "配方浏览 · 当前会话不可应用", NK_TEXT_LEFT, nk_rgb(171, 182, 190));
    }
    nk_end(ctx);
    nk_xlib_render(window, nk_rgb(24, 29, 33));
    nx_cpu_flush(display);
}
static void snapshot(const char *path) {
    FILE *f; int x, y;
    if (xlib.surf->present_failed || !(f = fopen(path, "wb"))) return;
    fprintf(f, "P6\n%d %d\n255\n", width, height);
    for (y = 0; y < height; y++) for (x = 0; x < width; x++) {
        uint32_t p = xlib.surf->pixels[(size_t)y*width+x];
        fputc((p>>16)&255, f); fputc((p>>8)&255, f); fputc(p&255, f);
    }
    fclose(f);
}
int main(int argc, char **argv) {
    const char *recipe_path = NULL, *initial_menu = NULL, *shot = NULL;
    int open_connection = 0;
    char default_recipes[NXUI_PATH], default_engine[NXUI_PATH];
    const char *font_name = "SDIC_GP_US:pixelsize=28";
    const char *font_file = NULL;
    const char *font_metadata = NULL;
    XSetWindowAttributes attr; XFont *font; Atom wm_delete; int i, lockfd, render_count = 0;
    long long started, next_frame = 0, max_draw_ms = 0, process_started = now_ms(), zero_delay_wakes = 0;
    long long last_discrete_ms = 0;
    const char *delay_reason = "none";
    static const char *reason_names[] = {"none","child","apply_tick","preview_due","reference_press",
        "service_due","queue_due","lifetime","pending_frame","paint_due","reference_due","hud_preview_due","lut_prefetch_due","hud_idle","close","lut_catalog_due"};
    static long long reason_count[sizeof reason_names / sizeof *reason_names];
    long long first_frame_boot_ms = -1;
    long long recipes_ready, display_ready, window_ready, font_ready, backend_ready;
    long long menu_ready, focus_ready, first_draw_started, first_draw_ready;
    int wakeups = 0, blits = 0, explicit_dry_run = 0;
    const char *trace = getenv("NX_PANEL_TRACE");
    int trace_frames = trace && !strcmp(trace, "1");
    nx_cpu_timing = trace_frames;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--live")) live = 1;
        /* Physical wireless-key mode 1: the panel boots straight into the
         * phone-connection guide instead of the root menu. */
        else if (!strcmp(argv[i], "--connection")) open_connection = 1;
        else if (!strcmp(argv[i], "--settings")) mfw_settings_direct = 1;
        else if (!strcmp(argv[i], "--dry-run")) { live = 0; explicit_dry_run = 1; }
        else if (!strcmp(argv[i], "--lut")) lut_mode = 1;
        else if (!strcmp(argv[i], "--mfw-services")) mfw_services = 1;
        else if (!strcmp(argv[i], "--mfw-quick-preview")) { mfw_services = 1; mfw_quick = 1; }
        else if (!strcmp(argv[i], "--srw")) { mfw_services = 1; srw_direct = 1; }
        else if (i+1 < argc && !strcmp(argv[i], "--root")) root = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--engine")) engine = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--arm-runner")) arm_runner = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--recipes")) recipe_path = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--menu")) initial_menu = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--font")) font_name = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--font-file")) font_file = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--font-metadata")) font_metadata = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--snapshot")) shot = argv[++i];
        else if (i+1 < argc && !strcmp(argv[i], "--lifetime-ms")) lifetime = atol(argv[++i]);
        else { fprintf(stderr, "Usage: nxui [--live|--dry-run] [--settings] [--srw] [--root dir] [--recipes file] [--menu gui_file] [--engine file] [--arm-runner qemu] [--snapshot ppm] [--lifetime-ms n]\n"); return 2; }
    }
    if (!root) root = nx_mod_root();
    /* Older launchers still supply unused fontconfig coverage metadata. */
    if (font_metadata && !font_file) { fprintf(stderr, "font metadata requires a font file\n"); return 2; }
    if (!nx_mod_root_valid(root)) { fprintf(stderr, "Invalid mod root directory\n"); return 2; }
    if (setenv("NX300M_MOD_ROOT", root, 1)) return 2;
    if (mfw_services) {
        if (live || lut_mode || initial_menu || recipe_path || engine || arm_runner) {
            fprintf(stderr, "MFW services mode does not accept recipe/control options\n"); return 2;
        }
        if(mfw_settings_direct && (open_connection || mfw_quick || shot || explicit_dry_run)) {
            fprintf(stderr, "--settings cannot be combined with connection/quick/snapshot/dry-run\n"); return 2;
        }
        if(srw_direct && (mfw_settings_direct || open_connection || mfw_quick)) {
            fprintf(stderr, "--srw cannot be combined with settings/connection/quick\n"); return 2;
        }
        initial_menu = mfw_quick ? "gui_preview_quick.NX300M" : "gui_mfw.NX300M";
        if(open_connection) mfw_open_lut = 0;
        status[0] = 0;
        mfw_readonly = shot != NULL || explicit_dry_run;
    }
    if (!recipe_path) {
        snprintf(default_recipes, sizeof default_recipes, "%s/%s", root, lut_mode ? "looks.txt" : "recipes.txt");
        recipe_path = default_recipes;
    }
    if (!engine) {
        snprintf(default_engine, sizeof default_engine, "%s/%s", root, lut_mode ? "lut_engine.arm" : "recipe_engine.arm");
        engine = default_engine;
    }
    if (getenv("NXUI_NET_DIR")) net_dir = getenv("NXUI_NET_DIR"); /* isolated service-state tests */
    if (lut_mode) snprintf(status, sizeof status, "选择 LUT · 在原厂重载时加载");
    /* A screenshot is always read-only, regardless of option order. */
    if (shot) live = 0;
    /* The cycle flash opens a short-lived panel while the user may already be
     * long-pressing for the real one; a lock tag keeps the two independent. */
    char launch_path[96],ui_path[96];
    const char *lock_tag=getenv("NXUI_LOCK_TAG");lock_tag=lock_tag?lock_tag:"";
    snprintf(launch_path,sizeof launch_path,"/tmp/nx300m-panel-launch%s.lock",lock_tag);
    snprintf(ui_path,sizeof ui_path,"/tmp/nxwa-nxui%s.lock",lock_tag);
    if (mfw_services) {
        /* Acquire both existing locks in-process. Neither backend exec nor a
         * cancelled status reader should retain a copy of the launcher lock. */
        int launcher_lock = open(launch_path, O_CREAT|O_WRONLY, 0600);
        if (launcher_lock < 0 || flock(launcher_lock, LOCK_EX|LOCK_NB) != 0) {
            fprintf(stderr,"NXUI launcher lock unavailable path=%s errno=%d\n",launch_path,errno);
            return 3;
        }
        fcntl(launcher_lock, F_SETFD, FD_CLOEXEC);
    }
    lockfd = open(ui_path, O_CREAT|O_RDWR, 0600);
    if (lockfd < 0 || flock(lockfd, LOCK_EX|LOCK_NB) != 0) {
        fprintf(stderr,"NXUI ui lock unavailable path=%s errno=%d\n",ui_path,errno);
        return 3;
    }
    fcntl(lockfd, F_SETFD, FD_CLOEXEC);
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    signal(SIGALRM, on_display_timeout);
    alarm(5);
    { struct sigaction action; memset(&action, 0, sizeof action); action.sa_handler = on_child;
      sigemptyset(&action.sa_mask); action.sa_flags = SA_NOCLDSTOP; sigaction(SIGCHLD, &action, NULL); }
    /* The resident service stays in the background; this short-lived
     * interactive window needs normal CPU priority to produce its first frame.
     * Backend children lower their own priority before doing work. */
    if (setpriority(PRIO_PROCESS, 0, 0) != 0)
        fprintf(stderr, "setpriority failed errno=%d\n", errno);
    nx_queue_init(&queue);
    count = mfw_services || lut_mode ? 0 : nx_load_recipes(recipe_path, recipes, NXUI_MAX_RECIPES);
    if (count < 0) count = 0;
    if (lut_mode) {
        lut_catalog_note_current();
        snprintf(lut_catalog_path,sizeof lut_catalog_path,"%s",recipe_path);
        if (!load_lut_choices(recipe_path)) { count = 0; lut_catalog_path[0]=0; }
    }
    recipes_ready = now_ms();
    display = XOpenDisplay(NULL);
    if (!display) { fprintf(stderr, "XOpenDisplay failed\n"); return 4; }
    display_ready = now_ms();
    screen = DefaultScreen(display); width = mfw_quick ? 560 : 800;
    fprintf(stderr, "PANEL_DISPLAY vendor=%s release=%d raw=%dx%d depth=%d\n", ServerVendor(display), VendorRelease(display),
        DisplayWidth(display, screen), DisplayHeight(display, screen), DefaultDepth(display, screen));
    /* Allocate the actual entry layout once, rather than create a small
     * pixmap and immediately discard it when load_menu resizes the panel. */
    if(lut_mode){
        int layout=nx_ui_pref_read_layout();
        lut_hud=layout==1;lut_hud_drawer=0;
        lut_full_minimal=layout==2;
        lut_reference_sample=nx_ui_pref_read_switch("lut-reference-sample",1);
        lut_keep_awake=nx_ui_pref_read_switch("lut-keep-awake",1);
        lut_full_catalog=lut_full_param_focus=0;
        lut_full_group_scroll=lut_full_list_scroll=0;lut_full_group_cursor=-1;
    }
    lut_carousel=lut_hud?nx_ui_pref_read_hud_theme():NX_HUD_THEME_CLASSIC;
    lut_panel_preview=lut_hud&&live&&nx_ui_pref_read_switch("lut-panel-preview",0);
    lut_panel_preview_requested=lut_panel_preview&&selected>0;
    height = mfw_services ? 264 : (initial_menu ? 336 :
        (lut_mode ? (lut_hud ? lut_hud_strip_height() : 480) : 216));
    if (height > DisplayWidth(display, screen)) height = DisplayWidth(display, screen);
    if (DisplayHeight(display, screen) < width || DisplayWidth(display, screen) < height) {
        fprintf(stderr, "NX300M raw display must be at least %dx%d\n", height, width); XCloseDisplay(display); return 4;
    }
    panel_parent_height = DisplayHeight(display, screen);
    panel_parent = panel_stock_parent();
    if (panel_parent != None) panel_focus_revert = RevertToParent;
    else if (shot || (!mfw_services && !lut_mode && !live)) panel_parent = RootWindow(display, screen);
    else {
        fprintf(stderr, "PANEL_PARENT no-native-parent: active panel requires a focused, viewable stock camera window\n");
        XCloseDisplay(display); alarm(0); return 4;
    }
    /* As a child of the stock window, even SIGKILL/timeout/disconnection
     * destroys our window with RevertToParent and returns focus server-side.
     * Do not change the parent's properties, event masks or program code. */
    fprintf(stderr, "PANEL_PARENT mode=%s window=0x%lx focus_revert=%d\n",
        panel_focus_revert == RevertToParent ? "stock-child" : "dry-run-root", panel_parent, panel_focus_revert);
    memset(&attr, 0, sizeof attr);
    attr.override_redirect = True;
    /* A translucent HUD must start from a fully transparent background so the
     * hardware OSD composites liveview through the uncovered area. Everything
     * else keeps the stock black pixel. */
    attr.background_pixel = lut_live_panel() ? 0UL : BlackPixel(display, screen);
    /* Only held-touch motion is needed for LUT parameter rows. Hover stays idle. */
    attr.event_mask = ExposureMask|KeyPressMask|KeyReleaseMask|ButtonPressMask|ButtonReleaseMask|StructureNotifyMask|
        VisibilityChangeMask|FocusChangeMask|Button1MotionMask;
    window = XCreateWindow(display, panel_parent, mfw_quick ? (DisplayWidth(display,screen)-height)/2 : 0, (panel_parent_height-width)/2,
        (unsigned)height, (unsigned)width, 0, DefaultDepth(display, screen), InputOutput,
        DefaultVisual(display, screen), CWOverrideRedirect|CWBackPixel|CWEventMask, &attr);
    XStoreName(display, window, "Metol-NX300M");
    wm_delete = XInternAtom(display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(display, window, &wm_delete, 1);
    window_ready = now_ms();
    font = font_file ? nx_cpu_font(font_file) : nk_xfont_create(display, font_name);
    if (!font || !font->ft) { fprintf(stderr, "font unavailable\n"); return 5; }
    panel_font_source=font_file?font_file:"/usr/share/fonts/SDIC_GP_US_20120720.ttf";
    hint_font=nx_cpu_font_sized(panel_font_source,22);
    if(lut_carousel)lut_hud_enter();
    font_ready = now_ms();
    fprintf(stderr, "PANEL_FONT mode=%s source=%s\n",
        font_file ? "file" : "match", font_file ? font_file : font_name);
    ctx = nk_xlib_init(font, display, screen, window, DefaultVisual(display, screen),
        DefaultColormap(display, screen), (unsigned)width, (unsigned)height, lut_live_panel());
    if (!ctx) { fprintf(stderr, "Nuklear initialization failed\n"); return 5; }
    backend_ready = now_ms();
    /* XCopyArea otherwise emits NoExpose after every blit. Treating that as a
     * reason to redraw creates a self-sustaining busy loop on the camera. */
    XSetGraphicsExposures(display, xlib.surf->gc, False);
    ctx->style.window.padding = nk_vec2(12, 8); ctx->style.window.spacing = nk_vec2(8, 5);
    ctx->style.button.normal = nk_style_item_color(nk_rgb(39, 41, 44));
    ctx->style.button.hover = ctx->style.button.normal;
    ctx->style.button.active = nk_style_item_color(nk_rgb(29, 102, 164));
    ctx->style.button.text_normal = nk_rgb(235, 237, 240);
    ctx->style.button.rounding = 2;
    /* The floating HUD is the only surface allowed to emit premultiplied
     * ARGB32 with real alpha; the classic panel, menus and settings pages stay
     * byte-identical to before. lut_hud is known here: it is read from the
     * saved preference earlier in this function. */
    nx_apply_hud_surface_style();
    if (initial_menu && !load_menu(initial_menu)) return 6;
    if (mfw_services) {
        panel_refresh_source();
        if(open_connection){feature_page(7);start_mfw_action("hotspot-status");}
        else if(mfw_settings_direct){feature_page(5);}
        else if(srw_direct){feature_page(12);}
        else {
            feature_snapshot();
            for (i = 0; i < item_count; i++)
                if (items[i].checkbox || !mfw_action_allowed(items[i].command)) return 6;
        }
    }
    menu_ready = now_ms();
    nx_panel_input_init(&panel_input, display, window);
    if (panel_focus_revert == RevertToParent) nx_panel_input_set_stock_parent(&panel_input, panel_parent);
    focus_ready = now_ms();
    /* Prepare glyphs and the retained image while the stock view is still
     * visible. Mapping an empty black window before this work obscures it. */
    first_draw_started = now_ms();
    panel_stage("first-draw-begin");
    if(lut_mode){
        lut_refresh_preview();
        if(!lut_carousel)lut_update_reference();
        else if(shot)lut_hud_visibility.duration=0;
    }
    /* 窗口尚未映射时只完成光栅化与旋转，等 panel_show() XMapRaised 后再做唯一一次全屏 XPutImage。 */
    xlib.surf->skip_put = 1;
    draw();
    xlib.surf->skip_put = 0;
    if (xlib.surf->present_failed) {
        fprintf(stderr, "Panel image unavailable; stock focus was not changed\n");
        nk_xlib_shutdown(); nk_xfont_del(display, font);nk_xfont_del(display,hint_font);
        XDestroyWindow(display, window); XCloseDisplay(display); return 5;
    }
    /* The CPU path prepares the rotated pixels locally while hidden.
     * Any queued X drawing is ordered before the map and visible-draw fence. */
    panel_stage("hidden-draw-ready");
    first_draw_ready = now_ms();
    max_draw_ms = first_draw_ready-first_draw_started;
    if(lut_mode&&live&&lut_carousel)lut_hud_draw_cost(max_draw_ms);
    if(live&&!panel_liveview_ready_before_show()){
        panel_stage("entry-liveview-not-ready");
        nx_panel_input_hide(&panel_input);
        nk_xlib_shutdown();nk_xfont_del(display,font);nk_xfont_del(display,hint_font);
        XDestroyWindow(display,window);XCloseDisplay(display);alarm(0);return 6;
    }
    if (!panel_show()) {
        panel_stage("entry-not-visible");
        nx_panel_input_hide(&panel_input);
        nk_xlib_shutdown(); nk_xfont_del(display, font);nk_xfont_del(display,hint_font);
        XDestroyWindow(display, window); XCloseDisplay(display); alarm(0); return 5;
    }
    dirty = 0; render_count = 1;
    if(lut_mode&&!shot&&!explicit_dry_run)service_power_touch();
    started = now_ms();
    if(lut_carousel)lut_hud_idle_due=started+1500;
    {
        struct timespec boot;
        if (clock_gettime(CLOCK_BOOTTIME, &boot) == 0)
            first_frame_boot_ms = (long long)boot.tv_sec*1000 + boot.tv_nsec/1000000;
    }
    fprintf(stderr, "READY backend=nuklear-cpu-ximage visibility_guard=1 live=%d recipes=%d panel=%dx%d nice=%d\n",
        live, count, width, height, getpriority(PRIO_PROCESS, 0));
    fprintf(stderr, "INIT recipes_ms=%lld display_ms=%lld font_ms=%lld backend_ms=%lld map_ms=%lld first_draw_ms=%lld\n",
        recipes_ready-process_started, display_ready-recipes_ready, font_ready-display_ready,
        backend_ready-font_ready, started-backend_ready, first_draw_ready-first_draw_started);
    fprintf(stderr, "PANEL_INIT pid=%ld recipes_ms=%lld xopen_ms=%lld window_ms=%lld font_ms=%lld backend_ms=%lld menu_ms=%lld focus_snapshot_ms=%lld draw_submit_ms=%lld map_focus_fence_ms=%lld\n",
        (long)getpid(), recipes_ready-process_started, display_ready-recipes_ready,
        window_ready-display_ready, font_ready-window_ready, backend_ready-font_ready,
        menu_ready-backend_ready, focus_ready-menu_ready, first_draw_ready-first_draw_started,
        started-first_draw_ready);
    {
        const char *launch = getenv("NXUI_LAUNCH_UPTIME"), *trigger = getenv("NX_PANEL_TRIGGER_MS");
        const char *forked = getenv("NX_PANEL_FORK_MS"), *script = getenv("NX_PANEL_SCRIPT_UPTIME");
        fprintf(stderr, "FIRST_FRAME process_ms=%lld launch_ms=%lld trigger_elapsed_ms=%lld fork_elapsed_ms=%lld script_elapsed_ms=%lld pid=%ld prep_elapsed_ms=%lld\n",
            started-process_started, launch ? uptime_elapsed_ms(launch, first_frame_boot_ms) : started-process_started,
            trigger ? started-strtoll(trigger, NULL, 10) : -1,
            forked ? started-strtoll(forked, NULL, 10) : -1,
            uptime_elapsed_ms(script, first_frame_boot_ms), (long)getpid(),
            uptime_elapsed_ms(getenv("NX_PANEL_PREP_UPTIME"), first_frame_boot_ms));
    }
    log_resources("first-frame");
    if (live || mfw_services) nx_panel_input_open_evdev(&panel_input);
    if (mfw_services && panel_input.ev_fd < 0) {
        panel_input.ev_fd = open("/dev/event0", O_RDONLY | O_NONBLOCK);
        if (panel_input.ev_fd >= 0) fcntl(panel_input.ev_fd, F_SETFD, FD_CLOEXEC);
    }
    /* Opening a panel does not need a service process or network scan.
     * Status is fetched only by the explicit refresh action. */
    /* NX500 capdtm command numbers do not apply to DRIMeIV. */
    while (!quit) {
        alarm(5);
        XEvent event; fd_set fds; struct timeval wait; int index, pending, events = 0, refresh = 0, painted = 0;
        long long tick = now_ms(), delay = 60000, input_dequeued = -1;
        /* Observe only a finite boot transition. Idle, restored panels retain
         * their event-driven sleep; an external completion redraws once. */
        if(lut_mode&&live&&tick>=lut_preview_due&&tick<lut_preview_until){
            if(lut_refresh_preview()) dirty=1;
        }
        lut_catalog_tick(tick);
        if (interrupted || (lifetime > 0 && now_ms()-started >= lifetime)) queue.close_requested = 1;
        /* 半按快门 S1：/dev/input/event0 code 125 (KEY_LEFTMETA) press ⇒ 关闭 */
        nx_panel_input_read_evdev(&panel_input, request_s1_close);
        /* EV_S1.sh 通道（备用）：每 100ms 检查并消费标记。This is the same
         * emergency yield as the evdev edge, so it must run the same discard:
         * a HUD session that re-pointed the RAM selection has to undo it here
         * too, which request_s1_close() does. */
        if (tick - close_flag_check >= 100) {
            close_flag_check = tick;
            if (access("/tmp/nxui-close", F_OK) == 0) {
                unlink("/tmp/nxui-close");
                request_s1_close();
            }
        }
        /* Leave unconsumed input in Xlib until its frame. Resetting Nuklear's
         * input while deferring draw would discard fast taps. Bound each batch
         * without extending a pending paint on each new input batch.
         * continuous/discrete live at loop scope: the paint gate and the
         * select deadline below need the latest burst classification. */
        int continuous = 0, discrete = 0;
        long long event_started = 0, event_ms = 0;
        if (tick >= next_frame) {
          if (trace_frames) event_started = now_ms();
          nk_input_begin(ctx);
          while (events < 64 && XPending(display)) {
            XNextEvent(display, &event);
            events++;
            /* Continuous drag/wheel bursts paint on the NX_UI_TARGET_MS
             * schedule (40 ms), not on every event; input is still drained
             * every frame and the final state always paints on the first frame
             * after the burst ends. Single keys stay immediate. Note that the
             * cadence is only reachable when a paint is cheaper than the
             * target: a frame that repaints the full reference image costs
             * ~32 ms of rasterization plus upload and therefore paces itself. */
            if (event.type == MotionNotify) continuous++;
            else if (event.type == KeyPress) {
                KeySym burst = XLookupKeysym(&event.xkey, 0);
                if (burst == XF86XK_ScrollUp || burst == XF86XK_ScrollDown) continuous++;
                else discrete++;
            } else if (event.type == ButtonPress || event.type == ButtonRelease) discrete++;
            if (event.type == VisibilityNotify) {panel_visibility_event(&event); continue;}
            if (event.type == FocusIn || event.type == FocusOut) {
                fprintf(stderr, "PANEL_FOCUS_EVENT type=%d mode=%d detail=%d\n", event.type, event.xfocus.mode, event.xfocus.detail);
                if (event.type == FocusOut && !panel_input.unmapped && !queue.close_requested && event.xfocus.detail != NotifyInferior) {
                    Window current; int revert;
                    XGetInputFocus(display, &current, &revert);
                    if (current != window || event.xfocus.mode == NotifyGrab) {
                        panel_stage("yield-focus-lost"); request_s1_close();
                    }
                }
                continue;
            }
            if (event.type == NoExpose) continue;
            if (event.type == MappingNotify) {XRefreshKeyboardMapping(&event.xmapping);continue;}
            if (trace_frames && input_dequeued < 0 &&
                (event.type == KeyPress || event.type == KeyRelease || event.type == ButtonPress || event.type == ButtonRelease))
                input_dequeued = now_ms();
            if (event.type == Expose) { refresh = 1; continue; }
            if (event.type == ConfigureNotify) {
                /* The event already contains the size. Avoid the upstream
                 * synchronous XGetWindowAttributes on every expose/resize. */
                if (width != event.xconfigure.height || height != event.xconfigure.width) {
                    width = event.xconfigure.height; height = event.xconfigure.width;
                    nk_xsurf_resize(xlib.surf, (unsigned)width, (unsigned)height);
                    dirty = 1;
                }
                continue;
            }
            /* The carousel HUD owns its key map (lut_key), so a key outside
             * that map cannot change a single pixel: it must not schedule a
             * rebuild. lut_key() raises dirty only for keys it consumes. Every
             * other mode keeps the unconditional press repaint. */
            if ((event.type == KeyPress && !mfw_services &&
                 !(lut_mode && lut_hud && lut_carousel)) ||
                ((event.type == ButtonPress || event.type == ButtonRelease) &&
                 (!mfw_services || event.xbutton.button == 1))) dirty = 1;
            if (event.type == ClientMessage && (Atom)event.xclient.data.l[0] == wm_delete) close_choice();
            if (nx_panel_input_handle_s1(&panel_input, &event, request_s1_close)) continue;
            if (queue.close_requested || panel_visibility != VisibilityUnobscured) continue;
            if(lut_mode&&lut_carousel){
                if(lut_hud_leaving)continue;
                if(event.type==KeyPress||event.type==ButtonPress){
                    int wake_tap=lut_hud_immersive&&event.type==ButtonPress&&event.xbutton.button==1;
                    lut_hud_activity();
                    if(wake_tap){if(live)service_power_touch();continue;}
                }
                if(event.type==ButtonRelease)lut_hud_activity();
            }
            /* SRW playback runs the same HUD component, so it wakes from
             * immersive exactly like liveview (a wake tap is consumed). */
            if(mfw_preview==12&&srwui_phase==SRWUI_DEVELOP&&!srwui_decode_stage&&lut_carousel){
                if(event.type==KeyPress||event.type==ButtonPress){
                    int wake_tap=lut_hud_immersive&&event.type==ButtonPress&&event.xbutton.button==1;
                    lut_hud_activity();
                    if(wake_tap){
                        srwui_gesture=-1;
                        srwui_hold_due=0;
                        dirty=1;
                        if(!mfw_readonly&&!panel_input.unmapped&&!queue.close_requested)service_power_touch();
                        continue;
                    }
                }
                if(event.type==ButtonRelease)lut_hud_activity();
            }
            if (event.type == MotionNotify) {
                if(mfw_preview==12 && srwui_gesture==1 &&
                   (abs(event.xmotion.y-srwui_touch_x)>14 ||
                    abs(height-1-event.xmotion.x-srwui_touch_y)>14)) {
                    srwui_gesture=2;
                    srwui_hold_due=0;
                }
                if(lut_mode&&lut_reference_press){
                    int dx=event.xmotion.y-touch_x;
                    if(dx>=30||dx<=-30){lut_reference_press=lut_reference_original=0;lut_reference_dirty=dirty=1;}
                }
                if(((lut_mode&&lut_edit)||(srw_hud_active&&lut_hud_drawer&&!lut_hud_peek))&&
                   nk_input_is_mouse_down(&ctx->input,NK_BUTTON_LEFT)) {
                    nk_input_motion(ctx,event.xmotion.y,height-1-event.xmotion.x);dirty=1;
                }
                continue;
            }
            if (trace_frames && (event.type == KeyPress || event.type == KeyRelease))
                fprintf(stderr, "PANEL_KEY type=%d code=%u symbol=0x%lx\n", event.type, event.xkey.keycode, XLookupKeysym(&event.xkey, 0));
            if(lut_mode&&(event.type==KeyPress||event.type==KeyRelease)&&XLookupKeysym(&event.xkey,0)==XF86XK_HomePage){
                /* X11 autorepeat emits a release/press pair with one timestamp.
                 * One physical Fn press must cause only one view transition. */
                if(event.type==KeyRelease){
                    XEvent next;
                    if(XPending(display)){XPeekEvent(display,&next);
                        if(next.type==KeyPress&&next.xkey.keycode==event.xkey.keycode&&next.xkey.time==event.xkey.time)continue;
                    }
                    lut_fn_down=0;
                }else if(!lut_fn_down){lut_fn_down=1;lut_key(XF86XK_HomePage);}
                continue;
            }
            /* The SRW page owns navigation keys outright (the shared HUD
             * key map with playback terminals); the mfw list routing below
             * would step a list that does not exist there. */
            if(mfw_preview==12&&event.type==KeyRelease){
                KeySym srw_rsym=XLookupKeysym(&event.xkey,0);
                if(srw_rsym==XK_Return||srw_rsym==XK_KP_Enter||
                   srw_rsym==XK_Escape||srw_rsym==XK_Menu||
                   srw_rsym==XF86XK_HomePage){
                    srw_rel_code=event.xkey.keycode;
                    srw_rel_time=event.xkey.time;
                    srw_rel_valid=1;
                }
            }
            if(mfw_preview==12&&event.type==KeyPress){
                KeySym srw_sym=XLookupKeysym(&event.xkey,0);
                /* Held OK/MENU/Fn autorepeat arrives as release+press with
                 * one timestamp, in that order: drop a press matching the
                 * release just processed (the lut Fn guard's mirror), so
                 * one hold cannot skip the bake confirmation or toggle
                 * the drawer repeatedly. */
                if(srw_rel_valid&&srw_rel_code==event.xkey.keycode&&
                   srw_rel_time==event.xkey.time){
                    srw_rel_valid=0;
                    continue;
                }
                if(!mfw_readonly&&!panel_input.unmapped&&!queue.close_requested)service_power_touch();
                if((srwui_phase==SRWUI_CONFIRM||srwui_phase==SRWUI_DISCARD)&&
                   (srw_sym==XK_Return||srw_sym==XK_KP_Enter)&&
                   !srwui_dialog_ready(event.xkey.serial))continue;
                if(srw_key(srw_sym))continue;
            }
            int camera_navigation_key = (mfw_services||(lut_mode&&lut_hud)) &&
                (event.type == KeyPress || event.type == KeyRelease);
            if (event.type == KeyPress) {
                KeySym key = XLookupKeysym(&event.xkey, 0);
                if(((lut_mode&&live)||(mfw_services&&!mfw_readonly))&&!panel_input.unmapped&&!queue.close_requested)
                    service_power_touch();
                /* Samsung's main wheel uses multimedia keysyms; its events
                 * only affect this focused panel, never the stock camera UI. */
                if(lut_mode&&(lut_leave_dialog||lut_list_open||lut_toolbar_focus>=0||
                              (lut_hud&&(lut_hud_drawer||lut_hud_group_menu)))){lut_key(key);}
                else if (key == XK_Escape || key == XK_Menu) {
                    if(feature_lens_modal_active() && mfw_services) feature_lens_modal_cancel();
                    else if(feature_popup_open && mfw_services) feature_popup_close();
                    else if (mfw_services && mfw_preview && !child) activate_mfw_item(-1);
                    else if(lut_mode)lut_request_leave(mfw_menu_root?2:1);
                    else close_choice();
                }
                else if (mfw_services) {
                    int left=key==XK_Left||key==XK_KP_Left, right=key==XK_Right||key==XK_KP_Right;
                    int up=key==XK_Up||key==XK_KP_Up, down=key==XK_Down||key==XK_KP_Down;
                    int ok=key==XK_Return||key==XK_KP_Enter;
                    if(feature_lens_modal_key(left,right,up,down,ok)){left=right=up=down=ok=0;}
                    int stride=mfw_quick||mfw_preview>=3||mfw_home()?1:2;
                    if(left&&feature_popup_open)feature_popup_close();
                    else if(key==XF86XK_ScrollUp||key==XF86XK_ScrollDown)
                        mfw_step(key==XF86XK_ScrollUp?1:-1,1);
                    else if(right||left)mfw_step(right?1:-1,0);
                    else if(up||down)mfw_step(up?-stride:stride,0);
                    else if(ok&&feature_popup_open)feature_popup_confirm();
                    else if(ok)activate_mfw_item(mfw_selected);
                }
                else if(lut_mode)lut_key(key);
                else if (!menu && (key == XK_Right || key == XK_Down || key == XK_KP_Right || key == XK_KP_Down)) choose(selected+1);
                else if (!menu && (key == XK_Left || key == XK_Up || key == XK_KP_Left || key == XK_KP_Up)) choose(selected-1);
                else if (!menu && (key == XK_Return || key == XK_KP_Enter) && (lut_mode || !child) && count > 0) {
                    if (lut_mode) confirm_lut(1);
                    else {
                        nx_queue_select(&queue, selected, now_ms()-NXUI_DEBOUNCE_MS);
                        queue.commit_requested = 1; queue.close_requested = 1;
                    }
                }
            }
            /* Camera navigation is handled above. Feeding that same Enter
             * to Nuklear after a page switch can activate a different row
             * under the pointer in the newly opened page. */
            if (camera_navigation_key) continue;
            if(event.type==ButtonPress&&((lut_mode&&live)||(mfw_services&&!mfw_readonly))&&
               !panel_input.unmapped&&!queue.close_requested)service_power_touch();
            if (event.type == ButtonPress && (event.xbutton.button == 4 || event.xbutton.button == 5)) {
                if(lut_mode){lut_key(event.xbutton.button==4?XF86XK_ScrollUp:XF86XK_ScrollDown);continue;}
                else if(mfw_services){
                    mfw_step(event.xbutton.button==4?1:-1,1);
                    continue;
                }
                else if(!menu)choose(selected + (event.xbutton.button == 4 ? -1 : 1));
            }
            /* Touchscreens can send a tap without a preceding MotionNotify. */
            if (event.type == ButtonPress || event.type == ButtonRelease) {
                int raw_x = event.xbutton.x;
                event.xbutton.x = event.xbutton.y;
                event.xbutton.y = height - 1 - raw_x;
                if(mfw_preview==12 && event.xbutton.button==1)
                    srwui_touch(&event.xbutton,event.type==ButtonPress);
                nk_input_motion(ctx, event.xbutton.x, event.xbutton.y);
            }
            /* 左右滑动手势：超阈值切换选中；release 移出控件避免被当成点击 */
            if (event.type == ButtonPress && !menu && !lut_hud && !lut_full_minimal && lut_mode && lut_reference_sample && selected &&!lut_list_open&&!lut_leave_dialog&&
                event.xbutton.x >= 350 && event.xbutton.y >= 102 && event.xbutton.y < 454) {
                int field= (lut_field>=8?8:0)+(event.xbutton.y-102)/44;
                if(field<8+TEX_FIELDS&&lut_field_supported(field)){lut_field=field;lut_edit=1;lut_category_focus=0;dirty=1;}
            }
            if(event.type==ButtonPress&&!lut_hud&&!lut_full_minimal&&lut_reference_sample&&lut_mode&&!lut_leave_dialog&&!child&&event.xbutton.button==1&&
               event.xbutton.x>=12&&event.xbutton.x<320&&event.xbutton.y>=108&&event.xbutton.y<288){
                lut_reference_press=1;lut_reference_pressed_at=now_ms();lut_edit=0;
                touch_x=event.xbutton.x;touch_active=1;
            }
            if(event.type==ButtonRelease&&lut_reference_press&&event.xbutton.button==1){
                int dx=event.xbutton.x-touch_x;
                if(dx>-30&&dx<30&&now_ms()-lut_reference_pressed_at<300)lut_reference_next();
                lut_reference_press=lut_reference_original=0;lut_reference_unmixed_dirty=1;lut_reference_dirty=dirty=1;
            }
            if (event.type == ButtonPress && !menu && !lut_full_minimal && (!lut_edit||lut_carousel) &&
                (!lut_mode || (lut_hud ? (!lut_leave_dialog && !lut_hud_drawer &&
                    (!lut_carousel||(!lut_hud_group_menu&&event.xbutton.button==1&&
                        (lut_carousel==NX_HUD_THEME_SLIM?
                         event.xbutton.y>=HUD_SLIM_CARD_TOP&&event.xbutton.y<HUD_SLIM_CARD_BOTTOM:
                         event.xbutton.y>=HUD_CARD_TOP&&event.xbutton.y<HUD_CARD_BOTTOM)))) :
                    (!lut_list_open&&!lut_leave_dialog&&event.xbutton.x<338&&event.xbutton.y>=100&&event.xbutton.y<288)))) {
                touch_x = event.xbutton.x; touch_active = 1;
            }
            if (event.type == ButtonRelease && touch_active) {
                int dx = event.xbutton.x - touch_x;
                int step = (dx >= 0 ? dx : -dx) / 45;   /* 每 45px 切一项：滑得远切得快 */
                touch_active = 0;
                if (step < 1 && (dx >= 30 || dx <= -30)) step = 1;   /* 轻扫阈值 30px */
                if (!menu && step > 0) {
                    if(lut_mode){
                        /* The HUD strip carries the stock card, so its own
                         * step walks lut_hud_cards; lut_step only knows the
                         * category list, which starts at index 1. */
                        if(lut_carousel)lut_hud_step(dx<0?step:-step);
                        else for(int swipe=0;swipe<step;swipe++){
                            if(lut_hud)lut_hud_step(dx<0?1:-1);
                            else lut_step(dx<0?1:-1);
                        }
                    }
                    else choose(selected + (dx < 0 ? step : -step));
                    nk_input_motion(ctx, -10000, -10000);
                    dirty = 1;
                }
            }
            nk_xlib_handle_event(display, screen, window, &event);
            /* Keep press/release transitions in separate frames, even when a
             * complete short tap was queued while the camera was busy. */
            if (event.type == ButtonPress || event.type == ButtonRelease) break;
          }
          nk_input_end(ctx);
          if (trace_frames) event_ms = now_ms() - event_started;
          /* The previous paint owns the burst deadline. Starting another hold
           * when input first arrives adds a whole slot before its first paint.
           * Discrete input bypasses the remaining hold. */
          if (discrete) {
              lut_paint_hold = 0;
              /* 连续快速按方向键切换时暂缓 75ms 重建参考缩略图，让列表高亮与参数先行响应。 */
              if (lut_mode && lut_reference_dirty && last_discrete_ms > 0 && tick - last_discrete_ms < 180) {
                  lut_reference_due = tick + 75;
                  lut_reference_final = 0;
              } else {
                  lut_reference_final = 0;
                  lut_reference_due = 0;
              }
              last_discrete_ms = tick;
          }
          /* The burst ended with a coalesced reference still pending: it must
           * be rebuilt now and drawn, not left at the previous image. */
          if (!continuous && !discrete && lut_reference_final) {
              lut_reference_final = 0;lut_reference_due = 0;
              if(lut_reference_dirty)dirty = 1;
          }
        }
        if(lut_mode&&lut_reference_press&&!lut_reference_original&&now_ms()-lut_reference_pressed_at>=300){lut_reference_original=1;lut_reference_dirty=dirty=1;}
        if (mfw_open_lut && !queue.close_requested) open_mfw_lut();
        panel_check_visibility();
        poll_child();
        lens_cs_tick();
        feature_back_focus_tick(now_ms());
        srw_tick();
        if((queue.close_requested||mfw_return_requested)&&!child&&!queue.commit_requested){
            lut_panel_preview_requested=0;
            lut_panel_preview_shutdown();
        }
        if(queue.commit_requested&&lut_panel_preview_worker&&!lut_panel_preview_ready)
            lut_panel_preview_shutdown();
        lut_panel_preview_tick(now_ms());
        int hud_was_moving=lut_hud_moving();
        lut_hud_motion_tick(now_ms());
        if (mfw_return_requested && !child && !lut_hud_restore_pending && !lut_hud_leaving && !lut_panel_preview_worker) {
            mfw_return_requested = 0; return_mfw_menu();
        }
        int hud_closing=lut_mode&&lut_hud&&lut_hud_leaving&&!panel_input.unmapped;
        lut_hud_preview_tick();
        lut_prefetch_tick(tick);
        refresh_services(0);
        service_power_update(tick);
        /* Animate only an active control transaction, never the idle panel.
         * Completion comes from the backend, not a cosmetic timer. */
        int animate_apply=lut_mode&&!panel_input.unmapped&&
            (queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7));
        if (animate_apply && tick >= lut_apply_tick) {
            lut_apply_tick = tick + 250; dirty = 1;
        }
        /* Unmap as soon as a close is requested: while the backend finishes
         * its control transaction the panel must not keep covering the frame
         * or hold the keyboard focus away from the camera UI. */
        if (queue.close_requested && !hud_closing) {
            nx_panel_input_hide(&panel_input);
            nx_panel_input_drain_s1(&panel_input, request_s1_close);
        }
        /* Closing waits for an in-flight write; it discards unapplied browsing
         * requests. A HUD session that re-pointed the RAM selection must undo
         * that first, otherwise a half-pressed shutter hands the camera back
         * still showing a look the user never saved. The restore child closes
         * the display and runs in its own process group, so the panel does not
         * have to wait for it: fork it, then exit on the same frame. */
        if (queue.close_requested && !queue.commit_requested && !hud_closing) {
            if(lut_mode&&lut_live_panel()&&lut_hud_preview_used&&(!lut_panel_preview||lut_hud_restore_off)) {
                if(child&&busy_kind==6) {
                    /* A hot update owns the mailbox; undo it as soon as that
                     * bounded child finishes instead of racing its rename. */
                    if(!lut_hud_restore_pending){
                        lut_hud_restore_pending=1;
                        nx_ui_log("LUT_HUD shutter_restore deferred busy=6");
                    }
                } else if(!child) {
                    if(lut_hud_start_restore(0)) {
                        lut_hud_restore_pending=1;
                        fprintf(stderr,"LUT_HUD shutter_restore started\n");
                    } else
                        fprintf(stderr,"LUT_HUD shutter_restore skipped engine=unavailable\n");
                }
            }
            /* A shutter undo needs two bounded waits: the hot child must be
             * reaped before the undo can publish, and the undo child itself
             * must finish before the process exits. lut_hud_restore_pending
             * tracks both; lut_hud_preview_used is already cleared once the
             * undo is spawned. */
            /* SRW page workers (decode/export forks) must be reaped before
             * exit: the panel is already hidden above, srw_tick cancels
             * them on close_requested and finishes their cleanup (temp
             * removal) while srw_needs_tick() keeps this loop alive. */
            if(!lut_hud_restore_pending&&(!child||busy_kind!=7)&&!lut_panel_preview_worker&&!srw_needs_tick()) break;
        }
        if (!child && (!lut_panel_preview_worker||lut_panel_preview_ready) &&
            (!queue.close_requested || queue.commit_requested) && (index = nx_queue_take(&queue, now_ms())) >= 0) {
            if (!start_child(1, index, NULL)) {
                nx_queue_done(&queue, 0);
                if(lut_mode)lut_submit_failed=1;
                if (lut_mode && !panel_yielded && panel_input.unmapped && !panel_show()) request_s1_close();
                message("后端启动失败");
            }
        }
        int camera_ref=lut_mode&&live&&!lut_live_panel()&&lut_reference_sample&&!lut_reference_fixed&&
            lut_preview_shown==NX_PREVIEW_ON&&!child&&!queue.commit_requested&&
            !queue.close_requested&&!panel_input.unmapped;
        int camera_change=lut_live_poll(tick,camera_ref);
        if(camera_change&&(!lut_reference_fixed||(camera_change&1))){
            lut_reference_unmixed_dirty=lut_reference_dirty=1;
        }
        if(lut_mode&&!lut_carousel&&!lut_full_minimal&&lut_reference_sample&&!child&&!queue.commit_requested&&lut_reference_dirty&&tick>=lut_reference_due)
            dirty=1;
        int frame_ms=lut_hud_moving()&&!lut_hud_motion_quality?33:NX_UI_FRAME_MS;
        if (tick >= next_frame && !quit && (!queue.close_requested||hud_closing)) {
            /* A continuous drag/wheel burst paints on the target schedule
             * instead of on every event; dirty stays set, so the frame after
             * the burst always paints the final state. Single keys never enter
             * this hold. */
            if (dirty && tick >= lut_paint_hold) {
                long long draw_started = now_ms(), elapsed;
                long long reference_started = 0, reference_ms = 0, sync_us = 0;
                if(refresh)xlib.surf->force_full=1;
                if(lut_mode&&!child&&!queue.commit_requested&&tick>=lut_reference_due) {
                    reference_started = now_ms();
                    lut_refresh_preview();
                    if(!lut_carousel)lut_update_reference();
                    reference_ms = now_ms() - reference_started;
                    /* Bounded publish: the rebuild either produced a complete
                     * newest-version image or left the previous one intact. */
                    lut_reference_due = reference_started +
                        (reference_ms > NX_UI_REFERENCE_BUDGET_MS ? NX_UI_REFERENCE_SLOW_MS : NX_UI_TARGET_MS);
                }
                if(lut_mode&&!lut_carousel&&!lut_full_minimal&&lut_reference_sample&&lut_reference_dirty&&!child&&!queue.commit_requested)lut_reference_final=1;
                dirty = 0; draw(); render_count++; painted = 1;
                /* Fixed-rate slot. The next paint may start at the frame
                 * deadline one target period from this frame's own deadline,
                 * not one period from this paint's start: processing the event
                 * batch happens before draw_started is sampled, so a
                 * start-relative hold landed a few milliseconds past the next
                 * deadline and cost a whole frame per paint (82-83 ms measured
                 * against a 40 ms target). A paint that overruns the target
                 * still moves the slot to just after it finishes, so sustained
                 * input cannot stack paints. */
                if (continuous >= 2 && !discrete) {
                    lut_paint_hold = tick + frame_ms;
                    if (lut_paint_hold <= draw_started) lut_paint_hold = draw_started + 1;
                } else lut_paint_hold = 0;
                if (lut_mode && lut_page_requested) {
                    /* Normal paints already flush in draw(); only the trace
                     * path fences the page frame to time it. The request flag
                     * must be consumed in both modes. */
                    if (trace_frames) {
                        unsigned long long sync_started=nx_cpu_us();
                        XSync(display, False);
                        sync_us=(long long)(nx_cpu_us()-sync_started);
                        fprintf(stderr, "LUT_PAGE pid=%ld shown_ms=%lld elapsed_ms=%lld\n",
                            (long)getpid(), now_ms(), now_ms()-lut_page_requested);
                    }
                    lut_page_requested = 0;
                }
                if (xlib.surf->present_failed) queue.close_requested = 1;
                elapsed = now_ms() - draw_started;
                if(hud_was_moving||lut_hud_moving()||
                   (lut_mode&&live&&lut_carousel&&elapsed>=100))lut_hud_draw_cost(elapsed);
                if (elapsed > max_draw_ms) max_draw_ms = elapsed;
                if (trace_frames)
                    fprintf(stderr, "PANEL_DRAW pid=%ld ref_ms=%lld evt_ms=%lld draw_ms=%lld damage_us=%llu raster_us=%llu upload_us=%llu raster_px=%llu upload_px=%llu rotate_us=%llu put_us=%llu flush_us=%llu sync_us=%lld changed_px=%llu\n",
                        (long)getpid(), reference_ms, event_ms, elapsed, xlib.surf->last_damage_us,
                        xlib.surf->last_raster_us, xlib.surf->last_upload_us,
                        xlib.surf->last_raster_pixels, xlib.surf->last_upload_pixels,
                        xlib.surf->last_rotate_us,xlib.surf->last_put_us,xlib.surf->last_flush_us,sync_us,
                        xlib.surf->last_changed_pixels);
                if (trace_frames)
                    fprintf(stderr, "PANEL_FASTFILL pid=%ld rows=%llu\n",
                        (long)getpid(), xlib.surf->last_fill_rows);
            } else {
                /* Trace the reason a dirty frame did not paint: the burst hold
                 * or the frame deadline decides it, never a missing input. */
                if (trace_frames && dirty)
                    fprintf(stderr, "PANEL_SKIP pid=%ld tick=%lld next_frame=%lld hold=%lld continuous=%d discrete=%d\n",
                        (long)getpid(), tick, next_frame, lut_paint_hold, continuous, discrete);
                if (refresh && render_count) {
                    /* Retained image: expose needs one upload, no layout/font work. */
                    XSetClipMask(display, xlib.surf->gc, None);
                    nk_xsurf_blit(window, xlib.surf, (unsigned)width, (unsigned)height);
                    XFlush(display); blits++;
                }
            }
            /* Include rasterization in the frame budget: the next deadline is
             * one target period after this frame's own deadline, measured from
             * the loop tick rather than from the draw start, so a normal paint
             * does not skip a whole frame. */
            if ((events && !mfw_services) || painted || refresh) next_frame = tick + frame_ms;
            if (trace_frames && (events || painted || refresh))
                fprintf(stderr, "PANEL_FRAME pid=%ld dequeued_ms=%lld submitted_ms=%lld events=%d painted=%d exposed=%d\n",
                    (long)getpid(), input_dequeued, now_ms(), events, painted, refresh);
        }
        if (shot && render_count) { snapshot(shot); break; }
        if (quit) break;
        tick = now_ms(); pending = XPending(display);
        hud_closing=lut_mode&&lut_hud&&lut_hud_leaving&&!panel_input.unmapped;
        delay_reason = "none";
        if(camera_ref&&lut_live_due-tick<delay){
            delay=lut_live_due>tick?lut_live_due-tick:0;delay_reason="camera_reference";
        }
        if (child) { delay = 100; delay_reason = "child"; }
        if (srw_needs_tick() && delay > 100) { delay = 100; delay_reason = "srw"; }
        /* Launch after the loading frame, without waiting a full worker poll.
         * Pipe EOF can precede waitpid readiness by one scheduler turn. */
        if (mfw_preview == 12 && srwui_decode_stage == 2 && !dirty) {
            delay = 0; delay_reason = "srw";
        }
        if (srwui_decode_pending && srwui_decode_pipe < 0 && delay > 5) {
            delay = 5; delay_reason = "srw";
        }
        if (lut_panel_preview_worker&&!lut_panel_preview_ready&&delay>100)
            { delay=100; delay_reason="child"; }
        if (feature_back_focus_pid&&delay>100)
            { delay=100; delay_reason="child"; }
        if(service_power_active) {
            long long due=service_power_due(tick)-tick;
            if(due<delay){delay=due;delay_reason="panel_power";}
        }
        if (animate_apply && lut_apply_tick > tick && lut_apply_tick-tick < delay)
            { delay = lut_apply_tick-tick; delay_reason = "apply_tick"; }
        if(lut_mode&&live&&tick<lut_preview_until){
            if(lut_preview_due<=tick&&!queue.close_requested&&!child){
                if(lut_refresh_preview()){
                    long long preview_paint_due=next_frame>lut_paint_hold?next_frame:lut_paint_hold;
                    dirty=1;
                    if(preview_paint_due<=tick){delay=0;delay_reason="preview_due";}
                }
            }
            if(tick<lut_preview_until&&lut_preview_due>tick&&lut_preview_due-tick<delay)
                { delay=lut_preview_due-tick; delay_reason = "preview_due"; }
        }
        if(lut_mode&&lut_reference_press&&!lut_reference_original&&lut_reference_pressed_at+300>tick&&lut_reference_pressed_at+300-tick<delay)
            { delay=lut_reference_pressed_at+300-tick; delay_reason = "reference_press"; }
        if (services_visible() && service_due > tick && service_due - tick < delay)
            { delay = service_due - tick; delay_reason = "service_due"; }
        if (!child && (!lut_panel_preview_worker||lut_panel_preview_ready) &&
            queue.desired >= 0 && (queue.desired != queue.applied || queue.commit_requested))
            if (queue.due - tick < delay) { delay = queue.due - tick; delay_reason = "queue_due"; }
        if (lifetime > 0 && !queue.close_requested && started + lifetime - tick < delay)
            { delay = started + lifetime - tick; delay_reason = "lifetime"; }
#ifdef NX_S01_VM
        /* A completed shot has no child fd left to wake the menu. */
        if (s01_close_at && s01_close_at - tick < delay)
            { delay = s01_close_at - tick; delay_reason = "close"; }
#endif
        /* A hidden panel waiting for its backend cannot draw. Its stale frame
         * deadline must not turn the child wait into a zero-timeout spin. */
        if (!queue.close_requested||hud_closing) {
            if (pending && next_frame - tick < delay) { delay = next_frame - tick; delay_reason = "pending_frame"; }
            /* A paint needs both deadlines. Waking on the older frame
             * deadline while the hold is active would busy-loop in select. */
            long long paint_due = next_frame > lut_paint_hold ? next_frame : lut_paint_hold;
            if ((dirty||lut_hud_moving()) && paint_due > tick && paint_due - tick < delay)
                { delay = paint_due - tick; delay_reason = "paint_due"; }
            /* A paint that overruns its frame slot leaves paint_due already
             * expired: with a HUD animation running (or the final dirty
             * frame a quality degrade left behind) the next frame must
             * wake now or select sleeps until input and the animation
             * freezes mid-tween. The draw itself paces the loop then;
             * an undrawable or closing panel never takes this branch. */
            else if (paint_due <= tick && !panel_input.unmapped &&
                     panel_visibility==VisibilityUnobscured &&
                     (lut_hud_moving() ||
                      (dirty && lut_hud_motion_quality==2 && lut_carousel &&
                       (lut_mode||srw_hud_active))))
                { delay = 0; delay_reason = "paint_due";
                  if (trace_frames)
                      fprintf(stderr, "PANEL_HUD_DUE pid=%ld tick=%lld paint_due=%lld moving=%d dirty=%d quality=%d immersive=%d\n",
                              (long)getpid(), tick, paint_due, lut_hud_moving(),
                              dirty, lut_hud_motion_quality, lut_hud_immersive); }
            /* A coalesced reference rebuild must still run once the burst ends,
             * even when nothing else asks for a paint. It cannot run while a
             * backend child or a commit owns the engine, so an already expired
             * rebuild deadline must not keep select at zero timeout: the child
             * reap tick is the wake source until the rebuild is possible. */
            if (!child && !queue.commit_requested && lut_mode && !lut_carousel && !lut_full_minimal && lut_reference_sample &&
                (lut_reference_dirty || lut_reference_final) && lut_reference_due > tick && lut_reference_due - tick < delay)
                { delay = lut_reference_due - tick; delay_reason = "reference_due"; }
            /* The HUD preview debounce is a real timer: a wheel step can end the
             * input burst with no further X event, and nothing else would wake
             * the loop to run lut_hud_preview_tick(). An already expired deadline
             * is still pending work, so wake now instead of waiting for input. */
            if (!child && lut_mode && lut_hud_preview_due && lut_hud_preview_due - tick < delay)
                { delay = lut_hud_preview_due - tick; delay_reason = "hud_preview_due"; }
            /* The 16-slot prefetch cadence is also a real timer: a wheel burst
             * may end with no further X event. */
            if (lut_mode && lut_hud && lut_prefetch_due > tick && lut_prefetch_due - tick < delay)
                { delay = lut_prefetch_due - tick; delay_reason = "lut_prefetch_due"; }
            if (lut_mode && lut_catalog_path[0] && lut_catalog_check_due > tick && lut_catalog_check_due - tick < delay)
                { delay = lut_catalog_check_due - tick; delay_reason = "lut_catalog_due"; }
            if((lut_mode||srw_hud_active)&&lut_carousel&&lut_hud_can_idle()&&lut_hud_idle_due-tick<delay)
                { delay=lut_hud_idle_due-tick;delay_reason="hud_idle"; }
        }else if(!child&&!queue.commit_requested&&!lut_panel_preview_worker){
            delay=0;delay_reason="close";
        }
        if(srw_hud_active) {
            if(srwui_render_pending&&!srwui_frame_busy) delay=0;
            if(srwui_hold_due&&srwui_hold_due-tick<delay) delay=srwui_hold_due-tick;
        }
        if (delay < 0) delay = 0;
        if (!delay) {
            zero_delay_wakes++;
            for (unsigned int ri = 0; ri < sizeof reason_names / sizeof *reason_names; ri++)
                if (!strcmp(delay_reason, reason_names[ri])) { reason_count[ri]++; break; }
        }
        FD_ZERO(&fds);
        /* Pending events are already in the client queue. Watching a readable
         * server fd before the frame deadline would spin under an input burst. */
        if (!pending) FD_SET(ConnectionNumber(display), &fds);
        if (child_fd >= 0 && !pipe_eof) FD_SET(child_fd, &fds);
        if (panel_input.ev_fd >= 0) FD_SET(panel_input.ev_fd, &fds);
        wait.tv_sec = (long)(delay/1000); wait.tv_usec = (long)(delay%1000)*1000;
        {
            int highest = ConnectionNumber(display);
            if (srwui_jpeg && srwui_decode_pipe >= 0 && srwui_decode_pipe < FD_SETSIZE) {
                FD_SET(srwui_decode_pipe, &fds);
                if (srwui_decode_pipe > highest) highest = srwui_decode_pipe;
            }
            if(srw_hud_active && srwui_frame_busy) {
                FD_SET(srwui_frame_fd,&fds);
                if(srwui_frame_fd>highest)highest=srwui_frame_fd;
            }
            if (child_fd > highest) highest = child_fd;
            if (panel_input.ev_fd > highest) highest = panel_input.ev_fd;
            alarm(0);
            select(highest+1, &fds, NULL, NULL, &wait);
        }
        wakeups++;
    }
    srwui_stop_renderer();
    srwui_collect_free();
    if (trace_frames && lut_mode)fprintf(stderr,"LUT_PREVIEW_READS count=%u\n",lut_preview_reads);
    if (trace_frames && lut_mode)
        fprintf(stderr,"PANEL_FINAL selected=%d field=%d strength=%d tune=%d,%d,%d,%d,%d,%d,%d\n",
            selected,lut_field,lut_strength,lut_tune.value[0],lut_tune.value[1],lut_tune.value[2],
            lut_tune.value[3],lut_tune.value[4],lut_tune.value[5],lut_tune.value[6]);
    fprintf(stderr, "EXIT renders=%d elapsed_ms=%lld wakeups=%d blits=%d max_draw_ms=%lld zero_delay=%lld\n",
        render_count, now_ms()-started, wakeups, blits, max_draw_ms, zero_delay_wakes);
    if (zero_delay_wakes) {
        fprintf(stderr, "PANEL_SPIN");
        for (unsigned int ri = 0; ri < sizeof reason_names / sizeof *reason_names; ri++)
            if (reason_count[ri]) fprintf(stderr, " %s=%lld", reason_names[ri], reason_count[ri]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr,"PANEL_UPLOAD full=%u partial=%u skipped=%u pixels=%llu\n",xlib.surf->full_uploads,
        xlib.surf->partial_uploads,xlib.surf->skipped_uploads,xlib.surf->uploaded_pixels);
    fprintf(stderr,"PANEL_RASTER pixels=%llu\n",xlib.surf->raster_pixels);
    log_resources("exit");
    alarm(5);
    nx_panel_input_hide(&panel_input);
    nx_panel_input_drain_s1(&panel_input, request_s1_close);
    if(feature_back_focus_pid)kill(-feature_back_focus_pid,SIGKILL);
    nk_xlib_shutdown(); nk_xfont_del(display, font);nk_xfont_del(display,hint_font);
    nk_xfont_del(display,lut_hud_title_font);
    nk_xfont_del(display,lut_hud_slim_title_font);
    nk_xfont_del(display,lut_hud_card_font);
    nk_xfont_del(display,lut_hud_ui_font);
    alarm(0);
    nx_panel_input_close_evdev(&panel_input);
    alarm(5);
    lut_prefetch_summary();
    nx_ui_log_summary();
    XDestroyWindow(display, window); XSync(display, False);
    lut_save_navigation();
    if(mfw_dial_key&&!panel_yielded&&!interrupted&&!panel_send_dial_key(mfw_dial_key))
        fprintf(stderr,"MFW mode request unavailable\n");
    if (mfw_stock_key) {
        Window target; int revert; XWindowAttributes target_attr;
        XGetInputFocus(display, &target, &revert);
        KeyCode code = XKeysymToKeycode(display, XStringToKeysym(mfw_stock_key));
        if (code && target != None && target != PointerRoot && target != window &&
            XGetWindowAttributes(display, target, &target_attr) && target_attr.map_state == IsViewable) {
            int down = XTestFakeKeyEvent(display, code, True, 0);
            int up = XTestFakeKeyEvent(display, code, False, 0);
            XSync(display, False);
            fprintf(stderr, "MFW stock_input key=%s press_sent=%d release_sent=%d delivery_only=1\n", mfw_stock_key, down, up);
        } else fprintf(stderr, "MFW stock_input key=%s unavailable\n", mfw_stock_key);
    }
    /* Exit hands the timer back to stock before the panel disappears; the
     * loader's 45 s watchdog is the fallback if this write cannot happen. */
    service_power_release();
    lut_live_close();
    XCloseDisplay(display); close(lockfd); alarm(0);
    lut_panel_preview_shutdown();
    if(mfw_menu_after_exit[0]){
        char runtime[NXUI_PATH],state[NXUI_PATH];
        const char *service=mfw_control_root(runtime,state);
        if(service&&!setenv("NX300M_MOD_ROOT",service,1)){
            if(*state)setenv("NX_STATE_DIR",state,1);
            else unsetenv("NX_STATE_DIR");
            /* lut-panel.sh holds the launcher flock on fd 8. The next
             * nxui opens the same lock independently in services mode. */
            mfw_child_close_fds();
            execl("/bin/sh","sh",mfw_menu_after_exit,(char *)0);
        }
        fprintf(stderr,"MFW menu handoff failed path=%s errno=%d\n",mfw_menu_after_exit,errno);
        return 1;
    }
    return 0;
}
