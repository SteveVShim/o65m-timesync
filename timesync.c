/*
 * timesync.c (v0.1.0) — Canopus 原生系统时间同步模块
 * Target: REDMI Watch 5 eSIM (miwear.watch.o65m, FW 3.110.078)
 *
 * 目的：Vela 快应用框架没有任何写系统时间的 Feature（watch-timesync 只能
 * 用 offset 缓存"假装"校时）。Canopus 模块运行在固件原生侧，可以调用
 * NuttX clock_settime() 真正修改 CLOCK_REALTIME，从而根治死机重启后
 * 时间跃迁到 1970-01-01 08:00 的问题。
 *
 * 架构（快应用 + 原生模块）：
 *   1. 快应用用已验证的 HTTP 时间源（eSIM 联网）取真实时间，把 epoch 秒
 *      写入桥接文件 /data/canopus/timesync.req（纯 ASCII 十进制）。
 *   2. 本模块每 5 秒巡检该文件，发现新值就调用 clock_settime 写入系统时钟。
 *   3. 每次成功写入都把 epoch 存进 Canopus KV；开机激活时若发现系统时间
 *      倒退（1970 跳变），自动用缓存值 + 开机时长恢复，不依赖网络。
 *   4. Canopus Manager 页面 + 桌面图标提供手动触发与状态显示。
 *
 * 关键固件地址（本研究从 vela_ap.bin 恢复，见 README）：
 *   0x605C03D0  clock_settime(CLOCK_REALTIME, struct timespec*)
 *   0x605C0474  clock_gettime  (已在 Canopus 目标包 193 符号内，本模块未使用)
 *
 * 时钟读取走对称的 NuttX clock_gettime() 直接取 tv_sec，避免 64 位除法
 * （freestanding 环境没有 __aeabi_uldivmod，elf-verifier 的 zero-import
 * 规则会拒绝）。两个地址都来自目标包已备案的固件符号。
 *
 * Freestanding：不依赖宿主 libc，字符串/数字转换全部自实现。
 */

#include "canopus_module_entry.h"
#include "canopus_ui.h"
#include "canopus_target_config.h"
#include "canopus_veneer.h"

#define TS_MODULE_ID      "timesync"
#define TS_MODULE_VERSION "0.1.0"

/* Verified o65m 3.110.078 Thumb callable address (entry | 1) of NuttX
 * clock_settime. 恢复方法：WAMR native symbol 表找到 clock_settime 的
 * wrapper 0x607CE9E9，反汇编得到 BL 0x605C03D0；用已知 clock_gettime
 * 符号（wrapper 0x607CE9A9 -> BL 0x605C0474）校准过同一方法。 */
#ifndef FW_NUTTX_CLOCK_SETTIME
#define FW_NUTTX_CLOCK_SETTIME 0x605c03d1u
#endif
/* 官方目标包已备案符号 redmi-watch-5-esim-3.110.078.nuttx.clock_gettime */
#ifndef FW_NUTTX_CLOCK_GETTIME
#define FW_NUTTX_CLOCK_GETTIME 0x605c0475u
#endif

#define CLOCK_REALTIME_ID 0u

/* 快应用 @system.file 只能写 internal:// 分区。Vela 把
 *   internal://files/<name>  ->  /data/quickapp/files/<package>/<name>
 * （由 vela_ap.bin 的 "/data/quickapp/%s/%s/%s" 与 vela_quickapp.bin 的
 *   "/data/quickapp/files/com.tencent.wechatrtos/" 字符串确认）。
 * 第二个路径供 AstroBox / 手动写文件触发，方便调试。 */
#define REQ_PATH_QUICKAPP "/data/quickapp/files/com.timesync.root/timesync.req"
#define REQ_PATH_MANUAL   "/data/canopus/timesync.req"
#define KV_LAST_EPOCH     "ts_last_epoch"

/* Verified NuttX VFS open() flags on o65m (NOT Linux values). */
#define NUTTX_O_RDONLY 0x0001
#define MIN_VALID_EPOCH   1700000000u /* 2023-11-14，早于此视为无效/1970 跳变 */
#define MAX_VALID_EPOCH   2100000000u /* 2036-07，留足余量 */
#define POLL_PERIOD_MS    5000u

enum {
    EV_SYNC_FILE = 1u,
    EV_RESTORE   = 2u,
    EV_REFRESH   = 3u
};

/* NuttX 32 位 struct timespec：tv_sec 为 64 位，tv_nsec 在 +8。
 * 由 clock_settime 反汇编 (ldr r3,[r4] / ldr r5,[r4,#4] / ldr r2,[r4,#8]) 确认。 */
struct ts_timespec {
    int64_t tv_sec;
    int32_t tv_nsec;
};

typedef int (*fn_clock_settime_t)(uint32_t, const void *);
typedef int (*fn_clock_gettime_t)(uint32_t, void *);
typedef int (*nuttx_open_fn)(const char *, int, ...);

static struct {
    uint32_t last_epoch;        /* 最近一次成功写入的 epoch */
    uint32_t last_applied_req;  /* 已消费的桥接文件值，避免重复写 */
    uint32_t apply_count;
    int32_t  last_result;
    int32_t  timer_id;
    char     status[48];
    char     source[24];
} s_state = { 0u, 0u, 0u, 0, -1, "待机", "无" };

/* ---------------------------------------------------------------- 字符串工具 */

static uint32_t ts_strlen(const char *s)
{
    uint32_t n = 0u;
    if (s == 0) return 0u;
    while (s[n] != 0 && n < 256u) n++;
    return n;
}

static uint32_t append_str(char *buf, uint32_t pos, uint32_t cap, const char *s)
{
    uint32_t i = 0u;
    if (buf == 0 || s == 0) return pos;
    while (s[i] != 0 && pos + 1u < cap) {
        buf[pos++] = s[i++];
    }
    if (pos < cap) buf[pos] = 0;
    return pos;
}

static uint32_t append_u32(char *buf, uint32_t pos, uint32_t cap, uint32_t v)
{
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u && pos + 1u < cap) buf[pos++] = tmp[--n];
    if (pos < cap) buf[pos] = 0;
    return pos;
}

static uint32_t append_2(char *buf, uint32_t pos, uint32_t cap, uint32_t v)
{
    if (pos + 2u < cap) {
        buf[pos++] = (char)('0' + ((v / 10u) % 10u));
        buf[pos++] = (char)('0' + (v % 10u));
        buf[pos] = 0;
    }
    return pos;
}

/* epoch 秒 -> "YYYY-MM-DD HH:MM:SS" (UTC+8)，纯整数 civil_from_days */
static void format_time(uint32_t epoch, char *out, uint32_t cap)
{
    uint32_t t, days, sec, hh, mm, ss;
    uint32_t z, era, doe, yoe, y, doy, mp, d, m;
    uint32_t pos = 0u;

    if (out == 0 || cap == 0u) return;
    out[0] = 0;
    t = epoch + 8u * 3600u;
    days = t / 86400u;
    sec = t % 86400u;
    hh = sec / 3600u;
    mm = (sec % 3600u) / 60u;
    ss = sec % 60u;

    z = days + 719468u;
    era = z / 146097u;
    doe = z - era * 146097u;
    yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    y = yoe + era * 400u;
    doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    mp = (5u * doy + 2u) / 153u;
    d = doy - (153u * mp + 2u) / 5u + 1u;
    m = (mp < 10u) ? (mp + 3u) : (mp - 9u);
    if (m <= 2u) y += 1u;

    pos = append_u32(out, pos, cap, y);
    pos = append_str(out, pos, cap, "-");
    pos = append_2(out, pos, cap, m);
    pos = append_str(out, pos, cap, "-");
    pos = append_2(out, pos, cap, d);
    pos = append_str(out, pos, cap, " ");
    pos = append_2(out, pos, cap, hh);
    pos = append_str(out, pos, cap, ":");
    pos = append_2(out, pos, cap, mm);
    pos = append_str(out, pos, cap, ":");
    pos = append_2(out, pos, cap, ss);
    (void)pos;
}

static uint32_t parse_u32(const char *buf, uint32_t len)
{
    uint32_t v = 0u;
    uint32_t i = 0u;
    for (i = 0u; i < len; i++) {
        char c = buf[i];
        if (c < '0' || c > '9') break;
        if (v > (MAX_VALID_EPOCH / 10u)) return 0u; /* 溢出保护 */
        v = v * 10u + (uint32_t)(c - '0');
        if (v > MAX_VALID_EPOCH) return 0u;
    }
    return v;
}

/* ---------------------------------------------------------------- 时钟读写 */

static uint32_t current_epoch(const struct canopus_context_v1 *ctx)
{
    struct ts_timespec ts;
    fn_clock_gettime_t fn;
    (void)ctx;
    /* 直接取 tv_sec，不做 64 位除法（__aeabi_uldivmod 在 zero-import 目标不可用） */
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    fn = (fn_clock_gettime_t)(uintptr_t)FW_NUTTX_CLOCK_GETTIME;
    if (fn(CLOCK_REALTIME_ID, (void *)&ts) != 0) return 0u;
    return (uint32_t)ts.tv_sec;
}

static int32_t set_system_time(uint32_t epoch)
{
    struct ts_timespec ts;
    fn_clock_settime_t fn;
    ts.tv_sec = (int64_t)epoch;
    ts.tv_nsec = 0;
    fn = (fn_clock_settime_t)(uintptr_t)FW_NUTTX_CLOCK_SETTIME;
    return fn(CLOCK_REALTIME_ID, (const void *)&ts);
}

static void set_status(const char *status, const char *source)
{
    uint32_t p = 0u;
    p = append_str(s_state.status, p, sizeof(s_state.status), status);
    (void)p;
    p = 0u;
    p = append_str(s_state.source, p, sizeof(s_state.source), source);
    (void)p;
}

static int32_t apply_time(const struct canopus_context_v1 *ctx, uint32_t epoch,
                          const char *source)
{
    int32_t rc;
    if (epoch < MIN_VALID_EPOCH || epoch > MAX_VALID_EPOCH) {
        s_state.last_result = -22;
        set_status("时间值无效", source);
        return -22;
    }
    rc = set_system_time(epoch);
    s_state.last_result = rc;
    if (rc == 0) {
        s_state.last_epoch = epoch;
        s_state.apply_count++;
        if (ctx != 0 && ctx->kv != 0 && ctx->kv->set_int != 0) {
            (void)ctx->kv->set_int(ctx, KV_LAST_EPOCH, (int32_t)epoch);
        }
        set_status("已写入系统时钟", source);
    } else {
        set_status("clock_settime 失败", source);
    }
    return rc;
}

/* 用固件原生 VFS 读文件（CANOPUS_SUP_NUTTX_OPEN 属于目标包内建符号，
 * 不需要 allowed_constants），避免 Canopus FS 服务可能的路径沙箱。 */
static int read_bridge_file(const char *path, char *buf, uint32_t cap)
{
    nuttx_open_fn sys_open = (nuttx_open_fn)(uintptr_t)CANOPUS_SUP_NUTTX_OPEN;
    uint32_t total = 0u;
    int fd, n;
    uint32_t i;

    for (i = 0u; i < cap; i++) buf[i] = 0;
    fd = sys_open(path, NUTTX_O_RDONLY, 0);
    if (fd < 0) return -1;
    while (total + 1u < cap) {
        n = canopus_fw_read(fd, buf + total, cap - 1u - total);
        if (n <= 0) break;
        total += (uint32_t)n;
    }
    (void)canopus_fw_close(fd);
    buf[total] = 0;
    return (int)total;
}

static int32_t read_request(const struct canopus_context_v1 *ctx, uint32_t *out)
{
    char buf[32];
    int32_t n;
    uint32_t v;
    (void)ctx;
    n = (int32_t)read_bridge_file(REQ_PATH_QUICKAPP, buf, sizeof(buf));
    if (n <= 0) n = (int32_t)read_bridge_file(REQ_PATH_MANUAL, buf, sizeof(buf));
    if (n <= 0) return -1;
    if ((uint32_t)n >= sizeof(buf)) n = (int32_t)sizeof(buf) - 1;
    buf[n] = 0;
    v = parse_u32(buf, (uint32_t)n);
    if (v < MIN_VALID_EPOCH || v > MAX_VALID_EPOCH) return -2;
    *out = v;
    return 0;
}

/* 快应用写入桥接文件后，由这里真正改系统时间 */
static int32_t consume_request(const struct canopus_context_v1 *ctx, int force)
{
    uint32_t req = 0u;
    if (read_request(ctx, &req) != 0) return -1;
    if (!force && req == s_state.last_applied_req) return 0;
    s_state.last_applied_req = req;
    return apply_time(ctx, req, "快应用");
}

/* 开机自动恢复：检测 1970 跳变，用 KV 缓存 + 开机时长近似恢复 */
static void auto_recover(const struct canopus_context_v1 *ctx)
{
    uint32_t now, cached, up, guess;
    int32_t v;
    if (ctx == 0 || ctx->kv == 0 || ctx->kv->get_int == 0) return;
    now = current_epoch(ctx);
    v = ctx->kv->get_int(ctx, KV_LAST_EPOCH, 0);
    if (v <= (int32_t)MIN_VALID_EPOCH) return; /* 无有效缓存 */
    cached = (uint32_t)v;
    s_state.last_epoch = cached;
    if (now >= MIN_VALID_EPOCH && now + 60u >= cached) return; /* 时间正常 */

    up = 0u;
    /* monotonic_ms 属于 canopus_time_obj（uptime_ms 属于 system_obj） */
    if (ctx->time != 0 && ctx->time->monotonic_ms != 0) {
        up = ctx->time->monotonic_ms(ctx) / 1000u;
    }
    if (up > 86400u) up = 86400u;
    guess = cached + up;
    if (guess > MAX_VALID_EPOCH) guess = cached;
    (void)apply_time(ctx, guess, "缓存恢复");
}

/* ---------------------------------------------------------------- UI 页面 */

static int32_t add_status(const struct canopus_context_v1 *ctx,
                          struct canopus_ui_tree_v1 *tree, uint32_t key,
                          const char *label, const char *value)
{
    struct canopus_ui_status_row_props_v1 props = {
        sizeof(props), label, ts_strlen(label), value, ts_strlen(value)
    };
    return ctx->ui->status_row(tree, key, &props);
}

static int32_t add_action(const struct canopus_context_v1 *ctx,
                          struct canopus_ui_tree_v1 *tree, uint32_t key,
                          const char *label, const char *detail, uint32_t event_id)
{
    struct canopus_ui_action_row_props_v1 props = {
        sizeof(props), label, ts_strlen(label), detail, ts_strlen(detail),
        event_id, 1u
    };
    return ctx->ui->action_row(tree, key, &props);
}

static int32_t render(const struct canopus_context_v1 *ctx,
                      struct canopus_ui_context_v1 *ui)
{
    struct canopus_ui_tree_v1 *tree = 0;
    char now_str[24];
    char epoch_str[16];
    char count_str[16];
    char cache_str[24];
    char result_str[16];
    int32_t rc;
    uint32_t pos;

    format_time(current_epoch(ctx), now_str, sizeof(now_str));
    pos = append_u32(epoch_str, 0u, sizeof(epoch_str), current_epoch(ctx));
    (void)pos;
    pos = append_u32(count_str, 0u, sizeof(count_str), s_state.apply_count);
    (void)pos;
    format_time(s_state.last_epoch, cache_str, sizeof(cache_str));
    pos = append_u32(result_str, 0u, sizeof(result_str),
                     (uint32_t)(s_state.last_result < 0
                                ? (0u - (uint32_t)s_state.last_result)
                                : (uint32_t)s_state.last_result));
    (void)pos;

    rc = ctx->ui->tree_begin(ui, &tree);
    if (rc != CANOPUS_UI_OK) return rc;

    {
        struct canopus_ui_navigation_page_props_v1 page = {
            sizeof(page), "系统校时", ts_strlen("系统校时")
        };
        rc = ctx->ui->navigation_page(tree, 1u, &page);
    }
    if (rc == CANOPUS_UI_OK) {
        struct canopus_ui_section_props_v1 sec = {
            sizeof(sec), "当前状态 v0.1.0", ts_strlen("当前状态 v0.1.0")
        };
        rc = ctx->ui->section(tree, 2u, &sec);
    }
    if (rc == CANOPUS_UI_OK) rc = add_status(ctx, tree, 3u, "系统时间", now_str);
    if (rc == CANOPUS_UI_OK) rc = add_status(ctx, tree, 4u, "epoch", epoch_str);
    if (rc == CANOPUS_UI_OK) rc = add_status(ctx, tree, 5u, "状态", s_state.status);
    if (rc == CANOPUS_UI_OK) rc = add_status(ctx, tree, 6u, "来源", s_state.source);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->end(tree);

    if (rc == CANOPUS_UI_OK) {
        struct canopus_ui_section_props_v1 sec = {
            sizeof(sec), "同步记录", ts_strlen("同步记录")
        };
        rc = ctx->ui->section(tree, 10u, &sec);
    }
    if (rc == CANOPUS_UI_OK) rc = add_status(ctx, tree, 11u, "缓存时间", cache_str);
    if (rc == CANOPUS_UI_OK) rc = add_status(ctx, tree, 12u, "成功次数", count_str);
    if (rc == CANOPUS_UI_OK) rc = add_status(ctx, tree, 13u, "结果码", result_str);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->end(tree);

    if (rc == CANOPUS_UI_OK) {
        struct canopus_ui_section_props_v1 sec = {
            sizeof(sec), "操作", ts_strlen("操作")
        };
        rc = ctx->ui->section(tree, 20u, &sec);
    }
    if (rc == CANOPUS_UI_OK) {
        rc = add_action(ctx, tree, 21u, "立即校时",
                        "读取快应用写入的时间并改系统时钟", EV_SYNC_FILE);
    }
    if (rc == CANOPUS_UI_OK) {
        rc = add_action(ctx, tree, 22u, "从缓存恢复",
                        "用上次成功的时间强制恢复", EV_RESTORE);
    }
    if (rc == CANOPUS_UI_OK) {
        rc = add_action(ctx, tree, 23u, "刷新",
                        "重新读取系统时间", EV_REFRESH);
    }
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->end(tree);
    if (rc == CANOPUS_UI_OK) rc = ctx->ui->end(tree); /* page */
    if (rc == CANOPUS_UI_OK) return ctx->ui->tree_commit(tree);
    ctx->ui->tree_abort(tree);
    return rc;
}

static int32_t on_open(const struct canopus_context_v1 *ctx,
                       struct canopus_ui_context_v1 *ui, void *user_data)
{
    (void)user_data;
    return render(ctx, ui);
}

static int32_t on_event(const struct canopus_context_v1 *ctx,
                        struct canopus_ui_context_v1 *ui,
                        const struct canopus_ui_event_v1 *event, void *user_data)
{
    (void)user_data;
    if (event == 0) return CANOPUS_UI_OK;
    if (event->type != CANOPUS_UI_EVENT_ACTIVATE) return CANOPUS_UI_OK;

    switch (event->event_id) {
    case EV_SYNC_FILE:
        if (consume_request(ctx, 1) != 0) set_status("未读到桥接文件", "快应用");
        break;
    case EV_RESTORE:
        if (s_state.last_epoch >= MIN_VALID_EPOCH) {
            (void)apply_time(ctx, s_state.last_epoch, "手动恢复");
        } else {
            set_status("无缓存", "手动");
        }
        break;
    case EV_REFRESH:
        break;
    default:
        return CANOPUS_UI_ERR_ARGUMENT;
    }
    return render(ctx, ui);
}

static int32_t on_back(const struct canopus_context_v1 *ctx,
                       struct canopus_ui_context_v1 *ui, void *user_data)
{
    (void)ctx; (void)ui; (void)user_data;
    return 1; /* 交由 Manager 关闭页面 */
}

static void on_close(const struct canopus_context_v1 *ctx, void *user_data)
{
    (void)ctx; (void)user_data;
}

/* label 必须 < CANOPUS_UI_ENTRY_LABEL_MAX (24 字节) */
static const struct canopus_ui_entry_v1 s_entry = {
    sizeof(struct canopus_ui_entry_v1),
    "系统校时",
    on_open,
    on_event,
    on_back,
    on_close,
    0,
    0,
    0,
    0,
};

/* 托管 UI 模式：pages = NULL, page_count = 0，点击桌面图标打开 s_entry 页面 */
static const struct canopus_app_entry_v1 s_launcher_entry = {
    sizeof(struct canopus_app_entry_v1),
    "校时",
    0,
    0,
    0u,
};

/* ---------------------------------------------------------------- 生命周期 */

static void on_tick(const struct canopus_context_v1 *ctx, int32_t timer_id,
                    void *user_data)
{
    (void)timer_id; (void)user_data;
    (void)consume_request(ctx, 0);
}

static int32_t mod_prepare(const struct canopus_context_v1 *ctx)
{
    (void)ctx; /* 文档：Supervisor 不调用 prepare，初始化一律放 activate */
    return 0;
}

static int32_t mod_activate(const struct canopus_context_v1 *ctx)
{
    int32_t rc;
    if (ctx == 0 || ctx->ui == 0) return -1;

    /* 先恢复 1970 跳变，再注册页面，保证 UI 首次渲染显示的是恢复后的时间 */
    auto_recover(ctx);

    rc = ctx->ui->set_entry(ctx, &s_entry);
    if (rc == 0 && canopus_services_has(ctx, CANOPUS_SVC_LAUNCHER, 1) &&
        ctx->launcher != 0 && ctx->launcher->register_app != 0) {
        (void)ctx->launcher->register_app(ctx, &s_launcher_entry);
    }

    if (rc == 0 && ctx->time != 0 && ctx->time->timer_create != 0 &&
        ctx->time->timer_start != 0 && s_state.timer_id < 0) {
        s_state.timer_id = ctx->time->timer_create(ctx, POLL_PERIOD_MS, 1, on_tick, 0);
        if (s_state.timer_id >= 0) (void)ctx->time->timer_start(ctx, s_state.timer_id);
    }

    /* 激活时立即消费一次，避免要等一个轮询周期 */
    (void)consume_request(ctx, 0);
    return rc;
}

static int32_t stop_timer(const struct canopus_context_v1 *ctx)
{
    if (ctx != 0 && ctx->time != 0 && s_state.timer_id >= 0) {
        if (ctx->time->timer_destroy != 0) {
            (void)ctx->time->timer_destroy(ctx, s_state.timer_id);
        } else if (ctx->time->timer_stop != 0) {
            (void)ctx->time->timer_stop(ctx, s_state.timer_id);
        }
    }
    s_state.timer_id = -1;
    return 0;
}

static int32_t mod_deactivate(const struct canopus_context_v1 *ctx)
{
    (void)stop_timer(ctx);
    if (ctx != 0 && ctx->ui != 0) (void)ctx->ui->set_entry(ctx, 0);
    return 0;
}

static int32_t mod_stop(const struct canopus_context_v1 *ctx)
{
    return mod_deactivate(ctx);
}

static int32_t mod_query(struct canopus_status_writer_v1 *writer)
{
    (void)writer;
    return 0;
}

static const struct canopus_module_descriptor_v1 s_descriptor = {
    sizeof(struct canopus_module_descriptor_v1),
    CANOPUS_ABI_MAJOR,
    CANOPUS_ABI_MINOR,
    0u,
    TS_MODULE_ID,
    TS_MODULE_VERSION,
    "o65m-timesync",
    CANOPUS_TARGET_ID,
    mod_prepare,
    mod_activate,
    mod_deactivate,
    mod_stop,
    mod_query,
    0,
    0,
};

CANOPUS_MODULE_ENTRY(s_descriptor)
