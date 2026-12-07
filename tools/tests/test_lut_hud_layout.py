"""Offline contracts for the experimental floating LUT HUD (v2).

These checks read the C sources and the preview wrapper. They never build,
never start a VM and never touch a card. The point is to pin the parts that a
screenshot cannot show: the strict layout preference fallback, the panel height
per drawer state, the text-only card strip, the key map, the "preview off means
zero submits" rule, and the three behaviour bugs fixed in v2.
"""

# 本文件位于 tools/tests/，同目录导入仍指向 tools/ 根；把两者都放进搜索路径，
# 这样 python -m unittest tools.tests.<name> 与直接执行脚本都能找到 host_shell 等模块。
import sys as _sys
from pathlib import Path as _Path
for _p in (_Path(__file__).resolve().parent, _Path(__file__).resolve().parents[1]):
    if str(_p) not in _sys.path:
        _sys.path.insert(0, str(_p))
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
METOL = ROOT / 'mod' / 'metol'
PREFS = METOL / 'nxui_prefs.h'
PAGES = METOL / 'nxui_feature_pages.h'
NXUI = METOL / 'nxui.c'
PANEL = METOL / 'nxui_lut_panel.h'
ENGINE = METOL / 'lut_engine.c'
PREVIEW = ROOT / 'mod' / 'deployment' / 'mfw' / 'smartfilter-live-preview.sh'


def text(path):
    with path.open('r', encoding='utf-8', newline='') as source:
        return source.read()


def block(body, opener, closer='\n}'):
    start = body.index(opener)
    return body[start:body.index(closer, start)]


class LayoutPreference(unittest.TestCase):
    def test_reader_is_strict_and_defaults_to_classic(self):
        reader = block(text(PREFS), 'static int nx_ui_pref_read_layout(void)')
        self.assertIn('O_NOFOLLOW', reader)
        self.assertIn('O_CLOEXEC', reader)
        self.assertIn('__lxstat64', reader)
        self.assertIn('__fxstat64', reader)
        self.assertIn('S_ISREG(path_stat.st_mode)', reader)
        self.assertIn('S_ISREG(fd_stat.st_mode)', reader)
        self.assertRegex(reader, r"used==2&&bytes\[0\]=='1'&&bytes\[1\]=='\\n'")
        self.assertEqual(reader.count('return 1;'), 1)
        self.assertIn('.state/lut-hud-layout', reader)

    def test_writer_reuses_the_shared_atomic_helper(self):
        pages = text(PAGES)
        self.assertIn('nx_ui_pref_write("lut-hud-layout",text)', pages)
        self.assertNotIn('lut-hud-layout.ui-next', pages)

    def test_settings_row_and_action(self):
        pages = text(PAGES)
        self.assertIn('LUT 界面布局', pages)
        self.assertIn('feature_popup_add("悬浮","lut-hud-layout-1")', pages)
        self.assertIn('feature_popup_add("全屏","lut-hud-layout-0")', pages)
        self.assertIn('if(!strcmp(action,"lut-hud-layout"))', pages)
        self.assertIn('截图模式不保存设置', pages)
        self.assertIn('保存失败 · 请重试', pages)
        self.assertLess(pages.index('LUT 取景帧率'), pages.index('LUT 界面布局'))


class PanelGeometry(unittest.TestCase):
    def test_heights_are_carousel_drawer_peek_and_badge(self):
        resize = block(text(NXUI), 'static void resize_panel(void) {')
        self.assertIn('lut_hud_drawer || lut_hud_group_menu ? NX_HUD_TUNE_H', resize)
        self.assertIn('lut_hud_compact ? NX_HUD_BADGE_H : lut_hud_strip_height()', resize)
        self.assertIn('if(lut_hud_peek)hud_height=NX_HUD_PEEK_H;', resize)
        self.assertIn('mfw_quick ? (DisplayWidth(display,screen)-height)/2 : 0', resize)
        self.assertIn('?480', resize)

    def test_initial_height_matches_the_sampled_layout(self):
        body = text(NXUI)
        self.assertIn('lut_hud=nx_ui_pref_read_layout();lut_hud_drawer=0;', body)
        self.assertIn('(lut_mode ? (lut_hud ? lut_hud_strip_height() : 480) : 216)', body)

    def test_tune_state_grows_upward_from_the_strip_height(self):
        panel = text(PANEL)
        body = text(NXUI)
        self.assertIn('#define NX_HUD_H 224', body)
        self.assertIn('#define NX_CAROUSEL_H 240', body)
        self.assertIn('#define NX_HUD_SLIM_H 160', body)
        self.assertIn('#define NX_HUD_PEEK_H 58', body)
        self.assertIn('#define NX_HUD_BADGE_H 86', body)
        self.assertIn('#define NX_HUD_TUNE_H 344', body)
        self.assertIn('const float rows_y=50.0f,row_h=56.0f;', panel)
        self.assertIn('lut_hud_place(edge+cell*(cell_w+8),(float)height-52,cell_w,52);', panel)

    def test_hud_strips_window_padding(self):
        # The window padding used to shrink the usable width to 776 px and clip
        # the last button. The HUD must zero both paddings and restore them.
        panel = text(PANEL)
        self.assertIn('ctx->style.window.padding=nk_vec2(0,0);', panel)
        self.assertIn('ctx->style.window.group_padding=nk_vec2(0,0);', panel)
        self.assertIn('ctx->style.window.padding=saved_padding;', panel)
        self.assertIn('ctx->style.window.group_padding=saved_group_padding;', panel)


class TextOnlyCards(unittest.TestCase):
    def test_no_thumbnail_sampling(self):
        panel = text(PANEL)
        hud = panel[panel.index('static void lut_hud_card('):panel.index('static void draw_lut_panel')]
        self.assertNotIn('lut_hud_thumb', hud)
        self.assertNotIn('NX_HUD_THUMB', panel)
        self.assertNotIn('nx_reference_rgb', hud)

    def test_carousel_clips_neighbours_and_fits_names(self):
        panel = text(PANEL)
        cards = block(panel, 'static void lut_hud_draw_cards(')
        self.assertIn('nk_push_scissor(canvas,s<0?left_lane:right_lane);', cards)
        self.assertIn('nk_push_scissor(canvas,clip);', cards)
        card = block(panel, 'static void lut_hud_slim_card(')
        self.assertIn('lut_label_fit(name->fitted,sizeof name->fitted,budget,label_font);', card)
        self.assertIn('primary?title:regular', card)

    def test_hud_preview_child_does_not_cover_panel(self):
        draw = block(text(PANEL), 'static void draw_lut_hud(void) {')
        self.assertIn('queue.commit_requested||(child&&busy_kind!=6&&busy_kind!=7)', draw)
        self.assertNotIn('if(child||queue.commit_requested){', draw)

    def test_center_card_is_drawn_after_touch_selection_and_neighbour_animation(self):
        panel = text(PANEL)
        cards = block(panel, 'static void lut_hud_draw_cards(')
        center = cards.index('lut_hud_card(canvas,lut_hud_cards[position],0.0f,opacity,position,')
        self.assertLess(cards.index('lut_hud_step(side);'), center)
        self.assertLess(cards.rindex('nk_push_scissor(canvas,s<0?left_lane:right_lane);'), center)

    def test_classic_touch_zones_disabled_in_hud_and_swipe_routes_to_hud(self):
        body = text(NXUI)
        self.assertIn('!lut_hud && lut_mode && selected', body)
        self.assertIn('!lut_hud&&lut_mode&&!lut_leave_dialog', body)
        self.assertIn('if(lut_carousel)lut_hud_step(dx<0?step:-step);', body)
        self.assertIn('if(lut_hud)lut_hud_step(dx<0?1:-1);', body)
        panel = text(PANEL)
        split = block(panel, 'static void lut_hud_split_name(')
        self.assertIn('((unsigned char)src[next]&0xc0)==0x80', split)
        self.assertIn('nx_preview_label(lut_preview_shown)', panel)

    def test_card_strip_starts_with_the_stock_card(self):
        panel = text(PANEL)
        build = block(panel, 'static void lut_hud_build_cards(void) {')
        # lut_filtered only holds index >= 1, so the strip needs its own list
        # that also carries the off card; otherwise 原厂关 is unreachable.
        self.assertIn('lut_hud_cards[lut_hud_count++]=0;', build)
        self.assertIn('lut_hud_cards[lut_hud_count++]=lut_filtered[i];', build)
        step = block(panel, 'static void lut_hud_step(int delta) {')
        self.assertIn('lut_hud_build_cards();', step)
        self.assertIn('lut_hud_cards[next]', step)
        draw = block(panel, 'static void lut_hud_draw_cards(')
        self.assertRegex(draw, r'if\(\w+<0\|\|\w+>=lut_hud_count\)continue;')
        self.assertIn('lut_hud_cards[position]', draw)

    def test_off_card_never_offers_the_tune_pill(self):
        self.assertIn('if(selected>0&&lut_in_group(selected))', text(PANEL))

    def test_preview_children_do_not_block_navigation(self):
        # A RAM-only preview child (kind 6/7) owns no card state. Blocking the
        # whole HUD key map on `child` dropped every left/right tap while the
        # viewfinder was updating, so the strip stopped following the user.
        panel = text(PANEL)
        start = panel.index('    if(lut_hud){\n')
        keymap = panel[start:panel.index('if(key==XF86XK_HomePage&&!lut_leave_dialog&&!child){lut_toggle_view();return;}')]
        self.assertNotIn('if(child||queue.commit_requested)', keymap)
        self.assertIn('child&&busy_kind!=6&&busy_kind!=7', keymap)
        step = block(panel, 'static void lut_hud_step(int delta) {')
        self.assertIn('child&&busy_kind!=6&&busy_kind!=7', step)
        adjust = block(panel, 'static void lut_adjust(int delta) {')
        self.assertIn('child&&busy_kind!=6&&busy_kind!=7', adjust)
        choose = block(text(NXUI), 'static void choose(int index) {')
        self.assertIn('(child && busy_kind != 6 && busy_kind != 7)', choose)

    def test_off_card_still_draws_the_active_frame(self):
        panel = text(PANEL)
        for variant, radius in (('wide', 14), ('slim', 12)):
            card = block(panel, f'static void lut_hud_{variant}_card(')
            self.assertIn(f'nk_stroke_rect(canvas,rect,{radius},2,lut_hud_fade(hud_accent,alpha));', card)
        self.assertIn('nx_cpu_render(window,nk_rgba(0,0,0,0),lut_carousel);', panel)

    def test_engine_look_write_includes_newline(self):
        body = text(ENGINE)
        hot = body[body.index('static int preview_hot('):body.index('\nstatic int preview_hot_off')]
        off = body[body.index('static int preview_hot_off(void)'):body.index('\n/* Undo a transient')]
        self.assertIn('"%s\\n"', hot)
        self.assertIn('"off\\n"', off)


class KeyMap(unittest.TestCase):
    def test_hud_branch_precedes_the_classic_key_map(self):
        panel = text(PANEL)
        hud = panel.index('if(lut_hud){')
        classic = panel.index('if(key==XF86XK_HomePage&&!lut_leave_dialog&&!child){lut_toggle_view();return;}')
        self.assertLess(hud, classic)
        branch = panel[hud:classic]
        for call in ('lut_hud_toggle_drawer()', 'lut_hud_group_menu=1', 'lut_hud_group(1)',
                     'lut_hud_step(right?1:-1)', 'lut_adjust(right?1:-1)', 'confirm_lut(1)'):
            self.assertIn(call, branch)

    def test_custom_key_resets_in_tune_and_toggles_preview_on_cards(self):
        panel = text(PANEL)
        branch = panel[panel.index('    if(lut_hud){'):panel.index(
            'if(key==XF86XK_HomePage&&!lut_leave_dialog&&!child){lut_toggle_view();return;}')]
        # CUSTOM (XK_KP_Delete) has one meaning per state.
        self.assertEqual(branch.count('XK_KP_Delete'), 2)
        tune = branch[branch.index('if(lut_hud_drawer){'):branch.index('if(up){lut_hud_group_menu=1;')]
        self.assertIn('if(key==XK_KP_Delete)lut_hud_reset_tune();', tune)
        self.assertIn('lut_hud_value_changed();', tune)
        reset = block(panel, 'static void lut_hud_reset_tune(void) {')
        self.assertIn('memset(&lut_tune,0,sizeof lut_tune);', reset)
        self.assertIn('lut_strength=100;', reset)
        self.assertIn('lut_hud_value_changed();', reset)
        cards = branch[branch.index('if(up){lut_hud_group_menu=1;'):]
        self.assertIn('if(key==XK_KP_Delete)lut_toolbar_activate(1);', cards)

    def test_menu_key_mirrors_the_footer_in_both_states(self):
        panel = text(PANEL)
        branch = panel[panel.index('    if(lut_hud){'):panel.index(
            'if(key==XF86XK_HomePage&&!lut_leave_dialog&&!child){lut_toggle_view();return;}')]
        menu = branch[branch.index('if(key==XK_Menu||key==XK_Escape){'):]
        # Tune state collapses to the card strip; only the strip exits.
        self.assertIn('if(lut_hud_drawer)lut_hud_toggle_drawer();', menu)
        self.assertIn('else lut_request_leave(mfw_menu_root?2:1);', menu)

    def test_tune_tracks_carry_a_colour_ramp(self):
        panel = text(PANEL)
        for label, comment in (('色调', 'green - magenta'), ('色温', 'amber - blue'),
                               ('饱和度', 'grey - saturated red')):
            self.assertIn(label, panel)
        self.assertIn('static int track_hue_band(int field,struct nk_command_buffer *canvas,struct nk_rect track) {', panel)
        # The carousel's multi-colour rect only blends alpha vertically.
        self.assertNotIn('nk_fill_rect_multi_color(', block(panel,'static int track_hue_band('))
        self.assertIn('w*0.25f,12),0,left)', panel)
        self.assertIn('if(track_hue_band(field,canvas,track)){', panel)
        # Brightness/contrast/shadow/highlight keep the neutral rail.
        self.assertIn('}else nk_fill_rect(canvas,nk_rect(track.x,track.y+12,track.w,4),2,nk_rgb(69,75,84));', panel)

    def test_vertical_walk_reaches_fields_on_the_second_page(self):
        panel = text(PANEL)
        branch = panel[panel.index('    if(lut_hud){'):panel.index(
            'if(key==XF86XK_HomePage&&!lut_leave_dialog&&!child){lut_toggle_view();return;}')]
        walk = branch[branch.index('if(up||down){int step=up?7:1;'):
                      branch.index('if(left||right){lut_adjust')]
        # ±1 modulo 8 reaches every field, so rows 5-8 need no tab switch.
        self.assertIn('%8', walk)
        self.assertIn('lut_field_supported(lut_field)', walk)

    def test_touch_card_selection_is_local(self):
        cards = block(text(PANEL), 'static void lut_hud_draw_cards(')
        self.assertIn('lut_hud_step(side);', cards)
        self.assertNotIn('confirm_lut', cards)


class PreviewOffMeansNoSubmit(unittest.TestCase):
    def test_schedule_requires_a_running_preview(self):
        schedule = block(text(NXUI), 'static void lut_hud_schedule_preview(void) {')
        self.assertIn('lut_preview_shown!=NX_PREVIEW_ON', schedule)
        self.assertNotIn('lut_hud_start_preview()', schedule)

    def test_tick_is_the_only_spawn_site(self):
        body = text(NXUI)
        tick = block(body, 'static void lut_hud_preview_tick(void) {')
        self.assertIn('lut_preview_shown!=NX_PREVIEW_ON', tick)
        self.assertEqual(tick.count('lut_hud_start_preview();'), 1)
        self.assertIn('now_ms()+150', body)

    def test_hud_edits_never_write_the_card(self):
        panel = text(PANEL)
        for call in ('lut_hud_step', 'lut_hud_value_changed'):
            local = block(panel, f'static void {call}(')
            for forbidden in ('nx_tune_cache', 'nx_tune_save', 'nx_ui_pref_write', 'confirm_lut'):
                self.assertNotIn(forbidden, local, f'{call} must stay local')

    def test_preview_hot_uses_ram_only(self):
        body = text(ENGINE)
        hot = body[body.index('static int preview_hot('):body.index('\nstatic int preview_hot_off')]
        self.assertIn('#define NX_HUD_RAM_TABLE "/var/run/nx300m-lut-preview-table.d4lut"', body)
        self.assertIn('#define NX_HUD_RAM_LOOK "/var/run/nx300m-lut-preview-look"', body)
        self.assertIn('NX_HUD_RAM_TABLE', hot)
        self.assertIn('O_NOFOLLOW', hot)
        self.assertIn('sync-ram', hot)
        for forbidden in ('nx_tune_cache(', 'nx_tune_save(', 'nx_lut_persist_selection',
                          'nx_lut_stage_with_strength'):
            self.assertNotIn(forbidden, hot)


class StockCardPreviewSwitch(unittest.TestCase):
    """Bug 1: with the preview running, card 0 must return to stock colour."""

    def test_tick_no_longer_rejects_card_zero(self):
        tick = block(text(NXUI), 'static void lut_hud_preview_tick(void) {')
        self.assertNotIn('!selected||selected<=0', tick)

    def test_stock_card_publishes_the_off_command(self):
        spawn = block(text(NXUI), 'static int lut_hud_start_preview(void) {')
        self.assertIn('if(selected<=0)', spawn)
        self.assertIn('preview-hot-off', spawn)

    def test_engine_off_command_publishes_identity_at_full_strength(self):
        body = text(ENGINE)
        off = body[body.index('static int preview_hot_off(void)'):body.index('\n/* Undo a transient')]
        self.assertIn('NX_HUD_RAM_TABLE', off)
        self.assertIn('sync-ram', off)
        # strength 100 with an identity table: the resident keeps
        # refresh_goal()==1, so the S2 topology is not torn down and the
        # 1.7 s stop window never opens.
        self.assertRegex(off, r'NX_HUD_RAM_TABLE,\s*100\)')
        for forbidden in ('nx_tune_cache(', 'nx_tune_save(', 'nx_lut_persist_selection'):
            self.assertNotIn(forbidden, off)
        self.assertIn('if(!strcmp(argv[1],"preview-hot-off"))', body)

    def test_identity_table_matches_the_d4lut_layout(self):
        off = block(text(ENGINE), 'static void nx_build_identity_d4lut(', '\n/* Undo a transient')
        # 3 channels x (729 grid samples + 1 pad word), 10-bit values.
        self.assertIn('uint16_t identity[2190]', off)
        self.assertIn('channel*730', off)
        self.assertIn('sample*1023u/8u', off)


class RestoreTarget(unittest.TestCase):
    """Bug 2: the undo target must be the pre-session runtime state."""

    def test_target_comes_from_the_runtime_selection(self):
        body = text(NXUI)
        schedule = body[body.index('static void lut_hud_schedule_preview(void) {'):
                        body.index('\nstatic void lut_hud_preview_tick(void) {')]
        self.assertIn('lut_hud_read_runtime(', schedule)
        self.assertIn('lut_hud_restore_off', schedule)
        self.assertNotIn('lut_origin_selected>0?recipes[lut_origin_selected].key:recipes[selected].key',
                         schedule)

    def test_stock_start_undoes_to_stock(self):
        restore = block(text(NXUI), 'static int lut_hud_start_restore(void) {')
        self.assertIn('lut_hud_restore_off', restore)
        self.assertIn('preview-hot-off', restore)

    def test_runtime_reader_is_strict(self):
        body = text(NXUI)
        reader = block(body, 'static int lut_hud_read_runtime_ex(')
        self.assertIn('fopen("/var/run/nx300m-lut-selection","r")', reader)
        self.assertIn('parsed>100', reader)
        self.assertIn('length>=size', reader)
        wrapper = block(body, 'static int lut_hud_read_runtime(')
        self.assertIn('lut_hud_read_runtime_ex(', wrapper)

    def test_menu_return_restores_hot_preview(self):
        body = text(NXUI)
        panel = text(PANEL)
        helper = block(body, 'static void lut_hud_request_menu_restore(void) {')
        self.assertIn('busy_kind==6', helper)
        self.assertIn('lut_hud_restore_pending=1', helper)
        self.assertIn('lut_hud_start_restore()', helper)
        self.assertIn('!lut_hud_restore_pending', body)
        self.assertIn('lut_hud_request_menu_restore();',
                      block(panel, 'static void lut_request_leave(int target) {'))
        self.assertIn('lut_hud_request_menu_restore();',
                      block(panel, 'static void lut_leave_pick(int option) {'))

    def test_engine_restore_accepts_composed_directories(self):
        body = text(ENGINE)
        restore = body[body.index('static int preview_hot_restore(const char *path'):
                       body.index('\nstatic int action(int argc')]
        # The whitelist must allow looks/nx-tune-<id>/table.d4lut, not only a
        # single path component, while still rejecting traversal.
        self.assertIn("strchr(component,'/')", restore)
        self.assertIn('slash-component>63', restore)
        # The component must be followed by exactly the table file: "/../" or
        # "//" cannot slip through because strchr() stops at the first slash.
        self.assertIn('strcmp(slash,"/table.d4lut")', restore)
        self.assertIn('sync', restore)


class ShutterRestore(unittest.TestCase):
    """Bug 3: a half-pressed shutter must undo the transient preview."""

    def test_close_path_restores_before_breaking_out(self):
        body = text(NXUI)
        start = body.index('if (queue.close_requested && !queue.commit_requested && !hud_closing) {')
        end = body.index('if (!child && (!queue.close_requested || queue.commit_requested)', start)
        close = body[start:end]
        self.assertIn('lut_hud_preview_used', close)
        self.assertIn('lut_hud_start_restore()', close)
        self.assertIn('lut_hud_restore_pending', close)

    def test_deferred_restore_runs_after_the_hot_child(self):
        body = text(NXUI)
        hot = body[body.index('} else if (busy_kind == 6) {'):
                   body.index('} else if (busy_kind == 7) {')]
        self.assertIn('lut_hud_restore_pending', hot)
        self.assertIn('lut_hud_start_restore()', hot)

    def test_restore_child_cannot_wedge_the_exit(self):
        body = text(NXUI)
        guard = block(body, 'if (busy_kind == 7 && age > 8000) {')
        self.assertIn('lut_hud_restore_pending=0', guard)
        self.assertIn('abandoned', guard)


class PreviewWrapperSyncRam(unittest.TestCase):
    def test_sync_ram_is_whitelisted_and_guarded(self):
        body = text(PREVIEW)
        whitelist = [line for line in body.splitlines()
                     if 'enable-s2|enable-s2-stock' in line and 'sync' in line]
        self.assertEqual(len(whitelist), 1)
        self.assertIn('|sync-ram|', whitelist[0])
        start = body.index('    sync-ram)')
        block_text = body[start:body.index('esac', start)]
        for expected in ('nx300m-lut-preview-table.d4lut', 'nx300m-lut-preview-look',
                         '4380', "stat -c '%u:%s'"):
            self.assertIn(expected, block_text)
        # sync-ram now hands the loader the /var/run table directly instead of
        # copying it, so the copy branch must be the non-sync-ram one.
        self.assertIn('table_path=$table', body)
        self.assertIn('table_path=$job/table.d4lut', body)
        self.assertNotIn('table_root=/var/run', body)

    def test_sync_ram_cannot_skip_the_backend_gate(self):
        body = text(PREVIEW)
        gate = body.index('if [ "$command" = sync ] || [ "$command" = sync-ram ]')
        self.assertIn("continuous S2 is not enabled", body[gate:gate + 400])

    def test_script_is_posix_lf(self):
        raw = PREVIEW.read_bytes()
        self.assertNotIn(b'\r\n', raw)
        body = raw.decode('utf-8')
        self.assertNotIn('[[', body)
        self.assertNotIn('\nlocal ', body)


class HudSourceHygiene(unittest.TestCase):
    def test_hud_block_has_no_unconditional_allocations(self):
        panel = text(PANEL)
        hud = panel[panel.index('static void draw_lut_hud(void) {'):
                    panel.index('static void draw_lut_panel(void) {')]
        for forbidden in ('malloc(', 'calloc(', 'system('):
            self.assertNotIn(forbidden, hud)

    def test_first_visible_frame_is_not_an_incremental_diff(self):
        # The surface that panel_show() blits holds the previous session's
        # content. Keeping image_valid set makes the next render diff against
        # it and upload only changed boxes, which left the action row blank on
        # the early narrow strips. Both the show path and resize must force a
        # full frame.
        body = text(NXUI)
        show = block(body, 'static int panel_show(void) {')
        self.assertIn('xlib.surf->image_valid = 0;', show)
        self.assertIn('xlib.surf->force_full = 1;', show)
        resize = block(body, 'static void resize_panel(void) {')
        self.assertIn('xlib.surf->force_full=1;', resize)

    def test_button_text_box_is_not_eaten_by_rounding(self):
        # Nuklear computes the label box as h - 2*(padding + border + rounding).
        # A 24 px button with rounding 6 left 8 px for a 37 px face and pushed
        # the centred label out of the strip, so every action label drew blank
        # while its background still showed. The HUD paints its own rounded
        # frames, so the widget inset has to stay zero.
        hud = text(PANEL)
        start = hud.index('static void draw_lut_hud(void) {')
        style = hud[start:hud.index('const float edge=', start)]
        self.assertIn('ctx->style.button.rounding=0;', style)
        self.assertIn('ctx->style.button.padding=nk_vec2(4,1);', style)
        self.assertIn('nk_style_set_font(ctx,hint_font);', style)
        # The face is restored with the other HUD-scoped styles.
        self.assertIn('nk_style_set_font(ctx,saved_font);', hud)
        self.assertNotIn('ctx->style.button.rounding=6;', style)

    def test_menu_routes_through_lut_key_when_drawer_or_group_open(self):
        body = text(NXUI)
        self.assertIn('lut_hud&&(lut_hud_drawer||lut_hud_group_menu)', body)

    def test_ui_symbols_in_font_charset(self):
        import re
        charset_file = ROOT / 'outputs/metol/mfw-font.charset'
        if not charset_file.exists():
            self.skipTest('mfw-font.charset not built yet')
        self.assertTrue(charset_file.read_text(encoding='utf-8').startswith('NX_FONT_CHARSET_V1 '))
        # Verified via FreeType FT_Get_Char_Index against SDIC_GP_US_20120720.ttf:
        # U+2713/2714 checkmarks and U+25C4/25BA pointers map to glyph 0 (.notdef).
        # Use ◀▶ (U+25C0/U+25B6), ▲▼, ★☆, ●○, ‹›, −, …, · which all have glyphs.
        for source_name in ('nxui.c', 'nxui_lut_panel.h', 'nxui_feature_draw.h', 'nxui_feature_wireless.h'):
            literals = '\n'.join(re.findall(r'"([^"\\]*(?:\\.[^"\\]*)*)"', text(METOL / source_name)))
            for forbidden in ('✓', '✔', '◄', '►'):
                self.assertNotIn(forbidden, literals, f'{source_name} string contains missing-glyph symbol: {forbidden}')


if __name__ == '__main__':
    unittest.main()
