[English](pass13-prewalk-canary-plan.md) | [简体中文](pass13-prewalk-canary-plan_ZH.md)

# Pass 13 预行走邻域保险丝（canary）计划（2026-12-29）

变更级别：**L**（攻击关键路径：select_stack 存款 → 行走邀请边界新增一道 fail-closed
门禁；出厂执行配置数值变更）。按 `docs/development/documentation-standards.md`
在写代码之前完成本计划。

## 现状与基线

- 分支 `codex/pass13-prewalk-canary` @ `f8a5b927`，制定计划时工作树干净。
  `cmp_disasm` 基线二进制：`build/native/ghostlock.baseline-pass13`
  （用同一提交经 NDK r30-beta2 构建，任何改动前保存）。
- 证据基础（操作者 trace 存档）：
  - **胜运行**：喷射页 `ffffff887eb90000` 落在 `img_end=ffffff8038000000`
    之上约 32 GiB（高 VA 喷射簇家族），zerocheck ok slot=`ffffff887eb92000`，
    `lock_target mode=slot`，行走触发，**W1 ACHIEVED**。
  - **night-2 第 1 次尝试**：页 `ffffff8066748000` = `img_end` + 约 0.74 GiB；
    route 失败。**night-2 第 2 次尝试**：页 `ffffff803e258000` = `img_end` +
    约 99 MB（邻接镜像类别）；zerocheck ok slot=`ffffff803e25a000`，GUARD 通过，
    DIAGNOSIS20/21 verdict=ok，随后 trace 死在 `sched_setattr` 行走中途
    （panic 类）。邀请之前没有任何东西对落点区域（REGION）分类；所有页侧门禁
    只检查属主窗口内部的字。
  - **night-1**：连续四次 `zerocheck=fail` 拒绝（十进制偏移 11977–12169 =
    0x2ED9–0x2F89 chunk 相对偏移；在 select delta -0xe80 下映射进 slot 区域
    0x2000–0x3000），失配字为小偶数值 `0x2040/0x2080/0x20c0/0x2100`，而植物
    期望的是零/指针（回收 slab 尺寸字段残留类）。该次尝试已中止（`step=37`），
    但中止不带任何分类标记。
- 现有门禁及其局限：
  - PREGATE（DIAGNOSIS18）：休眠（`kPageReaderAvailable=false`），记录
    UNVERIFIED/proceed —— 不存在内核读原语。
  - DIAGNOSIS20/21 + WALKGATE：建议性戳记；`kWalkGateAdvisory=true`
    （pass12b）意味着它们从不否决。它们只检查
    `[heap.current.base, +kPayloadChunkSize)` 内部的字。
  - zerocheck/植物检查：对本地植物图像（`heap.skb_buffer`，可读半部）做精确
    相等比较；失配即 fail closed，但除 PLANT_RECYCLED 外什么都不命名，且对
    区域盲目。
  - 触发保险（consumer 侧）：开火时 fail-closed；不变。
- 审计发现的漏洞：`pselect_put_waiter_word()` 在字无法放入 fd_set 时只 WARN
  —— 存款不完整而行走仍被邀请。其余所有 setup/zerocheck 失败路径都在武装前
  中止（见下表）。
- 本树不存在内核内容读原语；`kTaskSideReaderAvailable` 保持 `false`。所有
  canary 输入必须是已知算术加本地植物图像（用户态可读半部）。

## 目标与约束

目标：

1. **预行走 canary**：在存款验证（`class=sprayed` 准入）与 `lock_target` 解析
   之后、sched_setattr 行走被邀请（`consumer_go` 武装 / `preselect_enter`）之前，
   把落点分类为 `wrong_region | slot_recycled | foreign_neighbor`。任一坏类别
   恰好记录 `[*] CANARY verdict=bad reason=<token> landed=<va> img_end=<va>`
   并 fail-closed 中止本次尝试（backend backoff → 下一次尝试）。canary 失败
   时绝不邀请行走。
2. **为 zerocheck 证据命名**：zerocheck 耗尽的最终中止发出同样的 CANARY bad
   行，`reason=slot_recycled`；每个中间被拒候选额外发出一条辅助
   `CANARY detail` 行，其 got 字匹配 night-1 回收签名。既有有界重试 → 中止
   行为保持不变。
3. **封堵放置漏洞**：无法放置的 fd_set 字使存款中止（fail closed），而不是
   WARN 后继续邀请。
4. **`w1_attempts` 15 → 25**（出厂配置钉住 15 的所有位置）：有 canary 后失败
   尝试代价低且非致命；重试阶梯吸收误拒。

约束 / 非目标：

- 不新增内核读原语；`kTaskSideReaderAvailable` 保持 `false`；不改
  `read_task_word` 的仅声明接缝。
- 禁止触碰：`MM_PARTIALS=5`、settle 时序（`w1/w2/w3_settle_us`）、CPU 亲和
  逻辑、PR#960 握手路径、PiRace 触发逻辑（threads.cpp consumer 临界区/武装
  语义）、profile 几何数据、payload 字布局（canary 不种新戳；只读现有植物
  图像）、gradle/CI 文件、`kernelsnitch/`、v1 转换器、GLK1 格式、
  `kWalkGateAdvisory=true`。
- 范围：仅 select_stack route。TCP/multicast consumer 保持现状（其
  setup 失败路径已通过 `run_route_lifecycle` 跳过 `execute()`）。
- canary 是新的 route 级否决机制，区别于建议性 WALKGATE；建议性契约（只戳记、
  从不否决）不受影响。
- 审计不变量：**每一条 `CANARY verdict=bad` 行都对应一次已中止的尝试**（继续
  执行的路径上绝不出现 verdict=bad 行）。

## Canary 决策表（类别 → 触发 → 动作）

检查顺序按规格钉死，首个失败者获胜：
`wrong_region` → `slot_recycled` → `foreign_neighbor`。

| 类别 | 触发 | 数据来源 | 动作 |
|---|---|---|---|
| `wrong_region` | `landed == 0`，或 `landed < img_base`，或 `landed < img_end + kCanaryMinImageGap`（8 GiB），或 `landed >= g_direct_map_end`（仅当其 > `img_end` 时应用上界） | `heap.current.base` 对 `profile::detected_image_span()` 与 `kernel::g_direct_map_end` —— 纯算术，无读取 | CANARY bad 行；`select_stack_build_fdsets` 返回 -1 → 调用方 `fail(37)` → `execute()` 永不武装 → backend backoff → 下一尝试 |
| `slot_recycled` | 已武装 slot 窗口（0x40 字节 = 8 字，两个 chunk 副本）!= 重建期望 `{0, node_va, 0, 0, canary×4}`；或任一 zerocheck 拒绝的 got 字匹配回收签名 `[0x2000, 0x2200]` 偶数（仅在拒绝/中止处命名） | 本地植物图像（`skb_buffer`）—— 仅可读半部；已武装 slot 几何来自 `attack::slot_geometry`（唯一权威）；期望用 `memory::rt_mutex_canary` + `build_rt_mutex_header` 字段契约重建 | 同样中止；zerocheck 拒绝处由辅助 detail 行命名签名字，规定的 bad 行在耗尽中止处发出一次 |
| `foreign_neighbor` | 任一采样的邻域字 != 期望 canary，或植物缓冲缺失/不可表示（fail closed） | 发送缓冲两个 chunk 副本的边缘带：chunk 局部 `[0x000,0x100)` 与 `[0x7F00,0x8000)`（共 128 字），全部位于戳记排除窗之外 —— 我们已知映射内紧邻属主窗口的纯 canary 地带 | 同样中止 |
| *（ok）* | 三项检查全部通过 | — | 附加可观测性行 `[*] CANARY verdict=ok landed=<va> img_end=<va>`；存款完成（`deposit_done`）；行走可以被邀请 |

戳记文法（无分配 snprintf，仿照 `full_chain_stamp_line`）：

```
CANARY verdict=bad reason=<wrong_region|slot_recycled|foreign_neighbor> landed=%016llx img_end=%016llx
CANARY verdict=ok  landed=%016llx img_end=%016llx
```

两者都经 `pr_info` 输出，持久行因此自带规定的 `[*]` 前缀。坏裁决或 zerocheck
拒绝旁可伴随一条辅助 `[-] CANARY detail ...` 行（pr_warning），携带失配偏移与
want/got 字供设备取证；它是附加性的，绝不替代规定行。

阈值依据（数字可对 trace 复核）：

- 观测到的好落点：`ffffff884ac70000`、`ffffff885e2e8000`、
  `ffffff887eb90000`、`ffffff88d8268000`、`ffffff88e0ce0000`、
  `ffffff88e1b18000` —— 全部 ≥ img_end + 约 32.3 GiB。
- 观测到的坏/可疑落点：`ffffff803e258000`（img_end + 约 99 MB，行走中途
  panic）、`ffffff8066748000`（img_end + 约 0.74 GiB，route 失败）。
- `kCanaryMinImageGap = 0x2_0000_0000`（8 GiB）高于最坏可疑值 10 倍以上、低于
  最好好值 4 倍以上：不会拒绝任何已知好页，都会拒绝所有已知坏页。上界复用
  `kernel::g_direct_map_end`（内置 `DIRECT_MAP_END=0xffffff9000000000`，由堆
  准备阶段 iomem 测量细化 —— night-1 测得 `ffffff8900000000`，接受每一个
  观测到的好页）。
- 回收签名区间 `[0x2000, 0x2200]`，仅偶数：night-1 的 owner 字
  `0x2040/0x2080/0x20c0/0x2100` ⊂ 区间。窗口内真正的指针/零/canary 要么是 0、
  要么 ≥ `0xffffff80...`、要么 `0xCA66...`，合法字不可能碰撞；奇数值与区间外
  值被排除以避免误报。
- 认识论（同 DIAGNOSIS20/21）：没有内核读原语时，"可读"指门禁时刻对本地植物
  图像的包含/相等 —— 记账/戳记契约。属主窗口之外的内核侧邻域无法验证；该残余
  盲区如实记录而不加掩饰（不发明新原语去封闭它）。第 1 类是 VA 地标上的纯
  主机侧算术，完全不需要回读。

## Fail-closed 路径审计（zerocheck / route-setup → 行走邀请）

| # | 路径 | 今天的行为 | 邀请可达？ | pass13 动作 |
|---|---|---|---|---|
| 1 | `prepare()`：缺页基址/锁/fops → `fail(30)` | 生命周期跳过 `execute()` | 否 | 无需 |
| 2 | `prepare()`：pipe / F_DUPFD 失败 → `fail(31/32)` | 跳过 | 否 | 无需 |
| 3 | `prepare()`：`build_fdsets != 0` → `fail(37)`（zerocheck 耗尽、PLANT_RECYCLED、header_node_assert、存款字拒绝、**新：canary bad**） | 跳过 | 否 | canary 钩子在 `build_fdsets` 内部，这些中止全部发生在任何武装之前 |
| 4 | `execute()`：lock-slot 预算耗尽 → `fail(36)` + break | 武装前 | 否 | 无需 |
| 5 | `execute()`：重试页准备失败 → `fail(35)` + break | 武装前 | 否 | 无需 |
| 6 | `execute()`：重试 `build_fdsets != 0` → `fail(37)` + break | 武装前 | 否 | canary 在重建页上重跑 |
| 7 | `pselect_put_waiter_word()` 无法放置字 → 仅 WARN | **存款不完整，武装继续** | **是（漏洞）** | 修复：放置失败使 `build_fdsets` 中止（返回 -1 → `fail(37)`） |
| 8 | consumer TRIGGER-GUARD 中止 → `consumer_go=0`，序列结束 | 不开火 | 否（开火层面） | 不变 |
| 9 | WALKGATE 建议性裁决（`kWalkGateAdvisory=true`） | 只戳记 | 不适用 | 不变（pass12b 契约） |
| 10 | zerocheck 中间拒绝（每次构建 ≤4） | 换新 slot；最终失败经第 3 行中止 | 否 | 每个拒绝现在额外发出辅助 CANARY detail 命名行（当 got 字匹配回收签名）；耗尽中止发出规定的 bad 行 |
| 11 | PLANT_RECYCLED / header_node_assert 中止（zerocheck 后重读） | `fail(37)`，自有标记 | 否 | 标记不变；不发 CANARY 行（其既有词汇已命名类别；审计不变量保持 verdict=bad ⇔ 中止） |

pass13 之后的不变量：**除非 canary 对该次尝试的存款盖了 `verdict=ok`，否则
select_stack 的任何 sched_setattr 行走都不被邀请。**

## 数据流 / 控制流差异

之前：`prepare()/execute()` → `select_stack_build_fdsets`（zerocheck → 植物
重读 → header 断言 → 存款字）→ 返回 0 → `execute()` 武装 `consumer_go` →
`preselect_enter` → consumer 行走。区域盲目；放置失败仅 WARN。

之后（新增门禁以阴影标出）：

```mermaid
flowchart TD
  A[deposit_begin] --> B[zerocheck pick_lock_slot]
  B -- "拒绝 x<=4" --> B1["detail 行命名回收签名\n更换新 slot"]
  B1 --> B
  B -- "pick 失败 x4" --> X1["CANARY verdict=bad reason=slot_recycled\n返回 -1 -> fail 37 -> 不邀请"]
  B -- pick 成功 --> C[植物重读 + header/node 断言]
  C -- 失配 --> X2[PLANT_RECYCLED 中止\n返回 -1 -> 不邀请]
  C -- 通过 --> D[lock_target 解析 + 存款字]
  D -- "字无法放置" --> X3[新：存款中止\n返回 -1 -> fail 37 -> 不邀请]
  D -- 成功 --> E{新预行走 canary\n1 wrong_region 2 slot_recycled 3 foreign_neighbor}
  E -- 坏 --> X4["[*] CANARY verdict=bad reason=... landed=... img_end=...\n返回 -1 -> fail 37 -> 不邀请\nbackend backoff -> 下一尝试 (w1_attempts=25)"]
  E -- 好 --> F["[*] CANARY verdict=ok landed=... img_end=...\ndeposit_done 阶段 -> 返回 0"]
  F --> G[execute：武装 consumer_go -> preselect_enter]
  G --> H[consumer sched_setattr 行走\n（DIAGNOSIS20/21 + WALKGATE 建议性不变）]
```

不变量：

- `deposit_done` 阶段横幅现在蕴含该次尝试 canary 通过；canary 中止不留
  `deposit_done` 标记（CANARY 行即持久记录）。
- 无新增属主对象、指针或资源：canary 仅在既有 route 作用域内借用
  `g_exploit_session.heap` 字段与 profile/kernel 跨度（所有使用者在既有
  disarm/destroy 终结点之前停止访问；PI/waiter 生命周期不受影响）。
- Guard 模式（`lockslot_ok=false`，legacy 戳记）：wrong_region +
  foreign_neighbor 仍运行；已武装 slot 窗口检查跳过（无武装 slot）。模式语义
  （报告不致命）除 canary 自身可中止外不变。
- `plant_delta` 计算从 `lockslot_ok` 块提升到函数作用域（同一公式，单一来源），
  使 guard/spray 模式的 canary 使用完全相同的生效 delta；zerocheck 行为逐位
  一致。

## 兼容性与回滚

- Wire/GLK1：无格式变化。`w1_attempts` 是既有 PLAIN 字段；只有其出厂数值
  15 → 25。Kotlin 合并顺序不变（controller 仍合并 `execution-tuning.conf`
  预设；per-profile 覆盖优先，因此钉住 15 的六个资产在同一批次提升）。
- Native/Kotlin 按分支策略版本绑定；无迁移、无兼容垫片、不新增版本号
  （按 AGENTS.md）。
- 钉住 `w1_attempts` 数值的测试夹具（ProfileRoundTripTest `3L`、
  backend_dataflow_test `3`、profile_binary_test/HoconSupportTest 合成 `15`）
  测试的是编解码器/解析器，不是出厂资产值 —— 刻意不改。
- 回滚：分支是附加性的； revert pass13 提交即精确恢复先前行为。旧二进制上的
  设备运行不受影响。
- 风险登记：
  - 误拒拖住一次尝试 → 由 8 GiB 裕量（低于最好已知好值 4 倍以上）、
    `w1_attempts=25` 与既有 backoff 阶梯（`route failed; backing off` → usleep
    → 下一尝试）吸收。尊重 trial 70/71/72 的停滞教训：canary 只在有硬设备
    证据的类别上触发，绝不在未知字上触发。
  - `KERNEL-PANIC-01`（已知环境/时序抖动）：同构建 PASS/panic/PASS 均可能；
    因果判定需要同构建复现 + 冷机复跑（按 AGENTS.md）—— 适用于（延后的）
    设备门禁，不适用于本批次。

## 变更清单

| 文件 | 变更 | 原因 |
|---|---|---|
| `src/core/race/walk_replay.hpp` | 新 "pass13 (PREWALK-CANARY)" 段：`kCanaryMinImageGap`、回收字界限、`CanaryReason` 标记、`CanaryIn`/`CanaryVerdict`、`canary_word_recycled()`、`prewalk_canary()`（三项检查，首败即停，无分配/无系统调用）、`canary_stamp_line()` + `canary_detail_line()` 格式化器；新增 `<cstddef>` + `attack/write_guard.hpp` include | 裁决引擎与其他行走门禁层同址；纯头文件使主机测试无需内核头即可链接 |
| `src/core/route/select_stack_route.cpp` | (a) canary 钩子置于 `select_stack_build_fdsets` 末尾（存款字之后、`deposit_done` 之前）；(b) zerocheck 拒绝回调内的回收签名 detail 命名 + 耗尽中止处的规定 bad 行；(c) `pselect_put_waiter_word` 放置失败改为致命（返回 int32_t，调用方中止）；(d) `plant_delta` 提升到函数作用域 | 接线 + 封漏；glue 向纯引擎提供 session/profile/kernel 值 |
| `src/core/tests/prewalk_canary_test.cpp` | 新主机测试：每个坏类别 + 边界向量 + 通过案例 + stamp/detail 文法 + 检查顺序 + 真实植物集成（链接 `payload_builder.cpp`，仿照 `plant_canary_test`） | L 级验证要求 |
| `src/Makefile` | 新增 `prewalk_canary_test` 规则 + `NATIVE_HOST_TESTS` 条目 | 新测试所需的构建系统触点（非 gradle/CI） |
| `app/src/main/assets/kernel_profiles/execution-tuning.conf` | `w1_attempts = 15` → `25` | 共享默认值管辖无 per-profile 钉值的设备 |
| `app/src/main/assets/kernel_profiles/5.15.41-….conf`、`5.15.119-….conf`、`5.15.167-….conf`、`6.1.138-…g51f8c580613d….conf`、`6.1.145-…g9b69cc399ae1….conf` | `w1_attempts = 15` → `25` | per-profile 钉值否则会把共享默认值压回 15 |
| `docs/kernel_profiles/defaults.md` + `defaults_ZH.md` | `stages.w1_attempts` 行 `15` → `25` + 依据说明 | 双语文档同步（出厂行为变化） |
| 本计划（+ `_ZH`） | 含决策表、审计、图、验证矩阵的设计记录 | L 级要求 |

## 验证矩阵

| 批次 | 命令 | 期望结果 |
|---|---|---|
| 1 文档 | 评审；双语句对齐全 | 计划 EN+ZH 同批提交 |
| 2 canary 核心 | `make -C src native-host-tests` | 全绿，含新 `prewalk_canary_test` |
| 2+3 构建 | `ANDROID_NDK_HOME=/home/node/ondk make -C src ghostlock` | 无新增告警（基线已带 `tcp_zerocopy_route.cpp` 中 2 条既有 `-Wsign-conversion`） |
| 2+3 lint | `make -C src lint-tidy` | 无新增发现（基线带 3 条既有：kernelsnitch ArrayBound + backend nullability ×2，工具链漂移） |
| 3 攻击路径 | `python3 tools/cmp_disasm.py build/native/ghostlock.baseline-pass13 build/native/ghostlock` | 8 个攻击函数 IDENTICAL (strict) 或已复核的仅注解差异 |
| 4 配置 | `grep -rn "w1_attempts" app/src/main/assets` | 无剩余 `= 15`；全部 25 |
| 设备门禁 | 冷启动、固定 CPU 对、单 route、KernelSU 未加载；日志在 `Download/ghostlock-debug-log/<time>/` | 延后 —— 本环境无设备（偏差，如实报告） |

环境偏差（如实记录，不静默跳过）：

- 本容器既无 `make` 也无系统 C/C++ 编译器。已置备：便携 GNU make 4.4.1
  （经其 loader 运行的 Alpine apk musl 二进制）+ Zig 0.15.2，均在 `~/tools`；
  主机测试经 `HOST_CXX="<zig> c++ -target x86_64-linux-musl"` 包装器运行。
  zig 驱动默认启用 UBSan，其 musl sysroot 缺少传递 `stdint.h`，故本地包装器
  追加 `-fno-sanitize=all -include stdint.h`（与上游对齐的垫片；环境原因不改
  任何仓库文件）。Android 构建/lint-tidy/cmp_disasm 使用 `/home/node/ondk`
  的真实 NDK r30-beta2 clang。
- 干净 `f8a5b927` 在本环境的既有基线状态：NDK 构建发出 2 条
  `-Wsign-conversion` 告警（`tcp_zerocopy_route.cpp:354,381`）；`lint-tidy`
  报告 3 条发现（kernelsnitch/utils.h ArrayBound；
  cve_2026_43499_backend.cpp NullPassedToNonnull + FixedAddressDereference）。
  门禁解释：pass13 必须引入零条新告警/新发现。
- 无 JDK → `./gradlew :app:testDebugUnitTest` 在此无法运行。批次 4 的
  Kotlin 侧影响仅为资产数值（无代码变更）；读取出厂值的 Kotlin 测试做动态
  比较（ControllerOverrideTest baseline vs reset），钉死 15 的夹具是合成codec
  测试 —— 一致性经 grep + 原生 round-trip 套件验证。
- 无物理设备 → 设备门禁及其归档记录保持开放；分支携主机/NDK/lint/cmp_disasm
  证据交付为待设备状态。

## 明确保留（范围之外）

- `kernelsnitch/`（上游原样）、`LegacyProfileConverter.kt` v1 路径、
  `put32/put64`、`FIELD`/PLAIN/OPT 宏、GLK1 v2 对象分段格式。
- `MM_PARTIALS=5`、所有 `*_settle_us`、`recommended_cpus`/亲和代码。
- threads.cpp consumer 临界区、触发保险、PR#960 握手、武装/解除语义、
  `kWalkGateAdvisory=true`、`kTaskSideReaderAvailable=false`。
- Payload 字布局、戳记偏移、canary 魔法字（`rt_mutex_canary`）、植物
  构建器/检查器（canary 只读消费它们；不引入附加戳记 —— 现有植物图像已携带
  canary 所需的全部期望）。
- Route catalog、profile 字段表、组件模型、`route_catalog_test` /
  `RouteCatalogAgreementTest` 双侧一致性（无新字段/route）。
- TCP/multicast route 及其 consumer。
- `6.1.134-android14-11-maybe-dirty.conf`（已是 `w1_attempts = 25`）。
- 钉住 codec 值（15/3）的合成测试夹具 —— 它们不读出厂资产。

## 进度

- [x] 批次 1：计划文档 EN + ZH 提交（`pass13:` 前缀）— `b678f7c2`
- [x] 批次 2：`walk_replay.hpp` 中 canary 裁决引擎 + stamp 格式化器；
      `prewalk_canary_test` + Makefile 接线；主机测试全绿 — `c66eb7be`
      （38 个二进制，exit 0）
- [x] 批次 3：route 接线（钩子、zerocheck 命名、放置 fail-closed、
      plant_delta 提升）+ 审计记录；NDK 构建 + lint-tidy + cmp_disasm
      —— 见下方验证记录
- [x] 批次 4：`w1_attempts` 15→25（6 资产）+ defaults 文档 EN/ZH 同步 ——
      全部七个出厂 conf 现为 25；Kotlin 侧影响仅为资产数值（夹具按设计不改；
      见兼容性一节）
- [ ] 推送 `codex/pass13-prewalk-canary` 到 origin（不 force）；报告 SHA + 结果
- [ ] 设备门禁 + 归档：延后（环境限制，如实报告）

### 批次 3 验证记录

- NDK 构建（`make -C src ghostlock`，NDK r30-beta2）：exit 0，恰好为 2 条既有
  `-Wsign-conversion` 告警（`tcp_zerocopy_route.cpp:354,381`）；pass13 代码
  零新增告警。
- `make -C src lint-tidy`：恰好为 3 条既有基线发现（kernelsnitch/utils.h
  ArrayBound；cve_2026_43499_backend.cpp ×2）。引擎引入的 1 条新发现
  （`bugprone-misplaced-widening-cast`，detail 格式化器）已通过把 cast 移入
  加法内部修复；重跑与基线持平。
- `tools/cmp_disasm.py build/native/ghostlock.baseline-pass13
  build/native/ghostlock`：6 个可比攻击函数均为 LAYOUT-SHIFT（指令数/形状
  相同；无 SHAPE-DIFF、无 DIFF）。2 个 MISSING 的 multicast worker 在两个
  二进制中都不存在（baseline 自比复现同样的 MISSING 行与 RESULT: FAIL），
  故 FAIL 判定属既有构建配置事实，非 pass13 回归。
- 对全部 112 条差异指令的人工复核（AGENTS.md 对非 strict 结果的要求）：每条
  差异都是 `adrp` 页物化指令，其助记符 + 寄存器操作数字节一致；唯一的变化是
  页立即数，位移为 0 或 ±0x1000 —— 新增代码/字符串引起的页粒度链接布局重定位
  （伴随的 `add #imm12` 字未变，因为页位移保持低 12 位不变）。控制流、算术或
  内存操作数零变化；攻击/准备/回收顺序不变量成立（指令序列等长等形）。按门禁
  契约归类为已复核的注解级差异。

### Pass 13c 附录：batch-4 增量审计 + golden 重冻结

批次 4 将六个 conf 的 `w1_attempts` 从 15 提升到 25。通过真实 controller 双轮捕获
（回退到 15 状态 vs 已提交的 25 状态，各 76 个 release），按 GLK v2 wire 格式逐字段
解码比对：75 个 release 的唯一差异字段均为 `execution.stages/w1_attempts`（15→25）；
`6.1.134-android14-11-maybe-dirty` 零差异（批次 4 前其自身 conf 已显式固定为 25；
注意它与同后缀的 `6.1.25-android14-11-maybe-dirty` 是两个不同 release，后者随共享
调参发生单字段漂移）；违反项 0。`native-doc-golden.sha256` 依据新捕获重新冻结，
覆盖范围从 51 个扩展到全部 76 个内置 release，格式不变（每行 `<release> <sha256>`、
单空格分隔、无注释行）。历史背景：旧 golden 自 `fae103ab`（2026-09-27）之后即被
已知有意变更（`d545b26a`、`8ad312b5`、`a9518142` 及约 15 个新增 profile 提交）失效；
CI 分发被 422 阻断期间该 JVM 锁从未在本地执行。2026-12-30 重冻结；`fae103ab` 时代的
全量字段级审计列为非阻塞后续项。详见英文版 addendum。
