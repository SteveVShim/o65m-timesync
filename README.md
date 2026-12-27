# o65m-timesync — 直接改系统时间的校时方案

REDMI Watch 5 eSIM（`o65m`, `3.110.078`）+ Canopus。目标：解决死机重启后时间跃迁到
`1970-01-01 08:00`，**真正调用 `clock_settime()` 写系统时钟**，而不是旧版
`watch-timesync` 那种「记录 offset 假装校时」。

## 能不能做？能，但不是纯快应用

Vela 快应用框架里没有任何写系统时间的 Feature（`system.settings`、微服务、
`@system.device` 等真机验证均不可用），这是快应用沙箱的硬限制。Canopus 模块跑在
固件原生侧（NuttX `insmod`），可以直接调用内核函数，所以架构必须是：

```
快应用  --HTTP 取真实时间-->  internal://files/timesync.req
                                    |
                                    v  (/data/quickapp/files/com.timesync.root/timesync.req)
Canopus 模块 timesync  --每 5s 巡检-->  clock_settime(CLOCK_REALTIME, &ts)
                                    |
                                    +--> Canopus KV 缓存，开机检测 1970 跳变自动恢复
```

- 快应用：`quickapp/`（包名 `com.timesync.root`，rpk 已构建好）
- 原生模块：根目录 `timesync.c` / `Canopus.toml`（`.canopus` 由 CI 编译）
- 模块还提供 Canopus Manager 页面 + 桌面图标「校时」，可手动触发、查看状态

## 关键技术发现（本次逆向）

### 1. `clock_settime` 在 `0x605C03D0`

Canopus 目标包的 193 个内置符号**只有 `clock_gettime`，没有 `clock_settime`**。
本次从 `vela_ap.bin` 恢复：

| 项 | 值 |
|---|---|
| WAMR native symbol 表 | `0x61A63544` 起，`{name, func, signature}` 步长 16 |
| `clock_gettime` wrapper | `0x607CE9A9` → `BL 0x605C0474`（与官方符号 JSON 完全一致，用于校准方法） |
| `clock_settime` wrapper | `0x607CE9E9` → **`BL 0x605C03D0`** |
| callable address | `0x605C03D1`（Thumb 位） |
| 原型 | `int clock_settime(clockid_t, const struct timespec *)` |
| `CLOCK_REALTIME` | `0`（反汇编 `cmp r0,#0; bne error` 确认） |
| NuttX `struct timespec` | `tv_sec` 64 位 @ +0/+4，`tv_nsec` 32 位 @ +8 |

函数序言检查 `r0 == 0`、`r1 != 0`、`tv_nsec` 上限，随后进临界区并更新 realtime
基线，是标准 NuttX `clock_settime` 实现。

分析对象是 `3.110.078_o65m_debloat_canopus_gnss_clean_mod-hybrid-os4.zip` 里的
`vela_ap.bin`（SHA-256 `5da96075…`），与开发文档基线 `5854008a…` 不同（已打
Canopus MPU/loader 补丁），但 `clock_gettime` 地址一致，说明低地址区未被移动。

`Canopus.toml` 的 `allowed_constants = ["0x605c03d1", "0x605c0475"]` 用于放行
`CAN-P1-011` 绝对地址扫描。读时钟用对称的 `clock_gettime` 直接取 `tv_sec`，
**不用 `ctx->time->realtime_ms()`** —— 后者要做 64 位除法，会引入
`__aeabi_uldivmod`，被 elf-verifier 的 zero-import 规则拒绝。

### 2. 快应用文件落在哪

`@system.file` 只能写 `internal://` 分区，不能写任意绝对路径。固件字符串确认映射：

```
vela_ap.bin       internal://%s/%s   /data/quickapp/%s/%s/%s
vela_quickapp.bin /data/quickapp/files/com.tencent.wechatrtos/  "internal://files/
```

即 `internal://files/timesync.req` →
`/data/quickapp/files/com.timesync.root/timesync.req`。模块用
`CANOPUS_SUP_NUTTX_OPEN`（目标包内建符号，无需白名单）+ `canopus_fw_read` 直读，
绕开 Canopus FS 服务可能的路径沙箱。另支持 `/data/canopus/timesync.req` 供手动触发。

### 3. 没有用 `CANOPUS_SVC_QUICKAPP`

SDK 里有 `quickapp->register_feature`（给快应用注入原生 Feature），但它要求模块
**不可卸载**且必须自己构造固件 Feature 描述符，仓库里没有现成范例；文件桥接更简单、
可随时卸载，风险低得多。

## 构建

本机 Windows 无 clang/ld.lld/cargo（WSL 被禁用），所以走 GitHub Actions：

```bash
# CI 自动执行，等价于：
git clone -b feat/o65m https://github.com/xxvinciaxx/Canopus.git _canopus
(cd _canopus && cargo build --release -p canopus-cli)
export CANOPUS_ROOT="$PWD/_canopus"
"$CANOPUS_ROOT/target/release/canopus" build --manifest Canopus.toml
"$CANOPUS_ROOT/target/release/canopus" package --manifest Canopus.toml \
    --output timesync-0.1.0.canopus
"$CANOPUS_ROOT/target/release/canopus" package verify timesync-0.1.0.canopus
```

产物：`timesync-0.1.0.canopus`（CI Artifact）与
`quickapp/dist/com.timesync.root.debug.1.0.0.rpk`（本地已构建，27 KB）。

`symbols/…clock_settime.json` 是给目标包维护者的符号归档，**不要**复制进
`_canopus/targets/.../symbols/` 再构建（它是 `restricted` / `PENDING`，可能触发校验）；
当前构建只靠 `allowed_constants`。

## 安装与使用

1. 手表已刷入带 Canopus 的固件（如 `..._gnss_clean_mod-hybrid-os4.zip`）。
2. AstroBox 安装 `timesync-0.1.0.canopus`，在 Canopus Manager 里启用模块。
3. AstroBox 蓝牙推送 `com.timesync.root.debug.1.0.0.rpk`。
4. 打开「系统校时」→ 自动联网取时 → 写桥接文件 → 模块 5 秒内改系统时钟 →
   界面显示「系统时钟已校准」。
5. 模块页面（Manager 或桌面图标「校时」）可看当前时间、状态、缓存时间、成功次数，
   并手动「立即校时」/「从缓存恢复」。

开机后模块激活时若发现系统时间早于缓存值（1970 跳变），会用
`缓存 epoch + 开机时长` 自动恢复，**不依赖网络**；联网校时后精修。

## 风险与待验证

**这是 v0.1.0 实验版，只做过静态逆向与本地构建，未上真机。**

- `clock_settime` 地址由反汇编恢复、用 `clock_gettime` 校准过，但真机行为未 probe。
  首次安装建议先在 Manager 页面点「立即校时」，观察是否 HardFault / 卡 Logo。
- `clock_settime` 是否同步写 RTC 未确认；若 RTC 不保持，每次重启仍要靠缓存恢复。
- 桥接路径 `com.timesync.root` 由包名硬编码，改包名需同步改 `timesync.c` 的
  `REQ_PATH_QUICKAPP`。
- 缓存恢复会漏掉死机停机时长（最多补 1 天），属近似值，联网后精修。
- 熔断保命：异常重启可写 `/data/no_canopus` 触发安全模式；模块是 `removable`，
  可随时在 Manager 卸载。排查看 `/data/canopus/boot.log`。
- 时间源为纯 HTTP（淘宝/苏宁/QQ 的 Date 头），系统时间错误时 HTTPS 证书校验会失败，
  所以不能换 HTTPS。

## 文件

| 路径 | 说明 |
|---|---|
| `timesync.c` | Canopus 模块源码：`clock_settime` 封装、桥接巡检、缓存恢复、UI 页面、桌面图标 |
| `Canopus.toml` | 模块清单，`allowed_constants` 放行 `0x605c03d1` / `0x605c0475` |
| `symbols/*.json` | `clock_settime` 符号归档（含恢复证据） |
| `quickapp/` | 快应用前端：HTTP 取时 + 写桥接文件 + 状态显示 |
| `.github/workflows/build.yml` | 云端编译 `.canopus` 并上传 Artifact |
