/*
 * velabeat — 触觉节拍器（Canopus 模块）
 *
 * 用 ctx->haptics 把短/长两档振动按「节奏模板 + BPM」拼成节拍，
 * ctx->time 的周期定时器逐拍推进，ctx->kv 记住上次的节奏与速度，
 * ctx->ui 给 Manager 提供一个可以开关、换模板、调速的页面。
 *
 * 目标：xiaomi-band-10-3.1.28 / xiaomi-band-10-3.1.33（o66 系，LVGL v8）。
 */
#include "canopus_module_entry.h"
#include "canopus_ui.h"

#define MODULE_NAME "velabeat"

/* 页面上的事件 id */
enum {
    EV_PLAY = 1,
    EV_PREV,
    EV_NEXT,
    EV_SLOWER,
    EV_FASTER
};

/* 'S' = 短振 20ms，'L' = 长振 120ms，'.' = 休止；一个字符 = 一拍 */
typedef struct {
    const char *name;
    const char *pattern;
} beat_template_t;

static const beat_template_t s_templates[] = {
    { "脉冲",   "S.S.S.S." },
    { "心跳",   "L..S....L..S...." },
    { "进行曲", "S.S.S.S.L..." },
    { "SOS",    "SSS...LLL...SSS..." },
    { "风铃",   "S..S..S.S.S.." }
};

#define TEMPLATE_COUNT (sizeof(s_templates) / sizeof(s_templates[0]))

#define BPM_MIN  40u
#define BPM_MAX  220u
#define BPM_STEP 5u

static struct {
    uint32_t tpl;      /* 当前模板下标 */
    uint32_t bpm;      /* 当前速度 */
    uint32_t playing;  /* 0 / 1 */
    uint32_t step;     /* 下一个要走的拍点下标 */
    uint32_t beats;    /* 本次激活累计振了多少拍 */
    int32_t timer;     /* time 服务的 timer id，<0 表示没有 */
} s_state = { 0u, 120u, 0u, 0u, 0u, -1 };

/* ------------------------------------------------------------------ 小工具 */

static uint32_t text_len(const char *text)
{
    uint32_t n = 0u;
    while (text != 0 && text[n] != '\0') n++;
    return n;
}

static void format_u32(char *out, uint32_t value)
{
    char digits[12];
    uint32_t n = 0u, i;
    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0u);
    for (i = 0u; i < n; i++) out[i] = digits[n - 1u - i];
    out[n] = '\0';
}

static uint32_t beat_ms(uint32_t bpm)
{
    return 60000u / bpm;
}

/* ------------------------------------------------------------------ 定时器 */

static void stop_timer(const struct canopus_context_v1 *ctx)
{
    if (s_state.timer >= 0) {
        if (ctx->time != 0) {
            (void)ctx->time->timer_stop(ctx, s_state.timer);
            (void)ctx->time->timer_destroy(ctx, s_state.timer);
        }
        s_state.timer = -1;
    }
}

/* 每拍一次。UI 心跳在息屏时暂停，定时器也随之停，亮屏后继续。 */
static void beat_tick(const struct canopus_context_v1 *ctx, int32_t timer_id, void *user_data)
{
    const char *pattern;
    uint32_t len;
    char beat;

    (void)timer_id;
    (void)user_data;

    if (!s_state.playing || ctx->haptics == 0) return;

    pattern = s_templates[s_state.tpl].pattern;
    len = text_len(pattern);
    if (len == 0u) return;
    if (s_state.step >= len) s_state.step = 0u;

    beat = pattern[s_state.step];
    s_state.step++;
    if (s_state.step >= len) s_state.step = 0u;

    if (beat == 'S') {
        (void)ctx->haptics->vibrate(ctx, 20u);
        s_state.beats++;
    } else if (beat == 'L') {
        (void)ctx->haptics->vibrate(ctx, 120u);
        s_state.beats++;
    }
}

static void start_timer(const struct canopus_context_v1 *ctx)
{
    int32_t id;

    stop_timer(ctx);
    if (ctx->time == 0) return;

    id = ctx->time->timer_create(ctx, beat_ms(s_state.bpm), 1, beat_tick, 0);
    if (id < 0) {
        s_state.timer = -1;
        return;
    }
    s_state.timer = id;
    if (ctx->time->timer_start(ctx, id) < 0) stop_timer(ctx);
}

/* ------------------------------------------------------------------ 播放状态 */

static void set_playing(const struct canopus_context_v1 *ctx, uint32_t on)
{
    if (on) {
        if (s_state.playing) return;
        s_state.playing = 1u;
        s_state.step = 0u;
        start_timer(ctx);
    } else {
        s_state.playing = 0u;
        s_state.step = 0u;
        stop_timer(ctx);
        if (ctx->haptics != 0) (void)ctx->haptics->cancel(ctx);
    }
}

static void save_config(const struct canopus_context_v1 *ctx)
{
    if (ctx->kv == 0) return;
    (void)ctx->kv->set_int(ctx, "tpl", (int32_t)s_state.tpl);
    (void)ctx->kv->set_int(ctx, "bpm", (int32_t)s_state.bpm);
}

static void load_config(const struct canopus_context_v1 *ctx)
{
    int32_t tpl, bpm;

    if (ctx->kv == 0) return;
    tpl = ctx->kv->get_int(ctx, "tpl", 0);
    bpm = ctx->kv->get_int(ctx, "bpm", 120);

    if (tpl < 0 || tpl >= (int32_t)TEMPLATE_COUNT) tpl = 0;
    if (bpm < (int32_t)BPM_MIN) bpm = (int32_t)BPM_MIN;
    if (bpm > (int32_t)BPM_MAX) bpm = (int32_t)BPM_MAX;

    s_state.tpl = (uint32_t)tpl;
    s_state.bpm = (uint32_t)bpm;
}

/* 换模板 / 改速度之后：正在播就按新拍距重开定时器，并写回 kv。 */
static void config_changed(const struct canopus_context_v1 *ctx)
{
    save_config(ctx);
    if (s_state.playing) start_timer(ctx);
}

/* ------------------------------------------------------------------ 页面 */

static int32_t render(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui)
{
    struct canopus_ui_tree_v1 *tree = 0;
    struct canopus_ui_navigation_page_props_v1 page = {
        sizeof(page), "触觉节拍", text_len("触觉节拍") };
    struct canopus_ui_switch_row_props_v1 play = {
        sizeof(play), "播放", text_len("播放"), "", 0u, EV_PLAY,
        s_state.playing, 1u };
    struct canopus_ui_status_row_props_v1 row_tpl = {
        sizeof(row_tpl), "节奏", text_len("节奏"), 0, 0u };
    struct canopus_ui_status_row_props_v1 row_bpm = {
        sizeof(row_bpm), "速度", text_len("速度"), 0, 0u };
    struct canopus_ui_action_row_props_v1 prev = {
        sizeof(prev), "上一个节奏", text_len("上一个节奏"), "", 0u, EV_PREV, 1u };
    struct canopus_ui_action_row_props_v1 next = {
        sizeof(next), "下一个节奏", text_len("下一个节奏"), "", 0u, EV_NEXT, 1u };
    struct canopus_ui_action_row_props_v1 slower = {
        sizeof(slower), "慢一点", text_len("慢一点"), "-5", 2u, EV_SLOWER, 1u };
    struct canopus_ui_action_row_props_v1 faster = {
        sizeof(faster), "快一点", text_len("快一点"), "+5", 2u, EV_FASTER, 1u };
    struct canopus_ui_status_row_props_v1 row_beats = {
        sizeof(row_beats), "已振动", text_len("已振动"), 0, 0u };
    char bpm_text[20];
    char beat_text[16];
    uint32_t n;
    int32_t rc;

    rc = ctx->ui->tree_begin(ui, &tree);
    if (rc != CANOPUS_UI_OK) return rc;

    format_u32(bpm_text, s_state.bpm);
    n = text_len(bpm_text);
    bpm_text[n] = ' ';
    bpm_text[n + 1u] = 'B';
    bpm_text[n + 2u] = 'P';
    bpm_text[n + 3u] = 'M';
    bpm_text[n + 4u] = '\0';
    row_bpm.value = bpm_text;
    row_bpm.value_len = text_len(bpm_text);

    row_tpl.value = s_templates[s_state.tpl].name;
    row_tpl.value_len = text_len(row_tpl.value);

    format_u32(beat_text, s_state.beats);
    row_beats.value = beat_text;
    row_beats.value_len = text_len(beat_text);

    rc = ctx->ui->navigation_page(tree, 1u, &page);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->switch_row(tree, 2u, &play);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 3u, &row_tpl);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 4u, &row_bpm);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 5u, &prev);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 6u, &next);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 7u, &slower);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 8u, &faster);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 9u, &row_beats);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->end(tree);   /* page */
    if (rc == CANOPUS_UI_OK) return ctx->ui->tree_commit(tree);

    ctx->ui->tree_abort(tree);
    return rc;
}

static int32_t on_open(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui,
                       void *user_data)
{
    (void)user_data;
    return render(ctx, ui);
}

static int32_t on_event(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui,
                        const struct canopus_ui_event_v1 *event, void *user_data)
{
    uint32_t gap;

    (void)user_data;
    if (event->type != CANOPUS_UI_EVENT_ACTIVATE &&
        event->type != CANOPUS_UI_EVENT_VALUE_CHANGED) return CANOPUS_UI_OK;

    switch (event->event_id) {
    case EV_PLAY:
        set_playing(ctx, s_state.playing ? 0u : 1u);
        break;
    case EV_PREV:
        s_state.tpl = (s_state.tpl + TEMPLATE_COUNT - 1u) % TEMPLATE_COUNT;
        s_state.step = 0u;
        config_changed(ctx);
        break;
    case EV_NEXT:
        s_state.tpl = (s_state.tpl + 1u) % TEMPLATE_COUNT;
        s_state.step = 0u;
        config_changed(ctx);
        break;
    case EV_SLOWER:
        if (s_state.bpm > BPM_MIN) {
            gap = s_state.bpm - BPM_MIN;
            s_state.bpm -= (gap < BPM_STEP) ? gap : BPM_STEP;
            config_changed(ctx);
        }
        break;
    case EV_FASTER:
        if (s_state.bpm < BPM_MAX) {
            gap = BPM_MAX - s_state.bpm;
            s_state.bpm += (gap < BPM_STEP) ? gap : BPM_STEP;
            config_changed(ctx);
        }
        break;
    default:
        return CANOPUS_UI_ERR_ARGUMENT;
    }
    return render(ctx, ui);
}

static const struct canopus_ui_entry_v1 s_entry = {
    sizeof(struct canopus_ui_entry_v1), "触觉节拍", on_open, on_event, 0, 0, 0, 0, 0, 0,
};

/* ------------------------------------------------------------------ 生命周期 */

static int32_t on_prepare(const struct canopus_context_v1 *ctx)
{
    (void)ctx;
    return 0;
}

static int32_t on_activate(const struct canopus_context_v1 *ctx)
{
    load_config(ctx);
    if (ctx->log != 0) ctx->log->info(ctx, "velabeat: active");
    if (ctx->ui == 0) return -1;
    return ctx->ui->set_entry(ctx, &s_entry);
}

static int32_t on_deactivate(const struct canopus_context_v1 *ctx)
{
    s_state.playing = 0u;
    s_state.step = 0u;
    stop_timer(ctx);
    if (ctx->haptics != 0) (void)ctx->haptics->cancel(ctx);
    if (ctx->ui != 0) (void)ctx->ui->set_entry(ctx, 0);
    save_config(ctx);
    return 0;
}

static int32_t on_stop(const struct canopus_context_v1 *ctx)
{
    return on_deactivate(ctx);
}

static int32_t on_query(struct canopus_status_writer_v1 *writer)
{
    (void)writer;
    return 0;
}

static const struct canopus_module_descriptor_v1 s_descriptor = {
    sizeof(struct canopus_module_descriptor_v1), CANOPUS_ABI_MAJOR, CANOPUS_ABI_MINOR, 0u,
    MODULE_NAME, "0.1.0", "", CANOPUS_TARGET_ID,
    on_prepare, on_activate, on_deactivate, on_stop, on_query, 0, 0,
};

CANOPUS_MODULE_ENTRY(s_descriptor)
