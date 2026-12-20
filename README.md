# velabeat — 触觉节拍器（Canopus 模块）

用小米手环 10 的线性马达按模板 + BPM 打出节拍的小模块，带一个 Canopus 管理器里的设置页。

- **模块名**：`velabeat`（`module_id` / 包名同）
- **版本**：0.1.0（`version_code = 1`）
- **Canopus ABI**：2
- **生命周期**：`removable`（可卸载）
- **目标**：`xiaomi-band-10-3.1.28`、`xiaomi-band-10-3.1.33`（小米手环 10 / NFC 的 3.1.28 与 3.1.33 固件）
- **语言**：C（只依赖 Canopus 公开的 `sdk/c` 头文件与 `runtime/ui`）

## 功能

打开「触觉节拍器」页面（管理器 → velabeat → 打开界面）：

| 控件 | 作用 |
| --- | --- |
| 播放（开关） | 开始 / 停止打拍；停止时会取消正在进行的振动 |
| 节奏（状态行） | 当前模板：脉冲 / 心跳 / 进行曲 / SOS / 风铃 |
| 速度（状态行） | 当前 BPM（40–220，每次 ±5） |
| 上一个节奏 / 下一个节奏 | 循环切换模板，正在播放时立即按新模板继续 |
| 慢一点 / 快一点 | BPM −5 / +5，正在播放时按新 BPM 重排定时器 |
| 已振动（状态行） | 本次激活以来成功发出的振动次数 |

节奏模板（`.` 为休止，`S` 为 20 ms 短振，`L` 为 120 ms 长振）：

| 模板 | 图案 |
| --- | --- |
| 脉冲 | `S.S.S.S.` |
| 心跳 | `L..S....L..S....` |
| 进行曲 | `S.S.S.S.L...` |
| SOS | `SSS...LLL...SSS...` |
| 风铃 | `S..S..S.S.S..` |

设置（模板序号、BPM）存在模块自己的 KV 里，停用 / 重启后恢复。

主要实现点在 `src/velabeat.c`：

- `on_activate`：读 KV → 写日志 → `ctx->ui->set_entry(&s_entry)` 注册页面
- `on_event`：处理 `ACTIVATE` / `VALUE_CHANGED`，改状态后重绘页面
- `render`：`tree_begin` → `navigation_page` + `switch_row` / `status_row` / `action_row` → `end` → `tree_commit`
- `set_playing` / `beat_tick`：`ctx->time->timer_create(interval, periodic=true)` 驱动节拍，每次回调调用 `ctx->haptics->vibrate`
- `on_deactivate` / `on_stop`：停定时器、`haptics->cancel`、撤销页面入口、保存 KV

## 编译

依赖：Rust 工具链 + `canopus-cli 0.2.1` 或更高版本；Clang（含 `llvm-ar`、`ld.lld`）用于交叉编译 Cortex-M33。

```bash
cargo install canopus-cli
canopus sdk update            # 安装 / 更新 SDK 到 ~/.canopus/sdk/current
canopus doctor                # 应全部 OK

cd velabeat
canopus build                 # 两个 target 各一份 ELF 到 build/<target>/velabeat.elf
canopus package --build       # 生成 dist/velabeat-0.1.0.canopus
canopus package verify dist/velabeat-0.1.0.canopus
```

也可以单独构建某个 target：`canopus build --target xiaomi-band-10-3.1.28`。
构建时加 `CANOPUS_WERROR=1` 可把警告当错误（本模块在该设置下零警告）。

### 本机已验证的输出

```
build/xiaomi-band-10-3.1.28/velabeat.elf   14,528 B   sha256 36f94b89…f39d2e09
build/xiaomi-band-10-3.1.33/velabeat.elf   (同构)
dist/velabeat-0.1.0.canopus                35,840 B
package OK: velabeat v0.1.0 (2 artifact(s))
```

## 测试

### host 逻辑自测（不需要设备）

`tests/host_harness.c` 用假的 `haptics` / `time` / `kv` / `log` 服务 + 真实的 `runtime/ui/canopus_ui.c` 把模块跑在 PC 上，逐个断言：

1. `on_activate` 注册了标签为「触觉节拍」的页面入口
2. 打开页面时提交 9 个节点的树，根节点 key=1
3. 打开「播放」后创建 500 ms（= 60000 / 120 BPM）的周期定时器
4. 手动触发 4 拍「脉冲」→ 2 次 `vibrate(20 ms)`
5. 切到「心跳」后 4 拍 → 首拍 120 ms、第二拍 20 ms
6. 「快一点」→ BPM 变 125 并写回 KV，定时器间隔变 480 ms 且仍在运行
7. 关闭「播放」→ 定时器被停掉并 `vibrate` cancel
8. `on_deactivate` → 入口被撤销，配置已写回

运行：

```bash
SDK=$HOME/.canopus/sdk/current
clang -std=c11 -Wall -Wextra -Werror -g -O0 \
  -I"$SDK/sdk/c" -DCANOPUS_TARGET_ID='"host"' -DCANOPUS_SUP_CUSTOM_LOADER=1 \
  tests/host_harness.c "$SDK/runtime/ui/canopus_ui.c" -o /tmp/host_harness && /tmp/host_harness
# 输出：HOST HARNESS: ALL PASS
```

### 真机验证（尚未完成）

手环 10 的 Canopus target 目前在官方仓库里是 **static bring-up ABI**：`targets/xiaomi-band-10-3.1.28/generated/canopus_target_config.h` 自己标注 `Static bring-up ABI only … Do not ship this build as a production artifact`；对应加载器 README 写明 **EMULATOR-VERIFIED / DEVICE NOT PROBED**（Mirage 模拟器里验证过管理器安装，未在真机跑过，管理器页面甚至还没成功渲染）。所以本模块的 ELF 能编译、能打包、逻辑在 host 测过，但**没有真机运行记录**。真机路径：

1. AstroBox ≥ 2.2.5：直接把 `.canopus` 装到设备；旧版走 `canopus package --installer` 的安装器表盘
2. 管理器里「安装模块」→ velabeat 详情「启用」→ 重启手环 → 再 Run
3. 管理器 → velabeat → 「打开界面」调 BPM / 换模板；确认能振动

如果管理器页面打不开或显示异常，大概率是手环 10 的 LVGL v8 对象创建地址尚未在真机上确认（见 target 的 `EVID-EMU-1028-002`：页面能建出来但显示黑屏），那属于框架/固件适配问题，不在本模块代码里。

## 上架（AstroBox 官方源）

- 源码仓库：https://github.com/xiaolin-c-cell/velabeat （本仓库）
- 资源仓库：https://github.com/xiaolin-c-cell/velabeat-AstroBox-Release
  （`manifest_v2.json`、`velabeat-0.1.0.canopus`、`icon.png`、`cover.png`）
- 资源清单：`id = velabeat`，`restype = canopus`，设备 `xmb10` / `xmb10nfc` → 下载 `velabeat-0.1.0.canopus`
- 已向 `AstralSightStudios/AstroBox-Repo` 提交 PR：https://github.com/AstralSightStudios/AstroBox-Repo/pull/3571 （`index_v2.csv` 追加一行，id=velabeat）

注意官方源的两条硬规矩（`AstroBox-Repo/README.md`）：

- **模块类的最终产物由审核人员审计源码后自行编译**，开发者自己提交的 `.canopus` 不会被直接采用。资源仓库里的包只用于本地安装和测试，审核时要另交源码仓库 + 本文「编译」步骤。
- 付费资源需有 ≥2 倍免费资源在前；本资源标为免费，不触发该条。

## 授权

本模块源码按 MIT 发布；编译进模块的 Canopus `sdk/`、`runtime/`、`targets/*/generated/` 头文件受 Canopus 的模块豁免（AGPL-3.0 第 7 节）覆盖。

---
MIT License — 本模块源码可自由使用、修改、再分发。
