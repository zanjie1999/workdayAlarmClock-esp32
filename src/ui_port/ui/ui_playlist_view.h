/**
 * ui_playlist_view.h -- 可复用的待播放列表视图
 *
 * 行控件按状态机里已加载的行按需创建/删除（没有固定行数上限）。
 * 加载下一页只是往尾部追加行，不动已有行、也不改滚动位置；
 * 只有整表清空（换 rev）或删掉头部行（切歌/跳转）才重建并校正视口。
 * 中屏内联区、大屏右侧、独立全屏列表三处共用。
 */
#ifndef WAC_UI_PLAYLIST_VIEW_H
#define WAC_UI_PLAYLIST_VIEW_H

#ifdef __cplusplus
extern "C" {
#endif

#include "../wac.h"
#include "../state/playlist.h"

typedef void (*pl_view_click_fn)(int abs_index);

typedef struct {
    int32_t          x, y, w, h;
    int32_t          row_h;
    int32_t          gap;
    int32_t          font_px;
    int32_t          pad_lr;
    bool             box_focus_style; /* 容器本身作为焦点项时的外框（中屏/大屏） */
    pl_view_click_fn on_click;
} pl_view_cfg_t;

typedef struct {
    lv_obj_t *box;
    lv_obj_t *loading;

    lv_obj_t **rows;    /* 与已加载行一一对应（按绝对下标升序） */
    int       *row_idx; /* 每行绑定的绝对下标 */
    int        rows_n;
    int        rows_cap;

    int32_t          row_h;
    int32_t          gap;
    int32_t          stride;
    int32_t          font_px;
    int32_t          pad_lr;
    const lv_font_t *font;
    int32_t          lh;
    bool             syncing;
    pl_view_click_fn on_click;

    /* 上一次同步后的状态 */
    int  last_version;
    int  last_reset;
    bool last_valid;

    /* 行控件结构变化次数；append_from >=0 表示本次只是尾部追加（从该下标起） */
    int struct_gen;
    int append_from;
} pl_view_t;

void      pl_view_init(pl_view_t *v, lv_obj_t *parent, const pl_view_cfg_t *cfg);
void      pl_view_sync(pl_view_t *v);
int       pl_view_row_count(const pl_view_t *v);
lv_obj_t *pl_view_row(const pl_view_t *v, int slot);

#ifdef __cplusplus
}
#endif

#endif /* WAC_UI_PLAYLIST_VIEW_H */
