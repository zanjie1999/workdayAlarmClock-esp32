/**
 * page_playlist.c -- 独立的全屏待播放列表页
 *
 * 顶部返回按钮（触摸），下面是可滚动的列表；按键用 BACK 返回本页上一级。
 * 点一行 / 确认键：发 qjump 并退回播放页（不在这里等回复，状态由回复校正）。
 */
#include "page.h"
#include "theme.h"
#include "ui_font.h"
#include "ui_playlist_view.h"
#include "../nav/focus.h"
#include "../nav/swipe.h"

static pl_view_t    s_view;
static focus_list_t s_focus;
static lv_obj_t    *s_back;
static int          s_seen_gen;

static void back_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    if (swipe_blocks_click()) return;
    nav_back();
}

static void on_view_click(int abs_index)
{
    playlist_jump(abs_index);
    nav_back();
}

static void page_activate(lv_obj_t *obj)
{
    LV_UNUSED(obj);
    int n = playlist_count();
    if (n <= 0) return;
    int slot = focus_index();
    if (slot < 0 || slot >= n) return;
    playlist_jump(playlist_index_at(slot));
    nav_back();
}

static void sync_view(void)
{
    if (page_current() != WAC_PAGE_PLAYLIST) return;

    int old_idx = focus_index();
    int old_abs = -1;
    if (old_idx >= 0 && s_view.rows_n > 0 && old_idx < s_view.rows_n) {
        old_abs = s_view.row_idx[old_idx];
    }

    int prev_gen = s_seen_gen;
    pl_view_sync(&s_view);

    if (s_view.struct_gen == prev_gen) return;

    bool appended = (s_view.append_from >= 0 && s_view.append_from == s_focus.n);
    int  keep_cur = s_focus.cur;

    focus_list_set(&s_focus, s_view.rows, s_view.rows_n);
    s_seen_gen = s_view.struct_gen;

    if (s_view.rows_n <= 0) return;

    if (appended) {
        /* 尾部追加：焦点对象没变，不要 scroll_to_view */
        return;
    }

    int slot = -1;
    for (int i = 0; i < s_view.rows_n; i++) {
        if (s_view.row_idx[i] == old_abs) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = keep_cur;
        if (slot >= s_view.rows_n) slot = s_view.rows_n - 1;
        if (slot < 0) slot = 0;
    }
    focus_set_index(slot);
}

static void timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (page_current() != WAC_PAGE_PLAYLIST) return;

    playlist_tick();
    sync_view();

    int n = playlist_count();
    if (n > 0 && focus_index() >= n - 1 && playlist_has_more()) {
        playlist_request_append();
    }
}

static void on_show(void)
{
    focus_use(&s_focus);
    focus_set_activate(page_activate);
    playlist_view_enter();
    sync_view();
}

static void on_hide(void)
{
    playlist_view_leave();
}

static bool lock_cb(void)
{
    return true;
}

static void build(lv_obj_t *root)
{
    const int32_t W   = WAC_SCR_W;
    const int32_t H   = WAC_SCR_H;
    const int32_t pad = g_tk.pad;

    const int32_t hb = tk_pick(22, 30, 36, 40);
    const int32_t wb = tk_pick(44, 62, 80, 94);

    s_back = lv_obj_create(root);
    lv_obj_remove_style_all(s_back);
    lv_obj_set_pos(s_back, pad, pad);
    lv_obj_set_size(s_back, wb, hb);
    lv_obj_set_style_bg_color(s_back, COL_CARD, 0);
    lv_obj_set_style_bg_opa(s_back, LV_OPA_40, 0);
    lv_obj_set_style_radius(s_back, hb / 4, 0);
    lv_obj_remove_flag(s_back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_back, back_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *bl = lv_label_create(s_back);
    lv_obj_set_style_text_font(bl, ui_font_cjk(tk_pick(13, 16, 16, 22)), 0);
    lv_obj_set_style_text_color(bl, COL_TEXT, 0);
    lv_label_set_text(bl, "返回");
    lv_obj_center(bl);

    const int32_t row_h = tk_pick(24, 36, 44, 50);
    const int32_t gap   = tk_pick(1, 2, 4, 4);
    const int32_t top   = pad + hb + tk_pick(2, 4, 6, 6);
    int32_t       lh    = H - pad - top;
    if (lh < row_h) lh = row_h;

    pl_view_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.x               = pad;
    cfg.y               = top;
    cfg.w               = W - pad * 2;
    cfg.h               = lh;
    cfg.row_h           = row_h;
    cfg.gap             = gap;
    cfg.font_px         = tk_pick(13, 16, 20, 24);
    cfg.pad_lr          = pad + 2;
    cfg.box_focus_style = false;
    cfg.on_click        = on_view_click;
    pl_view_init(&s_view, root, &cfg);

    s_seen_gen = 0;
    focus_list_init(&s_focus);

    page_set_hide(WAC_PAGE_PLAYLIST, on_hide);
    page_set_lock(WAC_PAGE_PLAYLIST, lock_cb);

    lv_timer_create(timer_cb, 200, NULL);
}

void page_playlist_register(void)
{
    page_register(WAC_PAGE_PLAYLIST, build, on_show);
}
