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
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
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
#include "nx_favorites_store.h"
#include "remote/custom_key_context.h"
extern Bool XTestFakeKeyEvent(Display *, unsigned int, Bool, unsigned long);
/* glibc 2.13 exposes the versioned ARM stat64 entry points. */
extern int __xstat64(int, const char *, struct stat64 *);
extern int __lxstat64(int, const char *, struct stat64 *);

static struct nx_recipe recipes[NXUI_MAX_RECIPES];
static struct nx_item items[NXUI_MAX_ITEMS];
static struct nx_queue queue;
static const char *root, *engine, *arm_runner;
static int count, item_count, selected, menu, page, live, dirty = 1, quit;
/* A successful LUT choice stays selected when the panel closes. */
static int lut_mode = 0;
static int mfw_services, mfw_selected, mfw_readonly, mfw_open_lut, mfw_preview, mfw_quick;
static const char *mfw_menu_root, *mfw_menu_engine;
static int mfw_lut_quick, mfw_return_requested;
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
static char mfw_status[1024];
/* An applied control with a failed preference write must retry the same value,
 * rather than toggling the now-changed firmware state back again. */
static char mfw_fw_action[64],mfw_fw_retry[4][64],mfw_child_action[40];
static int mfw_fw_slot(const char *action) {
    if(!strncmp(action,"fw-mode-lock",12))return 0;
    if(!strncmp(action,"fw-animation",12))return 1;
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
static int lut_reference_scene,lut_reference_original,lut_reference_press,lut_list_open,lut_list_cursor;
static int lut_fn_down;
#define NX_HUD_H 224
#define NX_CAROUSEL_H 240
#define NX_HUD_SLIM_H 160
#define NX_HUD_PEEK_H 58
#define NX_HUD_TUNE_H 344
#define NX_HUD_BADGE_H 86
static int lut_hud,lut_hud_drawer,lut_hud_group_menu;
/* Fullscreen theme "minimal" is a two-page presentation of layout 0: a live
 * viewfinder instrument and a group/style catalogue. It is not a floating HUD
 * and does not change the saved 0/1 layout value. */
static int lut_full_minimal,lut_full_catalog,lut_full_param_focus;
static int lut_full_group_scroll,lut_full_list_scroll,lut_full_group_cursor;
static int lut_reference_sample=1;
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
 * the undo is the stock passthrough rather than any table. */
static long long lut_hud_preview_due;
static int lut_hud_preview_used,lut_hud_preview_again,lut_hud_restore_off;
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
static int lut_hud_start_restore(void);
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
static long long lut_preview_due,lut_preview_until;
static unsigned lut_preview_reads;
static int lut_brand[NXUI_MAX_RECIPES],lut_favorite[NXUI_MAX_RECIPES];
static const char *lut_categories[]={"全部","收藏","富士","奥巴","宾得","松下","理光","索尼","自制","胶片模拟"};
enum { NX_LUT_BUILTIN_CATEGORY_COUNT=sizeof lut_categories/sizeof *lut_categories,
       NX_LUT_CUSTOM_GROUP_MAX=32,
       NX_LUT_CUSTOM_GROUP_BASE=NX_LUT_BUILTIN_CATEGORY_COUNT,
       NX_LUT_CATEGORY_COUNT=NX_LUT_CUSTOM_GROUP_BASE+NX_LUT_CUSTOM_GROUP_MAX };
static uint32_t lut_custom_group_mask[NXUI_MAX_RECIPES];
static char lut_custom_group_id[NX_LUT_CUSTOM_GROUP_MAX][48];
static char lut_custom_group_label[NX_LUT_CUSTOM_GROUP_MAX][96];
static int lut_custom_group_count;
static int lut_category_count[NX_LUT_CATEGORY_COUNT];
/* Per-look edit drafts keyed by the stable look id, never by row order. Only
 * looks whose buffer differs from their persisted baseline occupy a slot. */
#define NX_LUT_DRAFT_MAX 64
struct nx_lut_look_draft { char key[64]; struct nx_lut_tune tune; int strength,durability_pending; };
static struct nx_lut_look_draft lut_look_drafts[NX_LUT_DRAFT_MAX];
static int lut_look_draft_count;
static pid_t child;
static struct nx_lut_tune lut_base_tune;  /* persisted baseline of the selected look */
static int lut_base_strength;
/* Confirmed LUT requests are immutable snapshots: pending = confirmed and
 * waiting for dispatch, inflight = owned by the running child. Parameters are
 * copied at confirm time and never re-read from the live edit buffer. */
struct nx_lut_request { char key[64]; struct nx_lut_tune tune; int strength,exit_after,is_off; unsigned generation; };
static struct nx_lut_request lut_request_pending;
static struct nx_lut_request lut_request_inflight;
static int lut_request_pending_valid,lut_request_inflight_valid;
static unsigned lut_request_serial;
static void lut_load_tune(void);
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
    return lut_strength!=lut_base_strength||memcmp(&lut_tune,&lut_base_tune,sizeof lut_tune)||
        (slot>=0&&lut_look_drafts[slot].durability_pending);
}
static int lut_has_changes(void) {
    return lut_current_dirty()||lut_look_draft_count>0;
}
static int lut_matches_applied(void) {
    return selected==lut_origin_selected&&(!selected||
        (lut_strength==lut_origin_strength&&!memcmp(&lut_tune,&lut_origin_tune,sizeof lut_tune)));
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
    if(!lut_mode||!lut_hud||target<0||target>2)return 0;
    if(child||queue.commit_requested||queue.close_requested||lut_leave_dialog)return 0;
    if(target&&lut_look_draft_count)return 0;
    if(!lut_confirm_durable||lut_submit_failed||lut_has_changes()||selected<=0)return 0;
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
    lut_look_drafts[slot].durability_pending=1;
    if(!strcmp(recipes[selected].key,request->key))lut_draft=1;
}
static void lut_baseline_load(int index) {
    struct nx_lut_tune disk={{0}};unsigned strength=100;
    if(index>0)nx_tune_load(root,recipes[index].key,&disk,&strength);
    lut_base_tune=disk;lut_base_strength=(int)strength;
}
/* Stash the selected look's edit buffer when navigation moves elsewhere. A
 * buffer matching its persisted baseline removes any draft instead. */
static int lut_draft_stash(void) {
    if(!lut_mode||selected<=0)return 1;
    const char *key=recipes[selected].key;
    int slot=lut_draft_slot(key);
    if(lut_strength==lut_base_strength&&!memcmp(&lut_tune,&lut_base_tune,sizeof lut_tune)&&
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
    return 1;
}
/* Keep the outgoing look's edit, then restore the incoming look's own draft
 * or its persisted values. Browsing never commits anything to the camera.
 * The persisted state is read once per switch and doubles as the baseline. */
static int lut_select_look(int index) {
    if(index==selected)return 1;
    if(!lut_draft_stash())return 0;
    selected=index;
    struct nx_lut_tune disk={{0}};unsigned strength=100;
    if(index>0)nx_tune_load(root,recipes[index].key,&disk,&strength);
    lut_base_tune=disk;lut_base_strength=(int)strength;
    int slot=index>0?lut_draft_slot(recipes[index].key):-1;
    if(slot>=0) {
        lut_tune=lut_look_drafts[slot].tune;lut_strength=lut_look_drafts[slot].strength;
        fprintf(stderr,"LUT_DRAFT_RESTORE key=%s strength=%d values=%d,%d,%d,%d,%d,%d,%d\n",recipes[index].key,lut_strength,
            lut_tune.value[0],lut_tune.value[1],lut_tune.value[2],lut_tune.value[3],
            lut_tune.value[4],lut_tune.value[5],lut_tune.value[6]);
    } else {lut_tune=disk;lut_strength=(int)strength;}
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
    return !strcmp(a->key,b->key)&&a->strength==b->strength&&a->is_off==b->is_off&&
        !memcmp(&a->tune,&b->tune,sizeof a->tune);
}
static int touch_x, touch_active;
static long long close_flag_check;
static struct nx_panel_input panel_input = {.ev_fd = -1};
static int busy_kind, child_fd = -1, output_len, child_timed_out, child_slow;
static pid_t mfw_retired_child;
static int mfw_child_readonly, mfw_child_preview, mfw_child_wireless;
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
    if (lut_live_panel()) {
        ctx->style.window.background = nk_rgba(0, 0, 0, 0);
        ctx->style.window.fixed_background = nk_style_item_color(nk_rgba(0, 0, 0, 0));
        ctx->style.window.border_color = nk_rgba(0, 0, 0, 0);
        ctx->style.window.border = 0;
    } else {
        ctx->style.window.background = nk_rgb(23, 24, 26);
        ctx->style.window.fixed_background = nk_style_item_color(nk_rgb(23, 24, 26));
    }
    if (xlib.surf) xlib.surf->translucent = lut_live_panel() ? 1 : 0;
    if (display && window) {
        XSetWindowBackground(display, window, lut_live_panel() ? 0UL : BlackPixel(display, screen));
    }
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
    int observed=nx_preview_state(root),changed=observed!=lut_preview_shown;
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
    XSync(display, False); XSetErrorHandler(old);
    return found;
}
static void panel_window_trace(const char *stage) {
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
    XSync(display, False);
    XSetErrorHandler(old);
    fprintf(stderr, "PANEL_WINDOW stage=%s window=0x%lx map=%d visibility=%d focus=0x%lx previous=0x%lx mapped_above=%u depth=%d\n",
        stage, window, attributes.map_state, panel_visibility, current, panel_input.previous_focus, above, attributes.depth);
}
static int panel_show(void) {
    panel_visibility = VisibilityFullyObscured;
    panel_input.unmapped = 0;
    XMapRaised(display, window);
    XSetClipMask(display, xlib.surf->gc, None);
    nk_xsurf_blit(window, xlib.surf, (unsigned)width, (unsigned)height);
    /* The blit copied whatever the surface held before this session's first
     * draw. Drop the retained-frame state so the next render uploads a full
     * image instead of diffing against that stale content; the diff would
     * otherwise leave untouched bands (the action row) blank. */
    xlib.surf->image_valid = 0;
    xlib.surf->force_full = 1;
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
        if (panel_visibility == VisibilityUnobscured) {
            nk_xsurf_blit(window, xlib.surf, (unsigned)width, (unsigned)height);
            XSync(display, False);
        }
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
static int panel_camera_task_count(int pid,const char *wanted,unsigned *count) {
    char path[64],line[128],wanted_line[32];
    snprintf(wanted_line,sizeof wanted_line,"%s",wanted);
    snprintf(path,sizeof path,"/proc/%d/task",pid);
    DIR *directory=opendir(path);if(!directory)return 0;
    *count=0;struct dirent *entry;int ok=1;errno=0;
    while((entry=readdir(directory))){
        char *end;long tid=strtol(entry->d_name,&end,10);
        if(!*entry->d_name||*end||tid<=0)continue;
        snprintf(path,sizeof path,"/proc/%d/task/%ld/comm",pid,tid);
        FILE *comm=fopen(path,"r");if(!comm){ok=0;break;}
        int got=fgets(line,sizeof line,comm)!=NULL,failed=ferror(comm);fclose(comm);
        if(!got||failed){ok=0;break;}
        line[strcspn(line,"\r\n")]=0;
        if(!strcmp(line,wanted_line))++*count;
        errno=0;
    }
    if(errno)ok=0;
    closedir(directory);return ok;
}
static int panel_liveview_snapshot(struct custom_key_context *context,uint32_t *ui_state,
        uint32_t *native_state,unsigned *videosrc,unsigned *udd) {
    uint32_t application=0,state=0,page=0,preview=0,native=0;
    *ui_state=*native_state=0;*videosrc=*udd=0;
    if(!custom_key_context_identity(context)||
       !custom_key_context_read(context,0x4c9c5c,&application,4)||application!=0x24c0b8||
       !custom_key_context_read(context,0x4c9c64,&state,4)||
       !custom_key_context_read(context,0x4de4d4,&page,4)||
       !panel_camera_task_count(context->pid,"videosrc",videosrc)||
       !panel_camera_task_count(context->pid,"udd_intr_handle",udd))return -1;
    *ui_state=page;
    /* Every non-Liveview page uses the same hidden gate. Playback alone gets
     * one native return key below; menus, settings and unknown pages keep the
     * panel hidden and wait for the stock state machine to finish. */
    if(state!=0x4c9f04)return 0;
    if(
       !custom_key_context_read(context,0x4c9f04,&preview,4)||preview!=0x24c838||
       preview>UINT32_MAX-0x34||!custom_key_context_read(context,preview+0x34,&native,4))return -1;
    *native_state=native;
    /* Liveview readiness is application identity + live camera threads plus
     * the stock preview being in a liveview state. Healthy NX300M 1.15
     * liveview was observed with native_state=2231780; the ARM fixture marks
     * its liveview with 7. Any other native value (menus, playback, unknown
     * stock states) must keep the panel hidden. */
    return (*videosrc>=1&&*udd>=2&&(native==7||native==2231780))?1:2;
}
/* UI_Get_State(2) reads 0x4de4d4. The LCD Playback handlers accept XF86Tools
 * (internal key 11) in Single, Thumbnail, DZoom, Menu, Slideshow, Movie,
 * Panorama, Folder, Movie Trim and Photo Edit. CMM is the only LCD page in
 * that range without a return action; HDMI uses a separate state family. */
static int panel_playback_has_return_key(uint32_t ui_state) {
    return (ui_state>=18&&ui_state<=26)||ui_state==28;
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
        int status=panel_liveview_snapshot(&context,&page,&native,&videosrc,&udd);
        if(status==1){
            fprintf(stderr,"PANEL_LIVEVIEW ready elapsed_ms=%lld ui_state=%u native_state=%u videosrc=%u udd_intr_handle=%u returned=%d\n",
                now_ms()-started,page,native,videosrc,udd,sent);
            custom_key_context_close(&context);return 1;
        }
        if(status!=last_status||page!=last_page||native!=last_native||videosrc!=last_videosrc||udd!=last_udd)
            fprintf(stderr,"PANEL_LIVEVIEW waiting status=%d ui_state=%u native_state=%u videosrc=%u udd_intr_handle=%u elapsed_ms=%lld\n",
                status,page,native,videosrc,udd,now_ms()-started);
        last_status=status;last_page=page;last_native=native;last_videosrc=videosrc;last_udd=udd;
        if(status==0&&!sent&&start_state==0x4da0f0&&panel_playback_has_return_key(page)){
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
static int service_power_armed,service_power_active;
static long long service_power_tick,service_power_written;
#define SERVICE_POWER_RENEW_MS 20000
#define SERVICE_POWER_LIMIT_MS 180000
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
    int status;waitpid(pid,&status,0);
}
static void service_power_write(int on,long long tick) {
    /* The loader deduplicates by content. A renewal must change the request
     * while leaving its first four bytes compatible with the installed blob. */
    char body[64];
    int n=snprintf(body,sizeof body,"pt %d %lld\n",on,tick);
    if(!nx_atomic_text_write("/var/run","nx300m-settings-request",body,(size_t)n))
        fprintf(stderr,"PANEL_POWER request failed on=%d errno=%d\n",on,errno);
}
static void service_power_touch(void) {
    long long tick=now_ms();
    service_power_tick=tick;
    if(!service_power_active){
        service_power_active=1;
        service_power_arm();
        service_power_write(1,tick);
        service_power_written=tick;
    }
}
static void service_power_release(void) {
    if(!service_power_active)return;
    service_power_active=0;
    service_power_write(0,now_ms());
}
static long long service_power_due(void) {
    long long renew=service_power_written+SERVICE_POWER_RENEW_MS;
    long long idle=service_power_tick+SERVICE_POWER_LIMIT_MS;
    return renew<idle?renew:idle;
}
static void service_power_update(long long tick) {
    if(!service_power_active)return;
    if(panel_input.unmapped || tick-service_power_tick>=SERVICE_POWER_LIMIT_MS) {
        service_power_release();
    } else if(tick>=service_power_due()) {
        service_power_write(1,tick);
        service_power_written=tick;
    }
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
    int hud_height = lut_hud_drawer || lut_hud_group_menu ? NX_HUD_TUNE_H :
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
    char directory[NXUI_PATH],names[NXUI_MAX_RECIPES][32];int found=0;
    if (snprintf(directory,sizeof directory,"%s/looks",root)>=(int)sizeof directory) return;
    DIR *dir=opendir(directory);if (!dir) return;
    struct dirent *entry;
    while ((entry=readdir(dir))&&found<NXUI_MAX_RECIPES)
        if (blend_name_valid(entry->d_name)) strcpy(names[found++],entry->d_name);
    closedir(dir);
    qsort(names,found,sizeof names[0],blend_name_compare);
    for (int i=0;i<found&&count<NXUI_MAX_RECIPES;i++) {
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
/* This only reads the catalogue and choice. Loading the adapter, restoring a
 * saved look and synchronizing preview belong to explicit control events. */
static int load_lut_choices(const char *path) {
    int n = nx_load_recipes(path, recipes+1, NXUI_MAX_RECIPES-1);
    if (n < 0) return 0;
    memset(recipes, 0, sizeof *recipes);
    strcpy(recipes[0].key, "__off"); strcpy(recipes[0].label, "关");
    count = n+1;
    load_blend_choices();
    lut_hud_name_cache_reset();
    selected = lut_draft = lut_edit = lut_category_focus = 0; lut_strength = 100;lut_toolbar_focus=-1;
    lut_preview_shown=-1;lut_preview_due=lut_preview_until=0;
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
    if(selected>0){unsigned preset_strength=(unsigned)lut_strength;
        if(nx_tune_load(root,recipes[selected].key,&lut_tune,&preset_strength))lut_strength=(int)preset_strength;}
    /* The persisted card state is the tuning baseline; a surviving draft from
     * an earlier panel visit still wins for its own look. */
    lut_baseline_load(selected);
    if(selected>0) {
        int slot=lut_draft_slot(recipes[selected].key);
        if(slot>=0) {lut_tune=lut_look_drafts[slot].tune;lut_strength=lut_look_drafts[slot].strength;}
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
    snprintf(mfw_lut_root, sizeof mfw_lut_root, "%s", data);
    mfw_menu_root = root; mfw_menu_engine = engine; root = mfw_lut_root;
    if (!load_lut_choices(catalogue)) { root = mfw_menu_root; mfw_menu_root = NULL; message("LUT 列表读取失败"); return; }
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
    lut_panel_preview_requested=lut_panel_preview;
    lut_hud_preview_due=0;lut_hud_preview_used=0;lut_hud_preview_again=0;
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
    setenv("NX300M_MOD_ROOT", root, 1);
    mfw_services = menu = 1; mfw_quick = mfw_lut_quick;
    lut_mode = live = lut_draft = 0; nx_queue_init(&queue);
    lut_hud=lut_hud_drawer=lut_hud_group_menu=0;
    lut_full_minimal=lut_full_catalog=lut_full_param_focus=0;
    lut_carousel=NX_HUD_THEME_CLASSIC;
    lut_hud_compact=lut_hud_peek=0;
    lut_panel_preview=lut_panel_preview_requested=0;
    lut_hud_preview_due=0;lut_hud_preview_used=0;lut_hud_preview_again=0;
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
    /* An explicit commit or save owns the card and the preview now. */
    lut_prefetch_cancel();
    lut_hud_last_sent_valid=0;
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
    /* H1: every exit-intent confirmation (OK/top save, close-LUT, return to
     * menu) first persists ALL unsaved drafts; only the displayed request is
     * committed to the camera. Fn (target 0) still saves the current look
     * only. A partial flush failure keeps the remaining drafts and stays in
     * the panel for an explicit retry. */
    if(target&&lut_look_draft_count&&lut_drafts_flush()) {
        lut_submit_failed=1;dirty=1;
        message("部分调整保存未确认 · 请重试或继续编辑");
        fprintf(stderr,"LUT_CONFIRM flush_failed remaining=%d target=%d\n",lut_look_draft_count,target);
        return;
    }
    /* Freeze the confirmed request: identity, parameters and exit intent are
     * copied here and never re-read from the live edit buffer afterwards. */
    snprintf(lut_request_pending.key,sizeof lut_request_pending.key,"%s",recipes[selected].key);
    lut_request_pending.tune=lut_tune;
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
        ((lut_carousel==NX_HUD_THEME_SLIM&&lut_hud_drawer)||lut_full_minimal);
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
static void read_output(void) {
    char buf[512]; ssize_t n;
    if (child_fd < 0) return;
    while ((n = read(child_fd, buf, sizeof buf)) > 0) {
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
    if (n == 0) pipe_eof = 1;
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
    if (kind == 1) preview_status(); else message("正在执行…");
    return 1;
}
/* Only a running SmartFilter preview can accept a mailbox hot update. With
 * the preview off this is a no-op by construction: no child, no selection
 * write, no card write. The debounce coalesces a wheel burst into one
 * transaction; the tune snapshot is taken when the child starts. */
static void lut_hud_schedule_preview(void) {
    if(!lut_live_panel()||!lut_mode||queue.commit_requested||queue.close_requested)return;
    if(lut_preview_shown!=NX_PREVIEW_ON)return;
    /* A running hot update already owns the mailbox; remember the newer edit
     * and reschedule once it completes instead of queueing a second child. */
    if(child){if(busy_kind==6)lut_hud_preview_again=1;return;}
    lut_hud_preview_due=now_ms()+150;
    /* Remember what the camera was actually showing before this session
     * re-pointed the RAM selection, so a discard restores that exact state
     * without touching the card. The runtime selection file is the authority:
     * lut_origin_selected only mirrors the card record and is -1 (or 0) for
     * a stock start, and it never knows about a composed nx-tune-* directory. */
    if(!lut_hud_preview_used){
        lut_hud_preview_used=1;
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
        /* A stock start has no runtime selection at all: undo by strength 0. */
        if(lut_origin_selected>0&&lut_hud_restore_off){
            snprintf(lut_hud_restore_path,sizeof lut_hud_restore_path,
                "%s/looks/%s/table.d4lut",root,recipes[lut_origin_selected].key);
            lut_hud_restore_strength=lut_origin_strength;
            lut_hud_restore_off=0;
        }
    }
}
static void lut_hud_preview_tick(void) {
    if(!lut_hud_preview_due||now_ms()<lut_hud_preview_due)return;
    lut_hud_preview_due=0;
    if(!lut_live_panel()||!lut_mode||child||queue.commit_requested||queue.close_requested)return;
    if(lut_preview_shown!=NX_PREVIEW_ON)return;
    /* Skip a redundant fork+exec when a drawer toggle, group cancel, or clamped
     * dial press schedules a preview with the exact state already dispatched. */
    if(lut_hud_last_sent_valid&&lut_hud_last_sent_selected==selected&&
       (selected<=0||(lut_hud_last_sent_strength==lut_strength&&
                      !memcmp(&lut_hud_last_sent_tune,&lut_tune,sizeof lut_tune))))return;
    /* selected 0 is the stock look and is a real preview target: with the
     * preview running it must re-point the S2 path back to the stock
     * passthrough, otherwise the viewfinder keeps the previous look. */
    lut_hud_start_preview();
}
/* Fork the engine for a RAM-only hot preview (kind 6) or its undo (kind 7).
 * Neither path persists a choice: the card is written only by confirm_lut. */
static int lut_hud_spawn(int kind,char *const argv[]) {
    int pipefd[2];pid_t pid;
    if(child||!live)return 0;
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
    return 1;
}
static int lut_hud_start_preview(void) {
    char strength[4],v[NX_TUNE_FIELDS][8];
    char *argv[4+NX_TUNE_FIELDS]={0};
    if(!lut_live_panel()||!lut_mode)return 0;
    /* Card 0 is the stock look: re-point the S2 path at the stock passthrough
     * so the viewfinder returns to unfiltered colour, and only at the RAM
     * layer — the card records are the user's saved choice and stay put. */
    if(selected<=0){
        if(!lut_hud_spawn(6,(char *const[]){(char *)"preview-hot-off",NULL}))return 0;
        lut_hud_last_sent_valid=1;lut_hud_last_sent_selected=0;lut_hud_last_sent_strength=100;
        memset(&lut_hud_last_sent_tune,0,sizeof lut_hud_last_sent_tune);
        return 1;
    }
    snprintf(strength,sizeof strength,"%d",lut_strength);
    for(int i=0;i<NX_TUNE_FIELDS;i++)snprintf(v[i],sizeof v[i],"%d",lut_tune.value[i]);
    argv[0]=(char *)"preview-hot";argv[1]=recipes[selected].key;argv[2]=strength;
    for(int i=0;i<NX_TUNE_FIELDS;i++)argv[3+i]=v[i];
    if(!lut_hud_spawn(6,argv))return 0;
    lut_hud_last_sent_valid=1;lut_hud_last_sent_selected=selected;
    lut_hud_last_sent_strength=lut_strength;lut_hud_last_sent_tune=lut_tune;
    return 1;
}
static int lut_hud_start_restore(void) {
    char strength[4];
    if(!lut_hud_preview_used)return 0;
    if(lut_panel_preview){lut_hud_preview_used=0;return 0;}
    lut_hud_last_sent_valid=0;
    /* A session that started on the stock look undoes by asking the engine for
     * the same passthrough it used for card 0; a session that started on a
     * table (including a composed nx-tune-* directory) re-points that exact
     * path. Neither branch writes .state. */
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
    if(!lut_mode||!lut_live_panel()||!lut_hud_preview_used||lut_panel_preview)return;
    if(child&&busy_kind==6){
        lut_hud_restore_pending=1;
        fprintf(stderr,"LUT_HUD menu_restore deferred busy=6\n");
    }else if(!child){
        if(lut_hud_start_restore()){
            lut_hud_restore_pending=1;
            fprintf(stderr,"LUT_HUD menu_restore started\n");
        }else
            fprintf(stderr,"LUT_HUD menu_restore skipped engine=unavailable\n");
    }
}
static int mfw_action_allowed(const char *action) {
    const char *allowed[] = {"status", "network-info", "lut", "menu", "gallery",
        "disable-autostart", "enable-autostart", "nxmod-autostart-on", "nxmod-autostart-off",
        "nxmod-autostart-status", "close",
        "lenses","exposure","connection","settings", "preview", "debug", "back", "lens-cs-probe", "preview-toggle", "preview-enable", "preview-s2-enable", "preview-preference", "preview-probe-once", "preview-identity", "preview-monochrome", "preview-monochrome-timing", "preview-sync", "preview-stop", "preview-restore", "preview-status", "preview-diag-export", "preview-panel-configure",
        "hotspot-status","hotspot-toggle","hotspot-stop","hotspot-credentials","hotspot-band-2g","hotspot-band-5g","hotspot-band-5g-ht40","hotspot-probe-5g","telnet-status","telnet-toggle","telnet-password","telnet-disable",
        "remote-auth-on","remote-auth-off","remote-auth-key",
        "fw-mode-lock-on","fw-mode-lock-off","fw-animation-0","fw-animation-1","fw-animation-2",
        "fw-auto-iso-0","fw-auto-iso-6400","fw-auto-iso-max-6400","fw-auto-iso-max-12800","fw-auto-iso-max-25600","fw-auto-iso-max-3200","fw-mode-P","fw-mode-A","fw-mode-S","fw-mode-M"};    for (unsigned int i = 0; i < sizeof allowed / sizeof *allowed; i++)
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
static int start_mfw_action(const char *action) {
    int pipefd[2]; pid_t pid; char launcher[NXUI_PATH], runtime[NXUI_PATH], state_dir[NXUI_PATH];
    const char *service=mfw_control_root(runtime,state_dir);
    int readonly = !strcmp(action, "status") || !strcmp(action, "network-info") || !strcmp(action, "preview-status") ||
        !strcmp(action, "hotspot-status") || !strcmp(action, "hotspot-probe-5g") ||
        !strcmp(action, "telnet-status") || !strcmp(action, "lens-cs-probe");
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
        if(setenv("NX300M_MOD_ROOT",service,1)||setenv("NX_MOD_ROOT",service,1)||
           setenv("NX_FN_SERVICE_ROOT",service,1)||
           (*state_dir&&setenv("NX_STATE_DIR",state_dir,1)))_exit(126);
        execl("/bin/sh", "sh", launcher, action, (char *)0);
        _exit(127);
    }
    setpgid(pid, pid); close(pipefd[1]); fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    snprintf(mfw_fw_action,sizeof mfw_fw_action,"%s",!strncmp(action,"fw-",3)?action:"");
    snprintf(mfw_child_action,sizeof mfw_child_action,"%s",action);
    child_fd = pipefd[0]; child = pid; busy_kind = 5;
    mfw_child_preview = !strncmp(action, "preview-", 8);
    /* Driver load plus two daemon starts is the slowest control action; the
     * VM measurement of the real script is 24.7 s under TCG. Keep the 12 s
     * cap for the rest and bound wireless to 30 s. */
    mfw_child_wireless = !strncmp(action, "hotspot-", 8) || !strncmp(action, "telnet-", 7);
    mfw_child_readonly = readonly;
    mfw_cancel_started = 0;
    pipe_eof = child_timed_out = child_slow = output_len = 0; output[0] = 0; child_started = now_ms();
    if (mfw_child_preview) mfw_status_message(mfw_child_readonly ? "正在读取预览状态…" : mfw_preview == 5 ? "正在更新预览帧率…" : "正在更新预览，完成后返回取景…");
    else if (mfw_child_readonly)
        mfw_status_message(!strcmp(action, "status") ? "正在读取机身服务状态…" :
                           !strcmp(action, "hotspot-status") ? "正在读取热点状态…" :
                           !strcmp(action, "hotspot-probe-5g") ? "正在检测 5G 硬件能力…" :
                           !strcmp(action, "telnet-status") ? "正在读取 Telnet 状态…" :
                           !strcmp(action, "lens-cs-probe") ? "正在采集镜头与 CS 状态…" :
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
    if(!lut_panel_preview_requested||lut_panel_preview_worker||child||queue.commit_requested)return;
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
#include "nxui_feature_pages.h"
static int mfw_home(void) {
    return mfw_services&&!mfw_quick&&!mfw_preview&&!*mfw_status;
}
static void mfw_step(int delta,int wheel) {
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
    static const char *parent_row[]={NULL,"preview","debug","lenses","exposure",
        "settings","lens-select","connection","modules","lens-info"};
    if (index < -1 || index >= item_count) return;
    if(index>=0&&mfw_preview>=3&&feature_disabled[index])return;
    const char *action = index == -1 ? "back" : items[index].command;
    int backing=!strcmp(action,"back");
    const char *previous=backing?parent_row[mfw_preview]:NULL;
    if(child)return;
    if(feature_action(action))return;
    if(backing&&mfw_preview>=2){
        int parent=mfw_preview==6||mfw_preview==9?3:mfw_preview==2||mfw_preview==8?5:0;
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
    if (mfw_retired_child) {
        result = waitpid(mfw_retired_child, &code, WNOHANG);
        if (result == mfw_retired_child || (result < 0 && errno == ECHILD)) {
            fprintf(stderr, "MFW cancelled_child_reaped pid=%ld\n", (long)mfw_retired_child);
            mfw_retired_child = 0;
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
            close(child_fd); child_fd=-1; child=0;
            return;
        }
        if (busy_kind == 6 || busy_kind == 7) return;
        if ((busy_kind == 1 && lut_mode) || (busy_kind == 5 && mfw_child_preview)) {
            if (age > 12000 && !child_slow) {
                child_slow = 1;
                fprintf(stderr, "BACKEND waiting_for_control pid=%ld elapsed_ms=%lld\n", (long)child, age);
                message("切换仍在完成，可关闭面板返回取景");
            }
            return;
        }
        long long timeout = busy_kind == 5 && mfw_child_preview ? 20000 :
            (busy_kind == 5 && mfw_child_wireless ? 30000 : 12000);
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
    /* Credentials ride this pipe as HOTSPOT_CREDENTIALS / TELNET_CREDENTIALS
     * lines for on-screen display only. The log copy masks every password
     * value so service logs never contain a live credential. */
    {char log_output[sizeof output];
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
                const char *saved_line = strstr(output, "已追加保存到 logs/lens-cs-probe.log");
                const char *iq_line = strstr(output, "IQ shading=");
                const char *pp_line = strstr(output, "PP mode=");
                if (saved_line) {
                    const char *e = strchr(saved_line, '\n');
                    int len = e ? (int)(e - saved_line) : (int)strlen(saved_line);
                    if (iq_line) {
                        const char *ie = strchr(iq_line, '\n');
                        int ilen = ie ? (int)(ie - iq_line) : (int)strlen(iq_line);
                        if (pp_line) {
                            const char *pe = strchr(pp_line, '\n');
                            int plen = pe ? (int)(pe - pp_line) : (int)strlen(pp_line);
                            snprintf(summary, sizeof summary, "%.*s | %.*s | %.*s", len, saved_line, ilen, iq_line, plen, pp_line);
                        } else snprintf(summary, sizeof summary, "%.*s | %.*s", len, saved_line, ilen, iq_line);
                    } else snprintf(summary, sizeof summary, "%.*s", len, saved_line);
                } else snprintf(summary, sizeof summary, "%.*s", (int)sizeof summary - 1, output);
                summary[strcspn(summary, "\r\n")] = 0;
                message(summary);
            } else message("");
            /* A firmware control answered with read-back state: rebuild the
             * settings/exposure page from the fresh response, keeping the
             * result text visible. */
            if ((mfw_preview==4 || mfw_preview==5) && fw_result) {
                char keep[sizeof mfw_status];snprintf(keep,sizeof keep,"%s",mfw_status);
                feature_page(mfw_preview);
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
            /* Wireless pages are rebuilt from the state files the scripts
             * (hotspot.sh status/start/stop) rewrote, so a toggle or a bounded
             * status query updates rows, the password entry and the focus
             * instead of leaving the pre-toggle sampling on screen. */
            if (mfw_preview==7) {
                /* Keep the returned password only in RAM for the pairing card
                 * and Wi-Fi QR code while page 7 stays active and hotspot=on. */
                if(!strcmp(mfw_child_action,"hotspot-credentials")){
                    const char *cred=strstr(output,"HOTSPOT_CREDENTIALS ");
                    const char *pw_arg=cred?strstr(cred,"password="):NULL;
                    if(pw_arg){
                        const char *val=pw_arg+9;
                        size_t len=strcspn(val," \r\n");
                        if(len>=sizeof feature_hotspot_password)len=sizeof feature_hotspot_password-1;
                        memcpy(feature_hotspot_password,val,len);
                        feature_hotspot_password[len]=0;
                    }
                }
                char keep[sizeof mfw_status];snprintf(keep,sizeof keep,"%s",mfw_status);
                int keep_selected=mfw_selected;
                feature_page(7);
                snprintf(mfw_status,sizeof mfw_status,"%s",keep);
                if(item_count>0)mfw_selected=keep_selected>=0&&keep_selected<item_count?keep_selected:item_count-1;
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
            if (!strcmp(mfw_child_action,"preview-panel-configure")) {
                if(nx_ui_pref_write("lut-panel-preview","1\n")){
                    if(mfw_preview==5)feature_page(5);
                    message("已保存");
                }else message("预览设置未保存");
            } else if (mfw_child_preview && !mfw_child_readonly) {
                if(lut_mode){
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
        } else if (mfw_child_readonly) {
            mfw_status_message(mfw_cancel_started
                ? (queue.close_requested ? "读取已取消" : "读取超时 · 请重试")
                : "服务信息读取失败 · 请重试");
            if (mfw_preview==7) feature_page(7); /* keep rows honest even when the query fails */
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
            if (!strncmp(mfw_child_action,"nxmod-autostart-",16))
                message("未修改 · 菜单入口未就绪或保存失败");
            else
                message("服务操作失败 · 请查看面板日志");
            /* A failed toggle still rewrote state (stop_service recovery or
             * a persisted failed:<stage>): rebuild so the failure shows and
             * the start row is retryable. */
            if (mfw_preview==7) feature_page(7);
        }
    } else if (busy_kind == 6) {
        /* A hot preview is best-effort: a failure keeps the local preview and
         * the card state untouched, so it must not raise the submit banner.
         * The stock card runs the same debounce path but publishes a strength-0
         * passthrough, so its result is logged under its own name. */
        int hot_off=busy_recipe<=0;
        const char *tag=hot_off?"LUT_HUD_PREVIEW_HOT_OFF":"LUT_HUD_PREVIEW_HOT";
        /* Successful hot updates are browsing state, not commit evidence:
         * keep them in the bounded RAM log. A repeated identical failure
         * keeps the first full stderr record and only reports changes (new
         * recipe, recovery, or a power-of-two repeat count). */
        static int hot_fail_recipe=-2;
        static unsigned hot_fail_count;
        static long long hot_fail_at;
        long long hot_now=now_ms();
        if(success){
            nx_ui_log("%s ok elapsed_ms=%lld",tag,hot_now-child_started);
            if(hot_fail_count){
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
        lut_hud_preview_last=hot_now;
        if(lut_hud_restore_pending) {
            /* The shutter asked for the undo while this hot update still owned
             * the mailbox. Now that it is reaped, publish it and let the loop
             * exit on the next iteration. */
            lut_hud_restore_pending=0;
            if(lut_hud_start_restore())
                fprintf(stderr,"LUT_HUD shutter_restore started stage=after-hot\n");
            else
                fprintf(stderr,"LUT_HUD shutter_restore skipped stage=after-hot engine=unavailable\n");
        } else if(lut_hud_preview_again){lut_hud_preview_again=0;lut_hud_schedule_preview();}
        dirty=1;
    } else if (busy_kind == 7) {
        if(success)nx_ui_log("LUT_HUD_PREVIEW_RESTORE ok=1");
        else fprintf(stderr,"LUT_HUD_PREVIEW_RESTORE ok=0\n");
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
            /* The engine applied and persisted exactly this request; the
             * writeback credits the request, never the live edit buffer. */
            lut_draft_drop(lut_request_inflight.key);
            lut_baseline_load(request_index);
            lut_hud_preview_used=0;
            lut_origin_selected=request_index;lut_origin_strength=lut_request_inflight.strength;
            lut_origin_tune=lut_request_inflight.tune;
            lut_confirm_durable=1;
            lut_draft=lut_current_dirty();lut_submit_failed=0;lut_saved_config=1;dirty=1;
            /* A MENU leave scheduled during this task flushes the remaining
             * drafts first; only full success honors the exit target. */
            if(lut_leave_flush_after){
                if(lut_drafts_flush()){
                    lut_submit_failed=1;dirty=1;
                    fprintf(stderr,"LUT_LEAVE_FLUSH_FAILED remaining=%d target=%d\n",lut_look_draft_count,lut_leave_flush_after);
                    message("部分调整保存未确认 · 请重试或继续编辑");
                } else {
                    fprintf(stderr,"LUT_LEAVE_FLUSH_OK target=%d\n",lut_leave_flush_after);
                    if(lut_leave_flush_after==1){
                        if(lut_panel_preview_worker||(lut_carousel&&!panel_input.unmapped))queue.close_requested=1;
                        else quit=1;
                    }
                    else if(lut_leave_flush_after==2)mfw_return_requested=1;
                }
                lut_leave_flush_after=0;
            } else {
                if(lut_request_inflight.exit_after==1){
                    if(lut_panel_preview_worker||(lut_carousel&&!panel_input.unmapped))queue.close_requested=1;
                    else quit=1;
                }
                else if(lut_request_inflight.exit_after==2)mfw_return_requested=1;
            }
            lut_exit_after_save=0;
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
static void draw_mfw_home(void) {
    int activate=-1;
    struct nk_style_button saved=ctx->style.button;
    ctx->style.button.rounding=8;
    ctx->style.button.border=0;
    ctx->style.button.text_alignment=NK_TEXT_CENTERED;
    ctx->style.button.hover=nk_style_item_color(nk_rgb(48,54,62));
    if(nk_begin(ctx,"NXWA",nk_rect(0,0,(float)width,(float)height),NK_WINDOW_NO_SCROLLBAR)) {
        const float area=(float)width-32;
        nk_layout_space_begin(ctx,NK_STATIC,(float)height-18,12);
        lut_place(4,0,area-132,46);
        nk_label(ctx,"NX300M",NK_TEXT_LEFT);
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
                lut_place(cx,58,card,106);
                if(lut_button(label,i==mfw_selected)) {
                    mfw_selected=i;activate=i;
                }
                if(i==mfw_selected)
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
        const struct nk_user_font *font=ctx->style.font;
        const struct nk_user_font *small=panel_hint_font();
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
    if(activate>=0&&!queue.close_requested)activate_mfw_item(activate);
}
static void draw(void) {
    char line[320]; int i, start;
    struct nk_color accent = nk_rgb(88, 174, 255);
    if(lut_mode){draw_lut_panel();return;}
    if (mfw_services) {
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
    int open_connection = 0, open_settings = 0;
    char default_recipes[NXUI_PATH], default_engine[NXUI_PATH];
    const char *font_name = "SDIC_GP_US:pixelsize=28";
    const char *font_file = NULL;
    const char *font_metadata = NULL;
    XSetWindowAttributes attr; XFont *font; Atom wm_delete; int i, lockfd, render_count = 0;
    long long started, next_frame = 0, max_draw_ms = 0, process_started = now_ms(), zero_delay_wakes = 0;
    long long last_discrete_ms = 0;
    const char *delay_reason = "none";
    static const char *reason_names[] = {"none","child","apply_tick","preview_due","reference_press",
        "service_due","queue_due","lifetime","pending_frame","paint_due","reference_due","hud_preview_due","lut_prefetch_due","hud_idle","close"};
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
        else if (!strcmp(argv[i], "--settings")) open_settings = 1;
        else if (!strcmp(argv[i], "--dry-run")) { live = 0; explicit_dry_run = 1; }
        else if (!strcmp(argv[i], "--lut")) lut_mode = 1;
        else if (!strcmp(argv[i], "--mfw-services")) mfw_services = 1;
        else if (!strcmp(argv[i], "--mfw-quick-preview")) { mfw_services = 1; mfw_quick = 1; }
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
        else { fprintf(stderr, "Usage: nxui [--live|--dry-run] [--settings] [--root dir] [--recipes file] [--menu gui_file] [--engine file] [--arm-runner qemu] [--snapshot ppm] [--lifetime-ms n]\n"); return 2; }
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
        if(open_settings && (open_connection || mfw_quick || shot || explicit_dry_run)) {
            fprintf(stderr, "--settings cannot be combined with connection/quick/snapshot/dry-run\n"); return 2;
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
    if (lut_mode && !load_lut_choices(recipe_path)) count = 0;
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
        lut_full_catalog=lut_full_param_focus=0;
        lut_full_group_scroll=lut_full_list_scroll=0;lut_full_group_cursor=-1;
    }
    lut_carousel=lut_hud?nx_ui_pref_read_hud_theme():NX_HUD_THEME_CLASSIC;
    lut_panel_preview=lut_hud&&live&&nx_ui_pref_read_switch("lut-panel-preview",0);
    lut_panel_preview_requested=lut_panel_preview;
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
        DefaultColormap(display, screen), (unsigned)width, (unsigned)height);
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
        if(open_connection){feature_page(7);start_mfw_action("hotspot-status");}
        else if(open_settings){feature_page(5);}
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
    /* Prove the hidden image completed before exposing a window or taking
     * stock input. A submitted draw is not evidence the server finished it. */
    panel_stage("hidden-draw-fence-begin");
    XSync(display, False);
    panel_stage("hidden-draw-ready");
    first_draw_ready = now_ms();
    max_draw_ms = first_draw_ready-first_draw_started;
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
    /* The interactive LUT panel is now visible: arm the stock power timer for
     * the whole session. A preview-only or read-only run never arms. */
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
            if (event.type == MotionNotify) {
                if(lut_mode&&lut_reference_press){
                    int dx=event.xmotion.y-touch_x;
                    if(dx>=30||dx<=-30){lut_reference_press=lut_reference_original=0;lut_reference_dirty=dirty=1;}
                }
                if(lut_mode&&lut_edit&&nk_input_is_mouse_down(&ctx->input,NK_BUTTON_LEFT)) {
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
            int camera_navigation_key = mfw_services && (event.type == KeyPress || event.type == KeyRelease);
            if (event.type == KeyPress) {
                KeySym key = XLookupKeysym(&event.xkey, 0);
                if(((lut_mode&&live)||(mfw_services&&!mfw_readonly))&&!panel_input.unmapped&&!queue.close_requested)
                    service_power_touch();
                /* Samsung's main wheel uses multimedia keysyms; its events
                 * only affect this focused panel, never the stock camera UI. */
                if(lut_mode&&(lut_leave_dialog||lut_list_open||lut_toolbar_focus>=0||
                              (lut_hud&&(lut_hud_drawer||lut_hud_group_menu)))){lut_key(key);}
                else if (key == XK_Escape || key == XK_Menu) {
                    if(feature_popup_open && mfw_services) feature_popup_close();
                    else if (mfw_services && mfw_preview && !child) activate_mfw_item(-1);
                    else if(lut_mode)lut_request_leave(mfw_menu_root?2:1);
                    else close_choice();
                }
                else if (mfw_services) {
                    int left=key==XK_Left||key==XK_KP_Left, right=key==XK_Right||key==XK_KP_Right;
                    int up=key==XK_Up||key==XK_KP_Up, down=key==XK_Down||key==XK_KP_Down;
                    int ok=key==XK_Return||key==XK_KP_Enter;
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
                if(lut_mode)lut_key(event.xbutton.button==4?XF86XK_ScrollUp:XF86XK_ScrollDown);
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
                nk_input_motion(ctx, event.xbutton.x, event.xbutton.y);
            }
            /* 左右滑动手势：超阈值切换选中；release 移出控件避免被当成点击 */
            if (event.type == ButtonPress && !menu && !lut_hud && !lut_full_minimal && lut_mode && selected &&!lut_list_open&&!lut_leave_dialog&&
                event.xbutton.x >= 350 && event.xbutton.y >= 102 && event.xbutton.y < 454) {
                int field=(event.xbutton.y-102)/44;
                if(lut_field_supported(field)){lut_field=field;lut_edit=1;lut_category_focus=0;dirty=1;}
            }
            if(event.type==ButtonPress&&!lut_hud&&!lut_full_minimal&&lut_reference_sample&&lut_mode&&!lut_leave_dialog&&!child&&event.xbutton.button==1&&
               event.xbutton.x>=12&&event.xbutton.x<320&&event.xbutton.y>=108&&event.xbutton.y<288){
                lut_reference_press=1;lut_reference_pressed_at=now_ms();lut_edit=0;
                touch_x=event.xbutton.x;touch_active=1;
            }
            if(event.type==ButtonRelease&&lut_reference_press&&event.xbutton.button==1){
                int dx=event.xbutton.x-touch_x;
                if(dx>-30&&dx<30&&now_ms()-lut_reference_pressed_at<300)lut_reference_scene=(lut_reference_scene+1)%3;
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
        if (lut_mode && !panel_input.unmapped && (child || queue.commit_requested) && tick >= lut_apply_tick) {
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
            if(lut_mode&&lut_live_panel()&&lut_hud_preview_used&&!lut_panel_preview) {
                if(child&&busy_kind==6) {
                    /* A hot update owns the mailbox; undo it as soon as that
                     * bounded child finishes instead of racing its rename. */
                    if(!lut_hud_restore_pending){
                        lut_hud_restore_pending=1;
                        nx_ui_log("LUT_HUD shutter_restore deferred busy=6");
                    }
                } else if(!child) {
                    if(lut_hud_start_restore()) {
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
            if(!lut_hud_restore_pending&&(!child||busy_kind!=7)&&!lut_panel_preview_worker) break;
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
                    unsigned long long sync_started=trace_frames?nx_cpu_us():0;
                    XSync(display, False);
                    if(trace_frames)sync_us=(long long)(nx_cpu_us()-sync_started);
                    fprintf(stderr, "LUT_PAGE pid=%ld shown_ms=%lld elapsed_ms=%lld\n",
                        (long)getpid(), now_ms(), now_ms()-lut_page_requested);
                    lut_page_requested = 0;
                }
                if (xlib.surf->present_failed) queue.close_requested = 1;
                elapsed = now_ms() - draw_started;
                if(hud_was_moving||lut_hud_moving())lut_hud_draw_cost(elapsed);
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
        if (child) { delay = 100; delay_reason = "child"; }
        if (lut_panel_preview_worker&&!lut_panel_preview_ready&&delay>100)
            { delay=100; delay_reason="child"; }
        if(service_power_active && service_power_due()-tick<delay) {
            delay=service_power_due()-tick;delay_reason="panel_power";
        }
        if (lut_mode && !panel_input.unmapped && (child || queue.commit_requested) && lut_apply_tick > tick && lut_apply_tick-tick < delay)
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
        /* A hidden panel waiting for its backend cannot draw. Its stale frame
         * deadline must not turn the child wait into a zero-timeout spin. */
        if (!queue.close_requested||hud_closing) {
            if (pending && next_frame - tick < delay) { delay = next_frame - tick; delay_reason = "pending_frame"; }
            /* A paint needs both deadlines. Waking on the older frame
             * deadline while the hold is active would busy-loop in select. */
            long long paint_due = next_frame > lut_paint_hold ? next_frame : lut_paint_hold;
            if ((dirty||lut_hud_moving()) && paint_due > tick && paint_due - tick < delay)
                { delay = paint_due - tick; delay_reason = "paint_due"; }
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
            if (lut_mode && lut_hud_preview_due && lut_hud_preview_due - tick < delay)
                { delay = lut_hud_preview_due - tick; delay_reason = "hud_preview_due"; }
            /* The 16-slot prefetch cadence is also a real timer: a wheel burst
             * may end with no further X event. */
            if (lut_mode && lut_hud && lut_prefetch_due > tick && lut_prefetch_due - tick < delay)
                { delay = lut_prefetch_due - tick; delay_reason = "lut_prefetch_due"; }
            if(lut_mode&&lut_carousel&&lut_hud_can_idle()&&lut_hud_idle_due-tick<delay)
                { delay=lut_hud_idle_due-tick;delay_reason="hud_idle"; }
        }else if(!child&&!queue.commit_requested&&!lut_panel_preview_worker){
            delay=0;delay_reason="close";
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
            if (child_fd > highest) highest = child_fd;
            if (panel_input.ev_fd > highest) highest = panel_input.ev_fd;
            alarm(0);
            select(highest+1, &fds, NULL, NULL, &wait);
        }
        wakeups++;
    }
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
    nx_panel_input_restore_focus(&panel_input);
    nx_panel_input_drain_s1(&panel_input, request_s1_close);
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
    XCloseDisplay(display); close(lockfd); alarm(0);
    lut_panel_preview_shutdown();
    if(mfw_menu_after_exit[0]){
        char runtime[NXUI_PATH],state[NXUI_PATH];
        const char *service=mfw_control_root(runtime,state);
        if(service&&!setenv("NX300M_MOD_ROOT",service,1)){
            if(*state)setenv("NX_STATE_DIR",state,1);
            else unsetenv("NX_STATE_DIR");
            execl("/bin/sh","sh",mfw_menu_after_exit,(char *)0);
        }
        fprintf(stderr,"MFW menu handoff failed path=%s errno=%d\n",mfw_menu_after_exit,errno);
        return 1;
    }
    return 0;
}
