# o65m-timesync — 直接改系统时间的校时方案

> 开源仓库：https://github.com/SteveVShim/o65m-timesync · License: MIT · 已在 REDMI Watch 5 eSIM 真机验证正常

REDMI Watch 5 eSIM（`o65m`, `3.110.078`）+ Canopus。解决死机重启后时间跃迁到
`1970-01-01 08:00`：通过 Canopus 模块调用 `clock_settime()` 直接写系统时钟。

## 工作原理

Vela 快应用框架没有写系统时间的 Feature，Canopus 模块跑在固件原生侧（NuttX
`insmod`）可调用内核函数，因此采用「快应用取时 + 原生模块写时钟」的分工：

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
- 快应用只能写 `internal://` 分区；`internal://files/timesync.req` 对应
  `/data/quickapp/files/com.timesync.root/timesync.req`，模块用
  `CANOPUS_SUP_NUTTX_OPEN` + `canopus_fw_read` 直读；另支持
  `/data/canopus/timesync.req` 供手动触发。

## 构建

`.canopus` 由 `.github/workflows/build.yml` 在 CI 中编译打包，本地复现：

```bash
git clone --depth 1 -b feat/o65m https://github.com/xxvinciaxx/Canopus.git _canopus
(cd _canopus && cargo build --release -p canopus-cli)
export CANOPUS_ROOT="$PWD/_canopus"
"$CANOPUS_ROOT/target/release/canopus" build --manifest Canopus.toml
"$CANOPUS_ROOT/target/release/canopus" package --manifest Canopus.toml \
    --output timesync-0.1.0.canopus
"$CANOPUS_ROOT/target/release/canopus" package verify timesync-0.1.0.canopus
```

产物：`timesync-0.1.0.canopus`（CI Artifact）与
`quickapp/dist/com.timesync.root.debug.1.2.0.rpk`（约 104 KB）。
两者也都挂在 GitHub Release `v0.1.0` 上，可直接下载。

快应用图标由 `quickapp/tools/gen_icon.py` 用 Pillow 纯代码绘制（192×192
圆形 RGBA，四角透明），修改设计时改脚本重跑即可；开发者信息页的圆形头像由
`quickapp/tools/gen_avatar.py` 从自备源图裁切生成，源图不随仓库分发。

`symbols/…clock_settime.json` 是给目标包维护者的符号归档，**不要**复制进
`_canopus/targets/.../symbols/` 再构建（它是 `restricted` / `PENDING`，可能触发校验）；
当前构建只靠 `allowed_constants`。

## 固件来源

本项目依赖带 Canopus 的 `3.110.078` 修改固件（如
`3.110.078_o65m_debloat_canopus_gnss_clean_mod-hybrid-os4.zip`），由
[o65m-hyperos4-hybrid](https://github.com/xxvinciaxx/o65m-hyperos4-hybrid/tree/main)
发布：

https://github.com/xxvinciaxx/o65m-hyperos4-hybrid/tree/main

`clock_settime` 地址按该 3.110.078 基线硬编码，换版本需重新适配。

## 安装与使用

两个包都从 [Releases](https://github.com/SteveVShim/o65m-timesync/releases) 下载：
`timesync-0.1.0.canopus` 与 `com.timesync.root.debug.1.2.0.rpk`。

1. 手表已刷入上述 3.110.078 带 Canopus 的修改固件。
2. AstroBox 导入 `timesync-0.1.0.canopus` 安装（或 `canopus-push install`），
   在 Canopus Manager 里启用模块。
3. **先别装快应用**：先在 Manager 模块页面点「立即校时」，确认没有 HardFault /
   卡 Logo / 重启循环，再继续下一步。
4. AstroBox 蓝牙推送 `com.timesync.root.debug.1.2.0.rpk`。
5. 打开「系统校时」→ 自动联网取时 → 写桥接文件 → 模块 5 秒内改系统时钟 →
   界面显示「系统时钟已校准」。右上角「菜单」可查看开发者信息（头像、QQ、版本、仓库）。
6. 模块页面（Manager 或桌面图标「校时」）可看当前时间、状态、缓存时间、成功次数，
   并手动「立即校时」/「从缓存恢复」。

开机后模块激活时若发现系统时间早于缓存值（1970 跳变），会用
`缓存 epoch + 开机时长` 自动恢复，**不依赖网络**；联网校时后精修。

## 已知限制

**已在 REDMI Watch 5 eSIM（3.110.078 + Canopus hybrid-os4）真机完整验证：
模块安装、Manager 触发、联网校时、桥接写入、系统时钟校准、菜单页面均正常，
无 HardFault / 卡 Logo。** 以下为仍需留意的限制：

- `clock_settime` 地址按 3.110.078 固件硬编码，换版本需重新适配。首次安装仍
  建议先在 Manager 页面点「立即校时」观察。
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
| `symbols/*.json` | `clock_settime` 符号地址归档 |
| `quickapp/` | 快应用前端：HTTP 取时 + 写桥接文件 + 状态显示 |
| `quickapp/src/common/images/icon.png` | 圆形 RGBA 应用图标（代码绘制） |
| `quickapp/src/common/images/avatar.png` | 开发者信息页圆形头像（源图自备，见 NOTICE） |
| `quickapp/tools/gen_icon.py` | 图标生成脚本（Pillow） |
| `quickapp/tools/gen_avatar.py` | 头像圆形裁切脚本（Pillow） |
| `quickapp/dist/*.rpk` | 可直接侧载的快应用包 |
| `.github/workflows/build.yml` | 云端编译 `.canopus` 并上传 Artifact |
| `LICENSE` / `NOTICE` | MIT 许可证与第三方来源声明 |

## 开源与免责

- 本仓库由 **SteveVShim** 开源，代码采用 **MIT License**（见 `LICENSE`）；
  第三方组件、固件、文档与工具的归属见 `NOTICE`。
- 写入系统时钟属于底层操作，不同固件版本可能导致 HardFault、卡 Logo、反复重启
  或时间异常，请自行承担风险。
- 项目与小米、Canopus 上游、AstroBox 作者均无关联；`3.110.078` 等固件相关
  材料仅用于与自有设备互操作。
- 欢迎 Issue / PR：尤其欢迎其他固件版本的符号归档、真机测试结果，以及
  `clock_settime` 是否写入 RTC 的验证结论。提交代码即视为同意以 MIT 许可发布。
- 开发者联系方式见快应用右上角「菜单」→ 开发者信息（QQ：2084254063）。
