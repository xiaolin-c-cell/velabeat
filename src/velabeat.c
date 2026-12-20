/*
 * velabeat — 触觉节拍器（Canopus 模块）0.2.1
 *
 * 用 ctx->haptics 把短/长两档振动按「节奏模板 + BPM」拼成节拍，
 * ctx->time 的后台周期定时器逐拍推进（息屏也能继续），ctx->kv 记住设置。
 *
 * 0.2.0：
 *   - 蓝牙节拍：每拍把拍点经 L2 模块通道 0x44 发给手机侧（`V1,<tpl>,<bpm>,<beat>` 文本帧），
 *     手机侧也能用 `P` / `+` / `-` / `N` / `B` / `S` 指令遥控模块；`ctx->connect`
 *     （CanopusConnect）可用时优先走它。页面显示链路状态与已发送帧数。
 *   - 息屏继续：time 服务 v2 可用时 timer_set_background(1)，息屏时定时器不再跟着 LVGL 心跳暂停。
 *   - 页面：第一屏（状态 / 播放 / 敲一下对齐 / 节奏 / 速度 / 蓝牙 / 更多设置），
 *     第二屏（蓝牙节拍开关、模式、已发帧、收到指令、上一个 / 下一个节奏、恢复默认）。
 *
 * 0.2.1：
 *   - 振动回退：手环 10 的振动平台只有预设入口，vibrate() 返回 ERR_UNSUPPORTED；
 *     改用 vibrate_preset(CANOPUS_HAPTIC_CLICK) 打出点击脉冲（强拍连点两下）。
 *
 * 目标：xiaomi-band-10-3.1.28 / xiaomi-band-10-3.1.33（o66 系）。
 */
#include "canopus_module_entry.h"
#include "canopus_ui.h"

#define MODULE_NAME "velabeat"
#define MODULE_VERSION "0.2.1"

/* 页面上的事件 id */
enum {
    EV_PLAY = 1,
    EV_TAP,
    EV_SLOWER,
    EV_FASTER,
    EV_PREV,
    EV_NEXT,
    EV_BT_SEND,
    EV_BT_ROLE,
    EV_DEFAULTS
};

/* 分页：0 = 主页面，1 = 更多设置 */
#define PAGE_ROOT     0u
#define PAGE_SETTINGS 1u

/* 模块 L2 通道：0x43 是 Supervisor 控制通道不能用，0x40..0x4F 归模块 */
#define BEAT_L2_CHANNEL 0x44u
#define BEAT_FRAME_MAX  64u

/* 蓝牙遥测：0 关 / 1 只发 / 2 双向（发 + 收） */
#define BT_OFF  0u
#define BT_SEND 1u
#define BT_BOTH 2u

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
    uint32_t tpl;       /* 当前模板下标 */
    uint32_t bpm;       /* 当前速度 */
    uint32_t playing;   /* 0 / 1 */
    uint32_t step;      /* 下一个要走的拍点下标 */
    uint32_t beats;     /* 本次激活累计振了多少拍 */
    uint32_t last_tick; /* 上一拍时间戳（monotonic_ms，用于手动对齐） */
    uint32_t bt_role;   /* BT_OFF / BT_SEND / BT_BOTH */
    uint32_t bt_frames; /* 本次激活发出的帧数 */
    uint32_t bt_rx;     /* 收到手机指令的条数 */
    int32_t timer;      /* time 服务的 timer id，<0 表示没有 */
    uint32_t page;      /* 当前页面 */
    uint32_t bg_ok;     /* 定时器已是后台定时器 */
    uint32_t bt_ok;     /* 0x44 已注册（只注册一次） */
    struct canopus_ui_context_v1 *ui; /* 当前页面上下文（用于回调里重绘） */
} s_state = { 0u, 120u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, -1, 0u, 0u, 0u, 0 };

/* ------------------------------------------------------------------ 小工具 */

static uint32_t text_len(const char *text)
{
    uint32_t n = 0u;
    while (text != 0 && text[n] != '\0') n++;
    return n;
}

static int text_eq(const char *a, uint32_t alen, const char *b)
{
    uint32_t i = 0u;
    if (a == 0 || b == 0) return 0;
    while (b[i] != '\0') {
        if (i >= alen || a[i] != b[i]) return 0;
        i++;
    }
    return i == alen;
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

static void beat_tick(const struct canopus_context_v1 *ctx, int32_t timer_id, void *user_data);

static void stop_timer(const struct canopus_context_v1 *ctx)
{
    if (s_state.timer >= 0) {
        if (ctx->time != 0) {
            (void)ctx->time->timer_stop(ctx, s_state.timer);
            (void)ctx->time->timer_destroy(ctx, s_state.timer);
        }
        s_state.timer = -1;
        s_state.bg_ok = 0u;
    }
}

static void schedule_timer(const struct canopus_context_v1 *ctx)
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

    /* time 组 v2 才有后台定时器：息屏时 LVGL 心跳暂停，普通定时器跟着停 */
    if (s_state.bg_ok == 0u && canopus_services_has(ctx, CANOPUS_SVC_TIME, 2u) &&
        ctx->time->timer_set_background != 0) {
        if (ctx->time->timer_set_background(ctx, id, 1) == 0) s_state.bg_ok = 1u;
    }
    if (ctx->time->timer_start(ctx, id) < 0) stop_timer(ctx);
}

/* ------------------------------------------------------------------ 蓝牙 */

/* 组装一拍要发的文本帧："V1,<tpl>,<bpm>,<beat>"（beat 为 S/L/./P，休止也发，
 * 手机侧可以据此知道节拍还在走）。返回长度。 */
static uint32_t make_beat_frame(char *out, uint32_t out_size, char beat)
{
    uint32_t n = 0u, i;
    char num[12];

    if (out_size < 24u) return 0u;
    out[n++] = 'V';
    out[n++] = '1';
    out[n++] = ',';
    format_u32(num, s_state.tpl);
    for (i = 0u; num[i] != '\0' && n + 1u < out_size; i++) out[n++] = num[i];
    out[n++] = ',';
    format_u32(num, s_state.bpm);
    for (i = 0u; num[i] != '\0' && n + 1u < out_size; i++) out[n++] = num[i];
    out[n++] = ',';
    out[n++] = beat;
    out[n] = '\0';
    return n;
}

/* 发一帧：有 CanopusConnect 且手机侧插件在听就走 connect（AstroBox 侧能看到），
 * 否则走 L2 模块通道 0x44。两条路都不可用返回负数，不当作错误。 */
static int32_t send_beat_frame(const struct canopus_context_v1 *ctx, char beat)
{
    char frame[BEAT_FRAME_MAX];
    uint32_t len;

    if (s_state.bt_role == BT_OFF) return 0;
    len = make_beat_frame(frame, sizeof(frame), beat);
    if (len == 0u) return 0;

    if (ctx->connect != 0 && canopus_services_has(ctx, CANOPUS_SVC_CONNECT, 1u)) {
        if (ctx->connect->remote_listening(ctx) == 1) {
            int32_t rc = ctx->connect->send(ctx, CANOPUS_CONNECT_TEXT, frame, len);
            if (rc == 0) {
                s_state.bt_frames++;
                return 1;
            }
            return rc;
        }
    }
    if (ctx->bt != 0 && ctx->bt->l2_send != 0) {
        int32_t rc = ctx->bt->l2_send(ctx, BEAT_L2_CHANNEL, frame, (uint16_t)len);
        if (rc == 0) {
            s_state.bt_frames++;
            return 1;
        }
        return rc;
    }
    return CANOPUS_SVC_ERR_UNSUPPORTED;
}

int32_t velabeat_render(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui);

/* 手机侧发来的指令（文本，一条一帧）：
 *   P 播放/暂停   + / -  快一点/慢一点   N / B  下一个/上一个模板
 *   S 敲一下（对齐速度：两次敲击间隔换算 BPM，取 5 的倍数）   Q 查询状态
 * 返回 1 表示改了状态，0 表示忽略。 */
static int32_t apply_remote_command(const struct canopus_context_v1 *ctx, const char *cmd, uint32_t len)
{
    if (len == 0u) return 0;
    s_state.bt_rx++;

    if (text_eq(cmd, len, "P")) {
        s_state.playing = s_state.playing ? 0u : 1u;
        if (s_state.playing) {
            s_state.step = 0u;
            schedule_timer(ctx);
        } else {
            s_state.step = 0u;
            stop_timer(ctx);
            if (ctx->haptics != 0) (void)ctx->haptics->cancel(ctx);
        }
        (void)send_beat_frame(ctx, 'P');
        return 1;
    }
    if (text_eq(cmd, len, "+")) {
        if (s_state.bpm < BPM_MAX) {
            uint32_t gap = BPM_MAX - s_state.bpm;
            s_state.bpm += (gap < BPM_STEP) ? gap : BPM_STEP;
            if (s_state.playing) schedule_timer(ctx);
        }
        return 1;
    }
    if (text_eq(cmd, len, "-")) {
        if (s_state.bpm > BPM_MIN) {
            uint32_t gap = s_state.bpm - BPM_MIN;
            s_state.bpm -= (gap < BPM_STEP) ? gap : BPM_STEP;
            if (s_state.playing) schedule_timer(ctx);
        }
        return 1;
    }
    if (text_eq(cmd, len, "N")) {
        s_state.tpl = (s_state.tpl + 1u) % TEMPLATE_COUNT;
        s_state.step = 0u;
        if (s_state.playing) schedule_timer(ctx);
        return 1;
    }
    if (text_eq(cmd, len, "B")) {
        s_state.tpl = (s_state.tpl + TEMPLATE_COUNT - 1u) % TEMPLATE_COUNT;
        s_state.step = 0u;
        if (s_state.playing) schedule_timer(ctx);
        return 1;
    }
    if (text_eq(cmd, len, "Q")) {
        char frame[BEAT_FRAME_MAX];
        uint32_t n = make_beat_frame(frame, sizeof(frame), s_state.playing ? 'P' : '.');
        if (n > 0u && ctx->connect != 0 && canopus_services_has(ctx, CANOPUS_SVC_CONNECT, 1u) &&
            ctx->connect->remote_listening(ctx) == 1) {
            (void)ctx->connect->send(ctx, CANOPUS_CONNECT_TEXT, frame, n);
            s_state.bt_frames++;
        }
        return 0;
    }
    if (text_eq(cmd, len, "S")) {
        uint32_t now, dt;
        if (ctx->time == 0 || ctx->time->monotonic_ms == 0) return 0;
        now = ctx->time->monotonic_ms(ctx);
        if (s_state.last_tick != 0u) {
            dt = now - s_state.last_tick;
            if (dt >= 200u && dt <= 1600u) {
                uint32_t bpm = (60000u / dt) / BPM_STEP * BPM_STEP;
                if (bpm < BPM_MIN) bpm = BPM_MIN;
                if (bpm > BPM_MAX) bpm = BPM_MAX;
                s_state.bpm = bpm;
                if (s_state.playing) schedule_timer(ctx);
            }
        }
        s_state.last_tick = now;
        return 1;
    }
    return 0;
}

static void on_l2_rx(const struct canopus_context_v1 *ctx, uint8_t channel, const void *payload,
                     uint16_t len, void *user_data)
{
    const char *text = (const char *)payload;
    (void)user_data;
    if (payload == 0 || len == 0u || channel != BEAT_L2_CHANNEL) return;
    /* 只处理文本指令；二进制帧留给以后（例如手机侧回传的数据） */
    if (text[0] < 0x20 || text[0] > 0x7e) return;
    if (apply_remote_command(ctx, text, (uint32_t)len)) {
        /* 回调在模块/UI 任务上，页面若开着就重绘 */
        if (s_state.ui != 0 && ctx->ui != 0) (void)velabeat_render(ctx, s_state.ui);
    }
}

static void on_connect_rx(const struct canopus_context_v1 *ctx, uint32_t kind, const void *data,
                          uint32_t len, void *user_data)
{
    (void)user_data;
    if (data == 0 || len == 0u || kind != CANOPUS_CONNECT_TEXT) return;
    if (apply_remote_command(ctx, (const char *)data, len)) {
        if (s_state.ui != 0 && ctx->ui != 0) (void)velabeat_render(ctx, s_state.ui);
    }
}

/* 注册 L2 接收（只一次）与 CanopusConnect 监听（可用才注册，卸载自动撤销） */
static void bt_attach(const struct canopus_context_v1 *ctx)
{
    if (s_state.bt_ok == 0u && ctx->bt != 0 && ctx->bt->l2_register_rx != 0) {
        if (ctx->bt->l2_register_rx(ctx, BEAT_L2_CHANNEL, on_l2_rx, 0) == CANOPUS_SVC_OK) {
            s_state.bt_ok = 1u;
        }
    }
    if (ctx->connect != 0 && canopus_services_has(ctx, CANOPUS_SVC_CONNECT, 1u) &&
        ctx->connect->listen != 0) {
        (void)ctx->connect->listen(ctx, on_connect_rx, 0);
    }
}

static void bt_detach(const struct canopus_context_v1 *ctx)
{
    if (ctx->bt != 0 && ctx->bt->l2_register_rx != 0 && s_state.bt_ok) {
        (void)ctx->bt->l2_register_rx(ctx, BEAT_L2_CHANNEL, 0, 0);
    }
    s_state.bt_ok = 0u;
    if (ctx->connect != 0 && canopus_services_has(ctx, CANOPUS_SVC_CONNECT, 1u) &&
        ctx->connect->listen != 0) {
        (void)ctx->connect->listen(ctx, 0, 0);
    }
}

/* 有 L2 通道或 CanopusConnect 才算「本机蓝牙可用」 */
static int bt_available(const struct canopus_context_v1 *ctx)
{
    if (ctx->bt != 0 && ctx->bt->l2_send != 0) return 1;
    if (ctx->connect != 0 && canopus_services_has(ctx, CANOPUS_SVC_CONNECT, 1u)) return 1;
    return 0;
}

/* 当前链路状态（给页面显示）：1 已连接 / 0 未连接 / -1 未知 / -2 本机不支持 */
static int bt_link_state(const struct canopus_context_v1 *ctx)
{
    int link;
    if (!bt_available(ctx)) return -2;
    if (ctx->bt == 0 || ctx->bt->is_connected == 0) return -1;
    link = ctx->bt->is_connected(ctx);
    if (link == 1) return 1;
    if (link == 0) return 0;
    return -1;
}

/* ------------------------------------------------------------------ 播放 */

/* 触发一次振动。手环 10（o66）的振动平台是预设式的：vibrate() 返回
 * ERR_UNSUPPORTED，只有 CANOPUS_HAPTIC_CLICK 预设可用（18ms 点击脉冲），
 * 所以 vibrate 不可用时退回预设，强拍连点两下。 */
static void haptic_fire(const struct canopus_context_v1 *ctx, uint32_t ms, int strong)
{
    if (ctx->haptics == 0) return;
    if (ctx->haptics->vibrate != 0) {
        if (ctx->haptics->vibrate(ctx, ms) != CANOPUS_SVC_ERR_UNSUPPORTED) return;
    }
    if (ctx->haptics->vibrate_preset != 0) {
        (void)ctx->haptics->vibrate_preset(ctx, CANOPUS_HAPTIC_CLICK);
        if (strong) (void)ctx->haptics->vibrate_preset(ctx, CANOPUS_HAPTIC_CLICK);
    }
}

/* 每拍一次。息屏时后台定时器仍会回调；UI 心跳暂停时也继续。 */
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
        haptic_fire(ctx, 20u, 0);
        s_state.beats++;
    } else if (beat == 'L') {
        haptic_fire(ctx, 120u, 1);
        s_state.beats++;
    }
    /* 实拍之后把拍点（含休止）发出去，手机侧能跟着打拍/亮灯 */
    (void)send_beat_frame(ctx, beat);
}

static void set_playing(const struct canopus_context_v1 *ctx, uint32_t on)
{
    if (on) {
        if (s_state.playing) return;
        s_state.playing = 1u;
        s_state.step = 0u;
        schedule_timer(ctx);
    } else {
        s_state.playing = 0u;
        s_state.step = 0u;
        stop_timer(ctx);
        if (ctx->haptics != 0) (void)ctx->haptics->cancel(ctx);
        (void)send_beat_frame(ctx, 'P');
    }
}

/* 手动敲一下：立刻来一下短振；两次敲击的间隔换算成 BPM（取 5 的倍数，40..220 内生效） */
static void tap_once(const struct canopus_context_v1 *ctx)
{
    uint32_t now, dt;
    haptic_fire(ctx, 20u, 0);
    if (ctx->time != 0 && ctx->time->monotonic_ms != 0) {
        now = ctx->time->monotonic_ms(ctx);
        if (s_state.last_tick != 0u) {
            dt = now - s_state.last_tick;
            if (dt >= 200u && dt <= 1600u) {
                uint32_t bpm = (60000u / dt) / BPM_STEP * BPM_STEP;
                if (bpm < BPM_MIN) bpm = BPM_MIN;
                if (bpm > BPM_MAX) bpm = BPM_MAX;
                s_state.bpm = bpm;
                if (s_state.playing) schedule_timer(ctx);
            }
        }
        s_state.last_tick = now;
    }
}

static void save_config(const struct canopus_context_v1 *ctx)
{
    if (ctx->kv == 0) return;
    (void)ctx->kv->set_int(ctx, "tpl", (int32_t)s_state.tpl);
    (void)ctx->kv->set_int(ctx, "bpm", (int32_t)s_state.bpm);
    (void)ctx->kv->set_int(ctx, "bt", (int32_t)s_state.bt_role);
}

static void load_config(const struct canopus_context_v1 *ctx)
{
    int32_t tpl, bpm, bt;

    if (ctx->kv == 0) return;
    tpl = ctx->kv->get_int(ctx, "tpl", 0);
    bpm = ctx->kv->get_int(ctx, "bpm", 120);
    bt = ctx->kv->get_int(ctx, "bt", 0);

    if (tpl < 0 || tpl >= (int32_t)TEMPLATE_COUNT) tpl = 0;
    if (bpm < (int32_t)BPM_MIN) bpm = (int32_t)BPM_MIN;
    if (bpm > (int32_t)BPM_MAX) bpm = (int32_t)BPM_MAX;
    if (bt < 0 || bt > (int32_t)BT_BOTH) bt = 0;

    s_state.tpl = (uint32_t)tpl;
    s_state.bpm = (uint32_t)bpm;
    s_state.bt_role = (uint32_t)bt;
}

static void config_changed(const struct canopus_context_v1 *ctx)
{
    save_config(ctx);
    if (s_state.playing) schedule_timer(ctx);
}

/* ------------------------------------------------------------------ 页面 */

static int32_t render_root(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui)
{
    struct canopus_ui_tree_v1 *tree = 0;
    struct canopus_ui_navigation_page_props_v1 page = {
        sizeof(page), "触觉节拍", text_len("触觉节拍") };
    struct canopus_ui_status_row_props_v1 row_status = {
        sizeof(row_status), "状态", text_len("状态"), 0, 0u };
    struct canopus_ui_switch_row_props_v1 play = {
        sizeof(play), "播放", text_len("播放"), "", 0u, EV_PLAY,
        s_state.playing, 1u };
    struct canopus_ui_action_row_props_v1 tap = {
        sizeof(tap), "敲一下对齐", text_len("敲一下对齐"), "S", 1u, EV_TAP, 1u };
    struct canopus_ui_status_row_props_v1 row_tpl = {
        sizeof(row_tpl), "节奏", text_len("节奏"), 0, 0u };
    struct canopus_ui_status_row_props_v1 row_bpm = {
        sizeof(row_bpm), "速度", text_len("速度"), 0, 0u };
    struct canopus_ui_action_row_props_v1 slower = {
        sizeof(slower), "慢一点", text_len("慢一点"), "-5", 2u, EV_SLOWER, 1u };
    struct canopus_ui_action_row_props_v1 faster = {
        sizeof(faster), "快一点", text_len("快一点"), "+5", 2u, EV_FASTER, 1u };
    struct canopus_ui_status_row_props_v1 row_bt = {
        sizeof(row_bt), "蓝牙", text_len("蓝牙"), 0, 0u };
    struct canopus_ui_action_row_props_v1 more = {
        sizeof(more), "更多设置", text_len("更多设置"), "", 0u, EV_BT_ROLE, 1u };
    char bpm_text[20];
    const char *bt_text;
    const char *status_text;
    int link;
    uint32_t n;
    int32_t rc;

    rc = ctx->ui->tree_begin(ui, &tree);
    if (rc != CANOPUS_UI_OK) return rc;

    status_text = s_state.playing ? "播放中" : "已停止";
    row_status.value = status_text;
    row_status.value_len = text_len(status_text);

    format_u32(bpm_text, s_state.bpm);
    n = text_len(bpm_text);
    bpm_text[n] = ' ';
    bpm_text[n + 1u] = 'B'; bpm_text[n + 2u] = 'P'; bpm_text[n + 3u] = 'M';
    bpm_text[n + 4u] = '\0';
    row_bpm.value = bpm_text;
    row_bpm.value_len = text_len(bpm_text);
    row_tpl.value = s_templates[s_state.tpl].name;
    row_tpl.value_len = text_len(row_tpl.value);

    link = bt_link_state(ctx);
    if (link == -2) {
        bt_text = "n/a";
    } else if (link == 1) {
        bt_text = "已连接";
    } else if (link == 0) {
        bt_text = "未连接";
    } else {
        bt_text = "未知";
    }
    row_bt.value = bt_text;
    row_bt.value_len = text_len(bt_text);

    rc = ctx->ui->navigation_page(tree, 1u, &page);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 2u, &row_status);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->switch_row(tree, 3u, &play);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 4u, &tap);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 5u, &row_tpl);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 6u, &row_bpm);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 7u, &slower);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 8u, &faster);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 9u, &row_bt);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 10u, &more);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->end(tree);
    if (rc == CANOPUS_UI_OK) return ctx->ui->tree_commit(tree);

    ctx->ui->tree_abort(tree);
    return rc;
}

static int32_t render_settings(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui)
{
    struct canopus_ui_tree_v1 *tree = 0;
    struct canopus_ui_navigation_page_props_v1 page = {
        sizeof(page), "更多设置", text_len("更多设置") };
    struct canopus_ui_switch_row_props_v1 bt_switch = {
        sizeof(bt_switch), "蓝牙节拍", text_len("蓝牙节拍"), "", 0u, EV_BT_SEND,
        (s_state.bt_role != BT_OFF) ? 1u : 0u, 1u };
    struct canopus_ui_status_row_props_v1 row_mode = {
        sizeof(row_mode), "模式", text_len("模式"), 0, 0u };
    struct canopus_ui_status_row_props_v1 row_frames = {
        sizeof(row_frames), "已发帧", text_len("已发帧"), 0, 0u };
    struct canopus_ui_status_row_props_v1 row_rx = {
        sizeof(row_rx), "收到指令", text_len("收到指令"), 0, 0u };
    struct canopus_ui_action_row_props_v1 prev = {
        sizeof(prev), "上一个节奏", text_len("上一个节奏"), "", 0u, EV_PREV, 1u };
    struct canopus_ui_action_row_props_v1 next = {
        sizeof(next), "下一个节奏", text_len("下一个节奏"), "", 0u, EV_NEXT, 1u };
    struct canopus_ui_action_row_props_v1 defaults = {
        sizeof(defaults), "恢复默认", text_len("恢复默认"), "120 / 脉冲", 9u, EV_DEFAULTS, 1u };
    char frames_text[16];
    char rx_text[16];
    int32_t rc;

    rc = ctx->ui->tree_begin(ui, &tree);
    if (rc != CANOPUS_UI_OK) return rc;

    format_u32(frames_text, s_state.bt_frames);
    row_frames.value = frames_text;
    row_frames.value_len = text_len(frames_text);
    format_u32(rx_text, s_state.bt_rx);
    row_rx.value = rx_text;
    row_rx.value_len = text_len(rx_text);

    row_mode.value = (s_state.bt_role == BT_OFF) ? "关" : "发拍点";
    row_mode.value_len = text_len(row_mode.value);

    rc = ctx->ui->navigation_page(tree, 1u, &page);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->switch_row(tree, 2u, &bt_switch);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 3u, &row_mode);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 4u, &row_frames);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->status_row(tree, 5u, &row_rx);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 6u, &prev);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 7u, &next);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->action_row(tree, 8u, &defaults);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->end(tree);
    if (rc == CANOPUS_UI_OK) return ctx->ui->tree_commit(tree);

    ctx->ui->tree_abort(tree);
    return rc;
}

int32_t velabeat_render(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui)
{
    if (s_state.page == PAGE_SETTINGS) return render_settings(ctx, ui);
    return render_root(ctx, ui);
}

static int32_t on_open(const struct canopus_context_v1 *ctx, struct canopus_ui_context_v1 *ui,
                       void *user_data)
{
    (void)user_data;
    s_state.page = PAGE_ROOT;
    s_state.ui = ui;
    return velabeat_render(ctx, ui);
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
    case EV_TAP:
        tap_once(ctx);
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
    case EV_BT_SEND:
        s_state.bt_role = (s_state.bt_role == BT_OFF) ? BT_SEND : BT_OFF;
        save_config(ctx);
        break;
    case EV_BT_ROLE:
        s_state.page = (s_state.page == PAGE_ROOT) ? PAGE_SETTINGS : PAGE_ROOT;
        break;
    case EV_DEFAULTS:
        s_state.tpl = 0u;
        s_state.bpm = 120u;
        s_state.bt_role = BT_OFF;
        config_changed(ctx);
        break;
    default:
        return CANOPUS_UI_ERR_ARGUMENT;
    }
    s_state.ui = ui;
    return velabeat_render(ctx, ui);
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
    s_state.beats = 0u;
    s_state.bt_frames = 0u;
    s_state.bt_rx = 0u;
    s_state.page = PAGE_ROOT;
    bt_attach(ctx);
    if (ctx->log != 0) ctx->log->info(ctx, "velabeat: active");
    if (ctx->ui == 0) return -1;
    return ctx->ui->set_entry(ctx, &s_entry);
}

static int32_t on_deactivate(const struct canopus_context_v1 *ctx)
{
    if (s_state.playing) (void)send_beat_frame(ctx, 'P');
    s_state.playing = 0u;
    s_state.step = 0u;
    s_state.ui = 0;
    stop_timer(ctx);
    if (ctx->haptics != 0) (void)ctx->haptics->cancel(ctx);
    bt_detach(ctx);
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
    MODULE_NAME, MODULE_VERSION, "", CANOPUS_TARGET_ID,
    on_prepare, on_activate, on_deactivate, on_stop, on_query, 0, 0,
};

CANOPUS_MODULE_ENTRY(s_descriptor)
