/**
 * ui_playlist_view.c -- 待播放列表视图（动态行控件）
 */
#include "ui_playlist_view.h"
#include "theme.h"
#include "ui_font.h"
#include "../nav/swipe.h"

#include <stdlib.h>

static void row_click_cb(lv_event_t *e)
{
    if (swipe_blocks_click()) return;

    pl_view_t *v   = (pl_view_t *)lv_event_get_user_data(e);
    lv_obj_t  *row = lv_event_get_current_target(e);
    if (!v || !v->on_click) return;

    int idx = (int)(intptr_t)lv_obj_get_user_data(row);
    if (idx >= 0) v->on_click(idx);
}

static void box_scroll_cb(lv_event_t *e)
{
    pl_view_t *v = (pl_view_t *)lv_event_get_user_data(e);
    if (!v || v->syncing || playlist_count() <= 0) return;

    /* 只滚到底部才加载下一页，不提前预加载 */
    if (lv_obj_get_scroll_bottom(v->box) <= 0) playlist_request_append();
}

static bool ensure_rows_cap(pl_view_t *v, int need)
{
    if (need <= v->rows_cap) return true;
    int ncap = v->rows_cap ? v->rows_cap * 2 : 16;
    if (ncap < need) ncap = need;

    lv_obj_t **nr = (lv_obj_t **)realloc(v->rows, (size_t)ncap * sizeof(lv_obj_t *));
    if (!nr) return false;
    v->rows = nr;

    int *ni = (int *)realloc(v->row_idx, (size_t)ncap * sizeof(int));
    if (!ni) return false;
    v->row_idx  = ni;
    v->rows_cap = ncap;
    return true;
}

static lv_obj_t *make_row(pl_view_t *v, int idx, const char *name)
{
    lv_obj_t *row = lv_obj_create(v->box);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, v->row_h);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(row, v->pad_lr, 0);
    lv_obj_set_style_pad_right(row, v->pad_lr, 0);
    lv_obj_set_style_radius(row, 4, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    theme_focus_style(row);
    lv_obj_set_user_data(row, (void *)(intptr_t)idx);
    lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_CLICKED, v);

    lv_obj_t *lbl = lv_label_create(row);
    lv_obj_set_style_text_font(lbl, v->font, 0);
    lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
    lv_obj_set_flex_grow(lbl, 1);
    lv_obj_set_height(lbl, v->lh);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_label_set_text(lbl, name ? name : "");
    ui_font_vcenter(lbl);

    return row;
}

static void update_row_style(lv_obj_t *row, bool current)
{
    if (current) {
        lv_obj_set_style_bg_color(row, COL_FOCUS, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_20, 0);
    }
    else {
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    }
}

static void update_row_name(lv_obj_t *row, const char *name)
{
    lv_obj_t *lbl = lv_obj_get_child(row, 0);
    if (!lbl) return;
    const char *old = lv_label_get_text(lbl);
    if (!old || strcmp(old, name) != 0) lv_label_set_text(lbl, name ? name : "");
}

void pl_view_init(pl_view_t *v, lv_obj_t *parent, const pl_view_cfg_t *cfg)
{
    memset(v, 0, sizeof(*v));
    v->row_h    = cfg->row_h;
    v->gap      = cfg->gap;
    v->stride   = cfg->row_h + cfg->gap;
    v->font_px  = cfg->font_px;
    v->pad_lr   = cfg->pad_lr;
    v->on_click = cfg->on_click;
    v->font     = ui_font_cjk(cfg->font_px);
    v->lh       = lv_font_get_line_height(v->font);
    v->append_from = -1;

    lv_obj_t *box = lv_obj_create(parent);
    v->box        = box;
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, cfg->x, cfg->y);
    lv_obj_set_size(box, cfg->w, cfg->h);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_pad_row(box, cfg->gap, 0);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLL_ELASTIC);
    if (cfg->box_focus_style) {
        lv_obj_set_style_radius(box, 4, 0);
        theme_focus_style(box);
    }
    lv_obj_add_event_cb(box, box_scroll_cb, LV_EVENT_SCROLL, v);

    /* 加载中：盖在盒子中间（不改盒子的 flex 布局） */
    lv_obj_t *ld = lv_label_create(parent);
    v->loading   = ld;
    lv_obj_set_style_text_font(ld, v->font, 0);
    lv_obj_set_style_text_color(ld, COL_DIM, 0);
    lv_obj_set_style_text_align(ld, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(ld, cfg->w);
    lv_label_set_text(ld, "加载中...");
    lv_obj_set_pos(ld, cfg->x, cfg->y + (cfg->h - v->lh) / 2);
    lv_obj_remove_flag(ld, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ld, LV_OBJ_FLAG_HIDDEN);
}

int pl_view_row_count(const pl_view_t *v)
{
    return v ? v->rows_n : 0;
}

lv_obj_t *pl_view_row(const pl_view_t *v, int slot)
{
    if (!v || slot < 0 || slot >= v->rows_n) return NULL;
    return v->rows[slot];
}

void pl_view_sync(pl_view_t *v)
{
    int ver = playlist_version();
    if (v->last_valid && ver == v->last_version) return;

    v->syncing = true;

    const int  n         = playlist_count();
    const int  first     = playlist_first();
    const int  reset_seq = playlist_reset_seq();
    const bool reset     = !v->last_valid || (reset_seq != v->last_reset);
    const int  old_n     = v->rows_n;
    const int32_t cur_scroll = lv_obj_get_scroll_y(v->box);

    /* 尾部追加（正常的懒加载 / 刷新里同下标 upsert）不动已有行 */
    bool pure_append = !reset && n >= old_n;
    if (pure_append) {
        for (int i = 0; i < old_n; i++) {
            if (v->row_idx[i] != playlist_index_at(i)) {
                pure_append = false;
                break;
            }
        }
    }

    if (pure_append) {
        v->append_from = old_n;

        for (int i = 0; i < old_n; i++) {
            update_row_name(v->rows[i], playlist_name_at(i));
            update_row_style(v->rows[i], playlist_index_at(i) == first);
        }

        if (n > old_n && ensure_rows_cap(v, n)) {
            for (int i = old_n; i < n; i++) {
                int         idx  = playlist_index_at(i);
                const char *name = playlist_name_at(i);
                lv_obj_t   *row  = make_row(v, idx, name);
                update_row_style(row, idx == first);
                v->rows[i]    = row;
                v->row_idx[i] = idx;
                v->rows_n++;
            }
        }
        if (n != old_n) {
            v->struct_gen++;
            lv_obj_update_layout(v->box);
        }
    }
    else {
        /* 结构变了（清表 / 删掉头部行 / 头部插入）：重建行，按视口首行做锚点 */
        int anchor_idx = -1;
        int anchor_off = 0;
        if (!reset && old_n > 0) {
            int slot = (int)(cur_scroll / v->stride);
            if (slot < 0) slot = 0;
            if (slot >= old_n) slot = old_n - 1;
            anchor_idx = v->row_idx[slot];
            anchor_off = (int)(cur_scroll - (int32_t)slot * v->stride);
        }

        for (int i = 0; i < old_n; i++) {
            if (v->rows[i]) lv_obj_delete(v->rows[i]);
        }
        v->rows_n = 0;

        if (ensure_rows_cap(v, n)) {
            for (int i = 0; i < n; i++) {
                int         idx  = playlist_index_at(i);
                const char *name = playlist_name_at(i);
                lv_obj_t   *row  = make_row(v, idx, name);
                update_row_style(row, idx == first);
                v->rows[i]    = row;
                v->row_idx[i] = idx;
                v->rows_n++;
            }
        }
        v->append_from = -1;
        v->struct_gen++;

        lv_obj_update_layout(v->box);

        int32_t target = 0;
        if (!reset && anchor_idx >= 0) {
            for (int i = 0; i < v->rows_n; i++) {
                if (v->row_idx[i] == anchor_idx) {
                    target = (int32_t)i * v->stride + anchor_off;
                    break;
                }
            }
        }
        if (target < 0) target = 0;
        lv_obj_scroll_to_y(v->box, target, LV_ANIM_OFF);
    }

    const bool show_load = (n == 0 && playlist_loading());
    if (show_load) lv_obj_remove_flag(v->loading, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(v->loading, LV_OBJ_FLAG_HIDDEN);

    v->last_version = ver;
    v->last_reset   = reset_seq;
    v->last_valid   = true;
    v->syncing      = false;

    /* 已经停在底部（或列表短到不足以滚动）且还有后文：补一页 */
    if (playlist_has_more() && lv_obj_get_scroll_bottom(v->box) <= 0) {
        playlist_request_append();
    }
}
