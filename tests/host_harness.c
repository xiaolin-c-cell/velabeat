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
static int32_t fb_vibrate(const struct canopus_context_v1 *ctx, uint32_t ms)
{
    (void)ctx;
    if (g_vib_count < (int)(sizeof(g_vib_ms) / sizeof(g_vib_ms[0]))) g_vib_ms[g_vib_count] = ms;
    g_vib_count++;
    return 0;
}
static int32_t fb_vibrate_pattern(const struct canopus_context_v1 *ctx, const uint16_t *p, uint32_t n)
{ (void)ctx; (void)p; (void)n; return 0; }
static int32_t fb_vibrate_preset(const struct canopus_context_v1 *ctx, uint32_t preset)
{ (void)ctx; (void)preset; return 0; }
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

    canopus_ui_context_init(&uictx, &backend, 0, 0, 0);

    /* 1. 激活 → 注册页面 */
    g_kv_tpl = 0;
    g_kv_bpm = 120;
    CHECK(s_descriptor.activate(&ctx) == 0, "activate 返回 0");
    CHECK(g_entry != 0, "activate 里调用了 ui->set_entry");
    CHECK(strcmp(g_entry->label, "触觉节拍") == 0, "页面标签是「触觉节拍」");

    /* 2. 打开页面：树里有 9 个节点（1 页 + 1 开关 + 3 状态 + 4 动作行） */
    CHECK(g_entry->on_open(&ctx, &uictx, 0) == CANOPUS_UI_OK, "on_open 提交了首棵树");
    CHECK(g_apply_count == 1, "backend 收到 1 次快照");
    CHECK(g_snapshot.node_count == 9, "页面共 9 个节点");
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

    printf(g_fail ? "\nHOST HARNESS: FAILED\n" : "\nHOST HARNESS: ALL PASS\n");
    return g_fail;
}
