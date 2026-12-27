# my_pmr：面向跨线程释放的无锁快路径 PMR 内存池

`include/ckit/my_pmr/pmr_malloc.hpp` 实现了多态内存资源 `mypmr::my_pmr<npools>`（复刻 `memory_resource` 的 `allocate` / `deallocate` / `is_equal` 语义，支持 `-fno-rtti`），专为**短生命周期小对象、高频跨线程释放**场景设计。当前头文件为 **v5**（滑动窗口回收 + mailbox `empty()` 修复 + 扫描/巡检解耦）。

相比 `std::pmr::synchronized_pool_resource` 在跨线程释放时的全局锁竞争，`my_pmr` 将同线程分配/释放保持在**无共享锁的本地位图快路径**，将跨线程释放摊销为**发送端分槽聚合 + 每 Chunk 非阻塞 MPSC 邮箱**，同时支持全空 Chunk 归还 `upstream` 与线程退出后的孤儿 Chunk 领养复用。

```cpp
#include <ckit/my_pmr/pmr_malloc.hpp>

mypmr::my_pmr<22> res;            // 22 档 size class（8 B ~ 4096 B）
void* p = res.allocate(64, 8);    // alignment 须为 2 的幂
res.deallocate(p, 64, 8);         // (bytes, alignment) 须与分配时一致
// 所有工作线程 join、所有用户对象释放后可显式回收域内资源：
res.shutdown();
```

---

## 1. 核心架构与设计要点

```
my_pmr<npools>                   // 对外 memory_resource 接口；按模板参数隔离域
 └─ thread_block_list            // 进程级静态域：单调增无锁 TCB 链表 + orphan/free arena + big_block
     ├─ TCB (thread-local)       // 每线程：22 档 pool + 16 槽 mail_cache + 空 chunk 缓存
     │   └─ pool                 // 每 size class：available_ / full_ 双链表
     │       └─ chunk            // 64 KiB 且 64 KiB 对齐：头部 + 空闲位图 + MPSC 邮箱 + block 区
     └─ shared_arena             // 孤儿池（按 size class 分桶）与空闲池（按哈希分 16 桶）
```

- **64 KiB 对齐与 O(1) 地址反查**：所有池化 Chunk 按 64 KiB 大小与对齐向 `upstream` 申请，`deallocate(p)` 直接通过位掩码 `p & ~(64 KiB - 1)` 定位 Chunk 头部，无需全局注册表或二分查找。
- **本地快路径零共享锁**：Chunk 内使用非原子空闲位图（`bitset`）与 `allocated_` 计数，仅由 owner 线程读写；满 Chunk 移入 `full_` 链并配合唤醒迟滞，避免在两条链间反复抖动。
- **发送端批量 + 非阻塞邮箱**：跨线程释放按 `fib_hash` 落入线程本地 16 槽 `mail_cache`，发生槽冲突或累计超过 16 KiB 预算时通过侵入式节点 `push_chain` 批量提交到目标 Chunk 的 MPSC 邮箱（`wfcq_mailbox`）。消费侧单次 `drain` 上限 128 块，遇到生产者发布窗口直接截断返回而不自旋，保护尾延迟。
- **v5 邮箱空判据与 129 块修复**：`empty()` 现在仅在 `tail_ == &stub_ && head_ == &stub_` 时成立。`drain(128)` 后若恰好剩 1 个节点（129 块场景），`head_ == tail_` 仍指向那个节点（不是 stub）；旧判据会把这种状态误报为空，导致最后一个释放永远不被 drain、Chunk 无法变为空并进入回收缓存。v5 修正后，后续扫描会 drain 最后一个节点，Chunk 可正常回收与跨档复用（见新增的 `ckit_test_my_pmr_mailbox`）。
- **活跃位图心跳与按需 Drain**：TCB 维护活跃 pool 位图，`scan_mask_ = 15`：每 16 次操作定向推进一次非空 pool 邮箱扫描，防止冷档位邮箱饿死；分配慢路径未命中本地时先对当前 pool 执行按需 `scan()` 再重试，避免持续跨线程释放下的邮箱积压。`scavenge_mask_ = 2047` 与扫描解耦：每 2048 次操作才巡检一个空闲桶；v4 的 `heartbeat_cnt_` 与 pool 级 `op_ticks` 已删除。
- **全生命周期与滑动窗口回收**：TCB 采用单调增无锁链表 + CAS 状态复用，避免跨线程读 `owner` 时产生悬垂指针；线程退出时非空 Chunk 迁入孤儿池，由后续线程优先领养（领养前先 drain 邮箱）。共享空闲池改用 **4 周期滑动窗口**（`kWinSize = 4`）：每个周期记录最低水位 `cur_min`，只有窗口最小值连续 4 个周期都高于 `min_length_` 时，才把冗余底座按 `(excess + 1) / 2` 衰减、单次最多 8 块、锁外归还 `upstream`。`abandon()` 以 `max_length_ = 16` 为目标上限，单次最多归还 `max_return_batch_ = 8`；热路径每次 `abandon` 的输入恒为 4，但 bulk 路径单次输入可能让某桶短暂超过 16（v5 评审记为 V5-01，非泄漏、无持续增长）。
- **大块旁路**：超过最大分档（4096 B）的请求走 64 分片 `std::mutex` 链表（尾部元数据头），与小对象无锁快路径隔离。

### v5 相对上一版（集成 v4 终版）的变化

- `wfcq_mailbox::empty()` 改为 `tail_ == &stub_ && head_ == &stub_`，修复 128 块截断后剩余 1 块的残留问题；新增 127/128/129/130 边界与 129 块跨线程释放回归测试。
- `shared_arena` 用 4 槽滑动窗口替换 `capacity` / `low_water_mark` / `returned_credit` / `adopt_since_scavenge`，消除 v4b 的稳态抖动回归（T2.3A 10/10 `steady 0/0`）。
- 扫描/巡检解耦为 `scan_mask_ = 15`、`scavenge_mask_ = 2047`；删除 `heartbeat_cnt_`、`pool::op_ticks`、`move_nonempty_to`，`TCB` 尺寸 2496 → 2112 字节。
- 代价：回收更慢（窗口冷启动约需第 5 次巡检才开始归还；12→1 约 8 次巡检，约 262k op/桶），`test_rss` 稳态 10 MB（v4b 8 MB）、churn 19 MB（v4b 16 MB）、1M×64B footprint retained 1 MB（v4b 0）；均为非泄漏，`shutdown()` 全部归还。
- `-DNDEBUG` 下最后两处 `bool success` 以 `[[maybe_unused]]` 收尾，断言/NDEBUG 双构建 `-Werror` 均为 0 告警。

---

## 2. 验证与基准摘要

### 正确性与并发验证

仓库提供 6 组 CTest 测试套件（`tests/my_pmr/`）：

| 测试目标 | 覆盖重点 |
|---|---|
| `ckit_test_my_pmr_smoke` | 22 档 size class 与 9 种对齐、块内布局校验、跨档重布局复用、大块、域相等性 |
| `ckit_test_my_pmr_cross` | 跨线程释放与 owner drain、无 TCB 线程释放、线程 churn/孤儿领养、双域并发 |
| `ckit_test_my_pmr_adversarial` | owner 退出与远程释放并发、全 owner 退出后的孤儿邮箱、零尺寸/大对齐、跨线程轮转释放 |
| `ckit_test_my_pmr_stress` | 8 线程随机混合 size class + 跨线程释放 + 大块 + 短命线程 churn 压力测试 |
| `ckit_test_my_pmr_lifecycle` | 正常释放后 `shutdown()`、孤儿邮箱 drain 后 `shutdown()`、重复 `shutdown()` 幂等性 |
| `ckit_test_my_pmr_mailbox` | `wfcq_mailbox::empty()` / `drain()` 在 127/128/129/130 节点的语义（129 块首轮 drain 后 `head==tail` 但非空、再 drain 清空），以及 129 块跨线程释放后单 chunk 复用、无额外 upstream chunk |

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCKIT_BUILD_BENCHMARKS=OFF
cmake --build build -j
ctest --test-dir build -R my_pmr --output-on-failure

# ASan + UBSan（同理可替换为 -DCKIT_SANITIZER=thread 运行 TSan）
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
      -DCKIT_SANITIZER=address,undefined -DCKIT_BUILD_BENCHMARKS=OFF
cmake --build build-asan -j && ctest --test-dir build-asan -R my_pmr --output-on-failure
```

- **编译与工具链**：Ubuntu 22.04 / GCC 11.4 与 Clang 14（C++20），断言构建与 `-DNDEBUG` 下 `-Wall -Wextra -Werror` 均 0 告警，`-fno-rtti` 构建通过。
- **Sanitizer**：GCC Release、Clang Release、ASan+UBSan、TSan 下 6 组 `my_pmr` 测试（全仓库 19/19）全部通过，0 内存错误与 0 数据竞争报告。
- **形式化有界检验**：使用 GenMC v0.10.0 对 `wfcq_mailbox` 的 `push_chain` / `pop` / 非阻塞截断 `drain` 协议进行 RC11 有界模型检验（含故意注入丢尾、漏封口、弱发布等负例），9/9 通过。模型沿用旧 `empty()` 判据，未覆盖 129 边界；v5 的 `empty()` 新语义由确定性单测 + ASan/TSan 覆盖。

### 关键性能指标（v5 验证轮，同机与 v4b/v2 对照）

> 环境：Ubuntu 22.04，12 vCPU Hyper-V VM，GCC 11.4 `-O2 -DNDEBUG -march=native`；单操作尾延迟采用每线程绑核 + `lfence; rdtsc` / `rdtscp; lfence` 离线统计（含约 9.8 ns 空测计时开销，不同轮次间只做同轮相对比较）。

| 场景 | 关键结果（v5） |
|---|---|
| 单线程 16 B / 64 B alloc+free | 约 9.09 / 13.07 ns/op；12 线程独立 64 B 约 7.88 ns/op |
| 跨线程释放高压下 Owner 侧 64 B alloc（3 / 7 远程线程） | p50 19.54 ns，p90 21.17 ns（12/12 轮不反弹），p99 423 / 494 ns，p99.9 605 / 858 ns |
| 8 线程混合负载（95% 小块 + 5% 8~256 KiB 大块，100% 跨线程释放） | 小块 alloc/dealloc p99 为 461 / 412 ns，大块 dealloc p99 为 820 ns |
| 峰值回落（1M x 64 B 分配后全释放，64 KiB mmap 阈值） | 峰值 986 个 Chunk，释放阶段自动归还 964 个（残留 22 = arena 16 + free_cache 6）；RSS 81.7 MB → 11.2 MB |

---

## 3. 接口契约与适用边界

- **参数匹配与对齐**：`deallocate(p, bytes, alignment)` 必须与分配时参数完全一致；`alignment` 须为 2 的幂，`bytes == 0` 返回一个最小对齐单元。
- **按模板分域**：同一 `npools` 的 `my_pmr<npools>` 实例共享进程级静态域（支持跨实例释放），不同 `npools` 相互隔离。
- **显式关停契约**：`shutdown()` 须在所有使用该域的工作线程 `join` 且业务对象全部释放后调用，支持幂等重入；关停后继续使用属于未定义行为（Debug 模式 `assert` 拦截）。
- **RSS 回落时机**：全空 Chunk 会先经过本地与域级缓冲；空闲池的滑动窗口需要 4 个巡检周期（约 262k op/桶）才首次归还，`abandon` 的目标上限为 16（单次最多归还 8）。不保证 `deallocate` 返回瞬间 RSS 立即下降；短命 TCB（< 2048 op）不会触发自身巡检，残留要等后续 adopt 或 `shutdown()` 回收——均非泄漏。
- **范围说明**：本模块专注提供高性能多态池实现，不复刻标准库其他资源（如 `monotonic_buffer_resource`），且不保证与 `std::pmr` 的 ABI 兼容；当前在 Linux x86-64 下验证。
