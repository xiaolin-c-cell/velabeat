/*
 * host_harness.c — 在 PC 上把 velabeat 的逻辑跑一遍（不需要手环）。
 *
 * 做法：把模块源码直接 include 进来（同一编译单元能碰到 static 描述符），
 * 用一组假的 service 对象冒充 Supervisor 的 ctx：
 *   - haptics 记录每次 vibrate 的时长
 *   - time 记录 timer 的周期，回调由我们自己手动打拍
 *   - kv 用两个变量模拟持久化
 *   - ui 用真实的 runtime/ui/canopus_ui.c + 一个只记录快照的 backend
 *
 * 编译（在 velabeat 目录下）：
 *   clang -std=c11 -Wall -Wextra -Werror -g -O0 \
 *     -I"$SDK/sdk/c" -DCANOPUS_TARGET_ID=\"host\" -DCANOPUS_SUP_CUSTOM_LOADER=1 \
 *     tests/host_harness.c "$SDK/runtime/ui/canopus_ui.c" -o build/host_harness
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "canopus_module_entry.h"
#include "canopus_ui.h"

/* 拿掉模块里的构造函数注册（host 上没有人给它 ctx），但仍保留 s_descriptor */
#undef CANOPUS_MODULE_ENTRY
#define CANOPUS_MODULE_ENTRY(d) \
    __attribute__((unused)) static const void *const velabeat_entry_ref = (const void *)&(d);

#include "../src/velabeat.c"

/* ------------------------------------------------------------------ 假服务 */

static int g_fail;

#define CHECK(cond, what) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", what, __LINE__); g_fail = 1; } \
    else { printf("ok  : %s\n", what); } \
} while (0)

static int g_vib_count;
static uint32_t g_vib_ms[512];
static int g_vib_cancel;

static int g_timer_created, g_timer_started, g_timer_stopped, g_timer_destroyed;
static uint32_t g_timer_interval;
static canopus_timer_callback_t g_timer_cb;
static int g_timer_running;

static int g_kv_tpl, g_kv_bpm;
static int g_kv_writes;

static const struct canopus_ui_entry_v1 *g_entry;

/* haptics */
static int g_vib_unsupported;
static int g_vib_preset_count;
static uint32_t g_vib_preset_last;

static int32_t fb_vibrate(const struct canopus_context_v1 *ctx, uint32_t ms)
{
    (void)ctx;
    if (g_vib_unsupported) return CANOPUS_SVC_ERR_UNSUPPORTED;
    if (g_vib_count < (int)(sizeof(g_vib_ms) / sizeof(g_vib_ms[0]))) g_vib_ms[g_vib_count] = ms;
    g_vib_count++;
    return 0;
}
static int32_t fb_vibrate_pattern(const struct canopus_context_v1 *ctx, const uint16_t *p, uint32_t n)
{ (void)ctx; (void)p; (void)n; return 0; }
static int32_t fb_vibrate_preset(const struct canopus_context_v1 *ctx, uint32_t preset)
{ (void)ctx; g_vib_preset_count++; g_vib_preset_last = preset; return 0; }
static int32_t fb_cancel(const struct canopus_context_v1 *ctx)
{ (void)ctx; g_vib_cancel++; return 0; }

/* time */
static uint32_t fb_monotonic(const struct canopus_context_v1 *ctx) { (void)ctx; return 0u; }
static uint64_t fb_realtime(const struct canopus_context_v1 *ctx) { (void)ctx; return 0u; }
static void fb_sleep(const struct canopus_context_v1 *ctx, uint32_t ms) { (void)ctx; (void)ms; }
static int32_t fb_timer_create(const struct canopus_context_v1 *ctx, uint32_t interval_ms,
                               int periodic, canopus_timer_callback_t cb, void *user_data)
{
    (void)ctx; (void)periodic; (void)user_data;
    g_timer_created++;
    g_timer_interval = interval_ms;
    g_timer_cb = cb;
    return 7;
}
static int32_t fb_timer_start(const struct canopus_context_v1 *ctx, int32_t id)
{ (void)ctx; (void)id; g_timer_started++; g_timer_running = 1; return 0; }
static int32_t fb_timer_stop(const struct canopus_context_v1 *ctx, int32_t id)
{ (void)ctx; (void)id; g_timer_stopped++; g_timer_running = 0; return 0; }
static int32_t fb_timer_destroy(const struct canopus_context_v1 *ctx, int32_t id)
{ (void)ctx; (void)id; g_timer_destroyed++; return 0; }
static int32_t fb_timer_bg(const struct canopus_context_v1 *ctx, int32_t id, int bg)
{ (void)ctx; (void)id; (void)bg; return 0; }

/* kv */
static int32_t fb_kv_get_int(const struct canopus_context_v1 *ctx, const char *key, int32_t def)
{
    (void)ctx;
    if (strcmp(key, "tpl") == 0) return g_kv_tpl;
    if (strcmp(key, "bpm") == 0) return g_kv_bpm;
    return def;
}
static int32_t fb_kv_set_int(const struct canopus_context_v1 *ctx, const char *key, int32_t val)
{
    (void)ctx;
    g_kv_writes++;
    if (strcmp(key, "tpl") == 0) g_kv_tpl = val;
    else if (strcmp(key, "bpm") == 0) g_kv_bpm = val;
    return 0;
}
static int32_t fb_kv_get_str(const struct canopus_context_v1 *ctx, const char *k, char *b, uint32_t n)
{ (void)ctx; (void)k; (void)b; (void)n; return -2; }
static int32_t fb_kv_set_str(const struct canopus_context_v1 *ctx, const char *k, const char *v)
{ (void)ctx; (void)k; (void)v; return 0; }
static int fb_kv_get_bool(const struct canopus_context_v1 *ctx, const char *k, int d)
{ (void)ctx; (void)k; return d; }
static int32_t fb_kv_set_bool(const struct canopus_context_v1 *ctx, const char *k, int v)
{ (void)ctx; (void)k; (void)v; return 0; }
static int32_t fb_kv_remove(const struct canopus_context_v1 *ctx, const char *k)
{ (void)ctx; (void)k; return 0; }
static int32_t fb_kv_clear(const struct canopus_context_v1 *ctx) { (void)ctx; return 0; }

/* bt */
static int g_bt_registered;
static int g_bt_rx_channel;
static canopus_l2_rx_callback_t g_bt_rx_cb;
static int g_bt_link;
static int g_bt_sent_frames;
static char g_bt_last_frame[96];
static uint32_t g_bt_last_len;

static int32_t fb_l2_send(const struct canopus_context_v1 *ctx, uint8_t ch, const void *p, uint16_t n)
{
    (void)ctx;
    if (ch != 0x44u) return -22;
    g_bt_sent_frames++;
    if (n < sizeof(g_bt_last_frame)) {
        memcpy(g_bt_last_frame, p, n);
        g_bt_last_len = n;
        g_bt_last_frame[n] = '\0';
    }
    return 0;
}
static int32_t fb_l2_register_rx(const struct canopus_context_v1 *ctx, uint8_t ch, canopus_l2_rx_callback_t cb, void *ud)
{
    (void)ctx; (void)ud;
    if (ch != 0x44u) return -22;
    if (cb == 0) { g_bt_registered = 0; g_bt_rx_cb = 0; return 0; }
    g_bt_registered = 1;
    g_bt_rx_channel = ch;
    g_bt_rx_cb = cb;
    return 0;
}
static int fb_bt_is_connected(const struct canopus_context_v1 *ctx) { (void)ctx; return g_bt_link; }
static uint32_t fb_bt_adapter_state(const struct canopus_context_v1 *ctx) { (void)ctx; return 4u; }

/* connect */
static int g_connect_listening;   /* 本模块是否已 listen */
static int g_connect_remote;      /* 手机侧有没有插件在听：0/1 */
static int g_connect_sent;
static char g_connect_last_frame[96];

static int32_t fb_connect_send(const struct canopus_context_v1 *ctx, uint32_t kind, const void *data, uint32_t len)
{
    (void)ctx; (void)kind;
    g_connect_sent++;
    if (len < sizeof(g_connect_last_frame)) {
        memcpy(g_connect_last_frame, data, len);
        g_connect_last_frame[len] = '\0';
    }
    return 0;
}
static int32_t fb_connect_listen(const struct canopus_context_v1 *ctx, canopus_connect_callback_t cb, void *ud)
{
    (void)ctx; (void)ud;
    g_connect_listening = (cb != 0) ? 1 : 0;
    return 0;
}
static int fb_connect_remote_listening(const struct canopus_context_v1 *ctx) { (void)ctx; return g_connect_remote; }

/* services 表：声明 time(v2) / connect(v1) 组可用 */
static struct canopus_services_v1 g_services;

static void init_services(struct canopus_context_v1 *ctx)
{
    memset(&g_services, 0, sizeof(g_services));
    g_services.struct_size = sizeof(g_services);
    g_services.group_version[CANOPUS_SVC_TIME] = 2u;
    g_services.group_version[CANOPUS_SVC_CONNECT] = 1u;
    g_services.group_version[CANOPUS_SVC_BLUETOOTH] = 1u;
    ctx->services = &g_services;
}

/* log */
static void fb_log(const struct canopus_context_v1 *ctx, uint32_t level, const char *message)
{ (void)ctx; (void)level; (void)message; }
static void fb_log_i(const struct canopus_context_v1 *ctx, const char *m) { fb_log(ctx, 0u, m); }
static void fb_log_w(const struct canopus_context_v1 *ctx, const char *m) { fb_log(ctx, 1u, m); }
static void fb_log_e(const struct canopus_context_v1 *ctx, const char *m) { fb_log(ctx, 2u, m); }
static void fb_log_d(const struct canopus_context_v1 *ctx, const char *m) { fb_log(ctx, 3u, m); }

/* ui：真实 runtime 建树 + 只记快照的 backend */
static struct canopus_ui_snapshot_v1 g_snapshot;
static uint32_t g_apply_count;

static int32_t fb_apply(void *cookie, const struct canopus_ui_snapshot_v1 *snapshot)
{
    (void)cookie;
    g_snapshot = *snapshot;
    g_apply_count++;
    return 0;
}
static int32_t fb_backend_control(void *cookie, uint32_t gen, uint32_t key,
                                  uint32_t op, int32_t a, int32_t b, void *out)
{ (void)cookie; (void)gen; (void)key; (void)op; (void)a; (void)b; (void)out; return -38; }

static int32_t fb_ui_control(struct canopus_ui_context_v1 *ui, uint32_t gen, uint32_t key,
                             uint32_t op, int32_t a, int32_t b, void *out)
{ (void)ui; (void)gen; (void)key; (void)op; (void)a; (void)b; (void)out; return -38; }

static int32_t fb_set_entry(const struct canopus_context_v1 *ctx, const struct canopus_ui_entry_v1 *entry)
{ (void)ctx; g_entry = entry; return 0; }
static int32_t fb_close_page(const struct canopus_context_v1 *ctx) { (void)ctx; return 0; }
static int32_t fb_route(const struct canopus_context_v1 *ctx, uint32_t route) { (void)ctx; (void)route; return -38; }
static int32_t fb_post(const struct canopus_context_v1 *ctx, canopus_ui_task_fn cb, void *data)
{ (void)ctx; (void)cb; (void)data; return 0; }

int main(void)
{
    static const struct canopus_haptics_obj haptics = { fb_vibrate, fb_vibrate_pattern, fb_vibrate_preset, fb_cancel };
    static const struct canopus_time_obj timers = { fb_monotonic, fb_realtime, fb_sleep, fb_timer_create,
        fb_timer_start, fb_timer_stop, fb_timer_destroy, fb_timer_bg };
    static const struct canopus_kv_obj kv = { fb_kv_get_int, fb_kv_set_int, fb_kv_get_str, fb_kv_set_str,
        fb_kv_get_bool, fb_kv_set_bool, fb_kv_remove, fb_kv_clear };
    static const struct canopus_log_obj logger = { fb_log, fb_log_i, fb_log_w, fb_log_e, fb_log_d };
    static const struct canopus_ui_obj ui = {
        canopus_ui_context_capabilities, canopus_ui_tree_begin, canopus_ui_tree_commit,
        canopus_ui_tree_abort, canopus_ui_end, canopus_ui_navigation_page, canopus_ui_section,
        canopus_ui_text, canopus_ui_status_row, canopus_ui_button, canopus_ui_action_row,
        canopus_ui_switch_row, canopus_ui_navigation_header, canopus_ui_component,
        canopus_ui_node_set_style, canopus_ui_node_set_layout, fb_set_entry, fb_close_page,
        fb_route, canopus_ui_node_set_visual, fb_ui_control, fb_post
    };
    static const struct canopus_bluetooth_obj bt = {
        fb_l2_send, fb_l2_register_rx, fb_bt_is_connected, fb_bt_adapter_state };
    static const struct canopus_connect_obj connect = {
        fb_connect_send, fb_connect_listen, fb_connect_remote_listening };
    static const struct canopus_ui_backend_v1 backend = {
        sizeof(backend), CANOPUS_UI_ABI_MAJOR, CANOPUS_UI_ABI_MINOR, 0u, fb_apply, fb_backend_control };
    struct canopus_ui_context_v1 uictx;
    struct canopus_ui_event_v1 ev;
    struct canopus_context_v1 ctx;
    int i, beats_before;

    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = sizeof(ctx);
    ctx.abi = ((uint32_t)CANOPUS_ABI_MAJOR << 16) | CANOPUS_ABI_MINOR;
    ctx.target_id = "host";
    ctx.module_id = "velabeat";
    ctx.haptics = &haptics;
    ctx.time = &timers;
    ctx.kv = &kv;
    ctx.log = &logger;
    ctx.ui = &ui;
    ctx.bt = &bt;
    ctx.connect = &connect;
    init_services(&ctx);

    canopus_ui_context_init(&uictx, &backend, 0, 0, 0);

    /* 1. 激活 → 注册页面 */
    g_kv_tpl = 0;
    g_kv_bpm = 120;
    CHECK(s_descriptor.activate(&ctx) == 0, "activate 返回 0");
    CHECK(g_entry != 0, "activate 里调用了 ui->set_entry");
    CHECK(strcmp(g_entry->label, "触觉节拍") == 0, "页面标签是「触觉节拍」");

    /* 2. 打开页面：主页 10 个节点（1 页 + 状态 + 开关 + 敲一下 + 状态 + 状态 + 慢 + 快 + 蓝牙 + 更多） */
    CHECK(g_entry->on_open(&ctx, &uictx, 0) == CANOPUS_UI_OK, "on_open 提交了首棵树");
    CHECK(g_apply_count == 1, "backend 收到 1 次快照");
    CHECK(g_snapshot.node_count == 10, "页面共 10 个节点");
    CHECK(g_snapshot.nodes[0].key == 1u, "根节点是 navigation_page");

    /* 3. 打开播放开关 → 建 timer，拍距 = 60000/120 = 500ms */
    memset(&ev, 0, sizeof(ev));
    ev.struct_size = sizeof(ev);
    ev.event_id = EV_PLAY;
    ev.type = CANOPUS_UI_EVENT_VALUE_CHANGED;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "开关事件被处理");
    CHECK(g_timer_created == 1 && g_timer_running, "播放后 timer 已创建并启动");
    CHECK(g_timer_interval == 500u, "120 BPM → 500ms 一拍");

    /* 4. 手动打 4 拍：脉冲模板 S.S.S.S. → 两下短振（20ms） */
    beats_before = g_vib_count;
    for (i = 0; i < 4; i++) g_timer_cb(&ctx, 7, 0);
    CHECK(g_vib_count - beats_before == 2, "4 拍里有 2 下短振");
    CHECK(g_vib_ms[beats_before] == 20u && g_vib_ms[beats_before + 1] == 20u, "短振时长 20ms");
    CHECK(g_vib_preset_count == 0, "vibrate 可用时不走预设");

    /* 5. 切到心跳（L..S....L..S....）→ 4 拍里应是长振 120ms + 短振 20ms */
    ev.event_id = EV_NEXT;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "下一个节奏");
    beats_before = g_vib_count;
    for (i = 0; i < 4; i++) g_timer_cb(&ctx, 7, 0);
    CHECK(g_vib_ms[beats_before] == 120u, "心跳第一拍是长振 120ms");
    CHECK(g_vib_count - beats_before == 2, "心跳 4 拍里振 2 下");
    CHECK(g_vib_ms[beats_before + 1] == 20u, "心跳第二下是短振");

    /* 6. 提速到 125 BPM → timer 重建，拍距 480ms，配置写回 kv */
    ev.event_id = EV_FASTER;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "快一点");
    CHECK(g_kv_bpm == 125, "bpm 写进了 kv");
    CHECK(g_timer_interval == 60000u / 125u, "新拍距跟着 BPM 变");
    CHECK(g_timer_running, "改速度时 timer 仍在跑");

    /* 7. 关掉开关 → timer 停、马达 cancel */
    ev.event_id = EV_PLAY;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "关掉播放");
    CHECK(!g_timer_running && g_vib_cancel > 0, "停止时停表并 cancel 马达");

    /* 8. 反激活 → 清 entry、存 kv */
    CHECK(s_descriptor.deactivate(&ctx) == 0, "deactivate 返回 0");
    CHECK(g_entry == 0, "deactivate 里清掉了页面入口");
    CHECK(g_kv_writes >= 2, "配置写回过 kv");

    /* 9. 蓝牙：activate 应注册 0x44 接收 + connect 监听 */
    CHECK(s_descriptor.activate(&ctx) == 0, "再次 activate 返回 0");
    CHECK(g_bt_registered == 1 && g_bt_rx_channel == 0x44, "注册了 L2 模块通道 0x44 的接收");
    CHECK(g_connect_listening == 1, "connect->listen 已调用");

    /* 10. 主页 10 个节点（状态 / 播放 / 敲 / 状态 / 状态 / 慢 / 快 / 蓝牙 / 更多设置） */
    CHECK(g_entry->on_open(&ctx, &uictx, 0) == CANOPUS_UI_OK, "on_open 第 2 次提交树");
    CHECK(g_snapshot.node_count == 10, "主页 10 个节点");
    CHECK(g_snapshot.nodes[g_snapshot.node_count - 1].key == 10u, "最后一个节点是「更多设置」");

    /* 11. 打开蓝牙节拍（更多设置里 EV_BT_SEND 开关）→ 发一拍 */
    /* 此时 s_state.bpm 应为 125（EE_FASTER 之后），确认一次 */
    CHECK(s_state.bpm == 125, "当前 bpm 是 125");
    ev.event_id = EV_BT_SEND;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "蓝牙节拍开关");
    /* 打开更多设置页 → 8 个节点 */
    ev.event_id = EV_BT_ROLE;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "切到更多设置页");
    CHECK(g_snapshot.node_count == 8, "更多设置页 8 个节点");
    /* 回到主页并打开播放 → 走 10 拍，应发 10 帧 L2 文本 */
    ev.event_id = EV_BT_ROLE;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "切回主页");
    ev.event_id = EV_PLAY;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "再次播放");
    {
        int before = g_bt_sent_frames;
        for (i = 0; i < 10; i++) g_timer_cb(&ctx, 7, 0);
        CHECK(g_bt_sent_frames - before == 10, "10 拍发了 10 帧蓝牙文本");
        CHECK(strncmp(g_bt_last_frame, "V1,", 3) == 0 && g_bt_last_len > 6, "帧头是 V1,<tpl>,<bpm>,<beat>");
    }

    /* 12. 手机来的指令：+ → bpm+5; P → 停; N → 下一个模板 */
    {
        char cmd[4];
        memcpy(cmd, "+", 1);
        g_bt_rx_cb(&ctx, 0x44, cmd, 1, 0);
        CHECK(s_state.bpm == 130, "手机 + 指令让 bpm 变 130");
        memcpy(cmd, "P", 1);
        g_bt_rx_cb(&ctx, 0x44, cmd, 1, 0);
        CHECK(!g_timer_running, "手机 P 指令停表");
    }

    /* 13. 反激活：撤销 L2 注册、清监听 */
    CHECK(s_descriptor.deactivate(&ctx) == 0, "第三次 deactivate");
    CHECK(g_bt_registered == 0, "deactivate 里撤销了 L2 注册");
    CHECK(g_connect_listening == 0, "deactivate 里清了 connect 监听");

    /* 14. 手环 10 振动回退：vibrate 返回 ERR_UNSUPPORTED → 走 CLICK 预设
     * 当前模板是心跳（L..S....），4 拍里长拍强 2 次 + 短拍 1 次 = 3 次预设点击 */
    CHECK(s_descriptor.activate(&ctx) == 0, "第 4 次 activate 返回 0");
    g_vib_unsupported = 1;
    g_vib_preset_count = 0;
    g_vib_preset_last = 0;
    beats_before = g_vib_count;
    ev.event_id = EV_PLAY;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "回退测试里开始播放");
    CHECK(g_timer_running, "回退测试里 timer 已启动");
    for (i = 0; i < 4; i++) g_timer_cb(&ctx, 7, 0);
    CHECK(g_vib_count - beats_before == 0, "vibrate 不支持时没有成功调用记录");
    CHECK(g_vib_preset_count == 3, "心跳 4 拍走了 3 次 CLICK 预设（强拍 2 次 + 弱拍 1 次）");
    CHECK(g_vib_preset_last == CANOPUS_HAPTIC_CLICK, "预设就是 CANOPUS_HAPTIC_CLICK");
    ev.event_id = EV_PLAY;
    CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "回退测试里停止播放");
    {
        /* 敲一下对齐也走同一条回退路径 */
        int before = g_vib_preset_count;
        ev.event_id = EV_TAP;
        CHECK(g_entry->on_event(&ctx, &uictx, &ev, 0) == CANOPUS_UI_OK, "回退测试里敲一下");
        CHECK(g_vib_preset_count - before == 1, "敲一下走 1 次 CLICK 预设");
    }
    g_vib_unsupported = 0;
    CHECK(s_descriptor.deactivate(&ctx) == 0, "第 4 次 deactivate");

    printf(g_fail ? "\nHOST HARNESS: FAILED\n" : "\nHOST HARNESS: ALL PASS\n");
    return g_fail;
}
