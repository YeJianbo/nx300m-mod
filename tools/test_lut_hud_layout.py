"""Offline contracts for the experimental floating LUT HUD (v2).

These checks read the C sources and the preview wrapper. They never build,
never start a VM and never touch a card. The point is to pin the parts that a
screenshot cannot show: the strict layout preference fallback, the panel height
per drawer state, the text-only card strip, the key map, the "preview off means
zero submits" rule, and the three behaviour bugs fixed in v2.
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
METOL = ROOT / 'mod' / 'metol'
PREFS = METOL / 'nxui_prefs.h'
PAGES = METOL / 'nxui_feature_pages.h'
NXUI = METOL / 'nxui.c'
PANEL = METOL / 'nxui_lut_panel.h'
ENGINE = METOL / 'lut_engine.c'
PREVIEW = ROOT / 'mod' / 'deployment' / 'mfw' / 'smartfilter-live-preview.sh'


def text(path):
    return path.read_text(encoding='utf-8', newline='')


def block(body, opener, closer='\n}'):
    start = body.index(opener)
    return body[start:body.index(closer, start)]


class LayoutPreference(unittest.TestCase):
    def test_reader_is_strict_and_defaults_to_classic(self):
        reader = block(text(PREFS), 'static int nx_ui_pref_read_layout(void)',
                       'static int nx_ui_pref_write(')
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
        self.assertIn('悬浮横向卡片（实验）', pages)
        self.assertIn('经典全屏', pages)
        self.assertIn('if(!strcmp(action,"lut-hud-layout"))', pages)
        self.assertIn('截图模式不保存设置', pages)
        self.assertIn('保存失败 · 请重试', pages)
        self.assertLess(pages.index('LUT 取景帧率'), pages.index('LUT 界面布局'))


class PanelGeometry(unittest.TestCase):
    def test_heights_are_108_and_168(self):
        resize = block(text(NXUI), 'static void resize_panel(void) {')
        self.assertIn('lut_hud ? (lut_hud_drawer ? 168 : 108) : 480', resize)
        self.assertIn('mfw_quick ? (DisplayWidth(display,screen)-height)/2 : 0', resize)
        self.assertIn('?480', resize)

    def test_initial_height_matches_the_sampled_layout(self):
        body = text(NXUI)
        self.assertIn('lut_hud=nx_ui_pref_read_layout();lut_hud_drawer=0;', body)
        self.assertIn('(lut_mode ? (lut_hud ? 108 : 480) : 216)', body)

    def test_drawer_opens_above_the_unchanged_strip(self):
        panel = text(PANEL)
        self.assertIn('float top=lut_hud_drawer?60.0f:0.0f;', panel)
        self.assertIn('float cx=edge+slot*(NX_HUD_CARD_W+card_gap),cy=top+30;', panel)
        self.assertIn('(float)width,60)),0,nk_rgb(30,33,39)', panel)
        # The drawer fields share the padded [8,792] band, not [0,800].
        self.assertIn('float field_w=((right-edge)-7*field_gap)/8;', panel)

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
        hud = panel[panel.index('text-only card HUD'):panel.index('static void draw_lut_panel')]
        self.assertNotIn('lut_hud_thumb', hud)
        self.assertNotIn('NX_HUD_THUMB', panel)
        self.assertNotIn('nx_reference_rgb', hud)

    def test_five_cards_fit_the_window(self):
        panel = text(PANEL)
        self.assertIn('#define NX_HUD_CARDS 5', panel)
        self.assertIn('#define NX_HUD_CARD_W 152', panel)
        self.assertIn('#define NX_HUD_CARD_H 42', panel)
        self.assertIn('#define NX_HUD_EDGE 8', panel)
        # 5*152 + 4*6 + 2*8 = 800 exactly.
        self.assertIn('float card_gap=6;', panel)

    def test_scroll_window_matches_five_cards(self):
        follow = block(text(PANEL), 'static void lut_hud_follow(void) {')
        self.assertIn('position>=lut_hud_scroll+NX_HUD_CARDS', follow)
        self.assertIn('position-(NX_HUD_CARDS-1)', follow)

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
        draw = block(panel, 'static void draw_lut_hud(void) {')
        self.assertIn('lut_hud_cards[lut_hud_scroll+slot]', draw)
        self.assertNotIn('index=lut_filtered[lut_hud_scroll+slot]', draw)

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
        self.assertIn('nk_stroke_rect(canvas,card,5,active?3:1', panel)
        self.assertIn('active?nk_rgb(255,150,40)', panel)


class KeyMap(unittest.TestCase):
    def test_hud_branch_precedes_the_classic_key_map(self):
        panel = text(PANEL)
        hud = panel.index('if(lut_hud){')
        classic = panel.index('if(key==XF86XK_HomePage&&!lut_leave_dialog&&!child){lut_toggle_view();return;}')
        self.assertLess(hud, classic)
        branch = panel[hud:classic]
        for call in ('lut_hud_toggle_drawer()', 'lut_hud_group(-1)', 'lut_hud_group(1)',
                     'lut_hud_step(right?1:-1)', 'lut_adjust(right?1:-1)', 'confirm_lut(1)'):
            self.assertIn(call, branch)

    def test_touch_card_selection_is_local(self):
        panel = text(PANEL)
        start = panel.index('int active=selected==index;')
        end = panel.index('if(!total)', start)
        self.assertIn('if(index!=selected)choose(index);', panel[start:end])
        self.assertNotIn('confirm_lut', panel[start:end])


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

    def test_engine_off_command_publishes_strength_zero(self):
        body = text(ENGINE)
        off = body[body.index('static int preview_hot_off(void)'):body.index('\n/* Undo a transient')]
        self.assertIn('NX_HUD_RAM_TABLE', off)
        self.assertIn('sync-ram', off)
        # strength 0 is what makes the camera-side node skip its table
        self.assertRegex(off, r'NX_HUD_RAM_TABLE,\s*0\)')
        for forbidden in ('nx_tune_cache(', 'nx_tune_save(', 'nx_lut_persist_selection'):
            self.assertNotIn(forbidden, off)
        self.assertIn('if(!strcmp(argv[1],"preview-hot-off"))', body)

    def test_identity_table_matches_the_d4lut_layout(self):
        off = block(text(ENGINE), 'static int preview_hot_off(void)', '\n/* Undo a transient')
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
        reader = block(text(NXUI), 'static int lut_hud_read_runtime(')
        self.assertIn('fopen("/var/run/nx300m-lut-selection","r")', reader)
        self.assertIn('parsed>100', reader)
        self.assertIn('length>=size', reader)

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
        start = body.index('if (queue.close_requested && !queue.commit_requested) {')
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
                         '4380', "stat -c '%u'"):
            self.assertIn(expected, block_text)
        self.assertIn('table_root=/var/run', body)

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
        # a 108 px strip. Both the show path and resize must force a full frame.
        body = text(NXUI)
        show = block(body, 'static int panel_show(void) {')
        self.assertIn('xlib.surf->image_valid = 0;', show)
        self.assertIn('xlib.surf->force_full = 1;', show)
        resize = block(body, 'static void resize_panel(void) {')
        self.assertIn('xlib.surf->force_full=1;', resize)


if __name__ == '__main__':
    unittest.main()
