# my_pmr：带无锁快速路径的 PMR 内存池

`include/ckit/my_pmr/pmr_malloc.hpp` 定义 `mypmr::my_pmr<npools>`：一个实现
`memory_resource` 语义的多态内存资源。它面向 **短生命周期、小对象、跨线程释放** 的场景，
设计目标是让「同线程 allocate/free」走无共享锁的位图快路径，而把跨线程释放的同步成本
摊销进每 chunk 的邮箱与周期性 drain。

```cpp
#include <ckit/my_pmr/pmr_malloc.hpp>

mypmr::my_pmr<22> res;                    // 22 档 size class，默认值
void* p = res.allocate(64, 8);            // bytes, alignment（alignment 须为 2 的幂）
res.deallocate(p, 64, 8);                 // 必须与分配时的 (bytes, alignment) 一致
...
res.shutdown();                           // 所有线程已 join、所有 block 已释放之后
```

本实现是实验性/学习性质的，不承诺与 `std::pmr` 的 ABI 或完整 API 兼容；它只复刻
`memory_resource` 的 `allocate` / `deallocate` / `is_equal` 语义。

## 1. 结构分层

```
my_pmr<npools>                  // 对外 memory_resource；域由 npools 决定
 └─ thread_block_list           // 进程级静态域：TCB 链表 + orphan arena + free arena + big-block
     ├─ TCB (thread-local)      // 每线程：22 个 pool + mail_cache + chunk_cache
     │   └─ pool<Domain>        // 每 size class：available_ / full_ 两条 chunk 链
     │       └─ chunk           // 64 KiB、64 KiB 对齐；头部 + 空闲位图 + MPSC 邮箱 + block 区
     └─ shared_arena            // orphan / free 两类自适应 arena，按 size class / hash 分桶
```

- **size class**：22 档（8, 16, 24, 32, 48, …, 4096）；`bytes` 按 alignment 上取整后落档，
  超过最大档走 big-block 旁路。
- **chunk**：固定 64 KiB、64 KiB 对齐，placement-new 在 upstream 分配的内存上；块区起始
  按 `block_size` 对齐，空闲位图（`bitset`，1 = 已分配）与 MPSC 邮箱 `wfcq_mailbox` 位于头部。
- **快速路径**：owner 线程从当前 `available_` chunk 的位图取第一个 0 位（`first_unset()`），
  无锁、无共享缓存行争用；chunk 满后移入 `full_` 链，空 chunk 移入每 TCB 的空 chunk 缓存。
- **跨线程释放**：释放者按 `fib_hash(owner_chunk, 4)` 选 16 个 pending 槽之一；同槽冲突或
  累计字节超阈值（16 KiB）时把整条链 `push_chain` 进 owner chunk 的 MPSC 邮箱。owner 在
  慢路径扫描时按 `drain_threshold = 128` 批量 `drain()`、析构 `block` 并清位图。
- **慢路径**：`try_allocate()` 失败时依次尝试：本池 `scan()` → 复用 TCB 空 chunk 缓存 →
  领养 orphan arena → 领养 free arena → 向 upstream 申请新 chunk。
- **生命周期**：线程退出时 `TCB::abandon()` 把邮箱 flush、空 chunk 交给 free arena、非空
  chunk 交给 orphan arena；`my_pmr::shutdown()` 在“所有线程已 join 且用户 block 已释放”的
  前提下释放所有 TCB、两类 arena 与 big-block 链。
- **自适应回收**：orphan / free arena 每个桶维护 `capacity`、低水位与归还信用。超出容量的
  chunk 在锁外归还 upstream；长期低于水位的桶按指数衰减收缩容量，避免 RSS 永久膨胀。
- **big block**：超过最大 size class 的请求走 64 shard 的带 `std::mutex` 链表，header 放在
  payload 之后的尾部；这是低频路径，不参与无锁快速路径。

## 2. 不变量与契约

1. `deallocate(p, bytes, alignment)` 必须使用与分配时完全一致的 `(bytes, alignment)`。
2. `alignment` 必须是 2 的幂；`bytes == 0` 分配一个最小对齐单元。
3. 同一 `npools` 的所有 `my_pmr<npools>` 实例共享一个进程级静态域，因此可以跨实例释放；
   不同 `npools` 的域不相等（`is_equal` 返回 false）。
4. `shutdown()` 只能在所有工作线程 join、所有用户 block 释放之后调用；调用后继续使用该域
   是未定义行为（Debug 构建有 `assert`）。`shutdown()` 可重复调用。
5. 空 chunk 可能滞留在 TCB 缓存 / arena 中直到 `shutdown()` 或自适应回收，因此 RSS 不保证
   在 `deallocate` 后立即回落。
6. 失败语义：upstream 抛 `std::bad_alloc` 时异常向外传播，已分配资源由 RAII/placement-new
   的清理路径归还。

## 3. 测试与验证

仓库内的 CTest 套件（`tests/my_pmr/`）：

| 测试 | 覆盖 |
|---|---|
| `ckit_test_my_pmr_smoke` | 22 档 size class × 9 种对齐、chunk 内布局、容量/复用、跨档复用、big block、域相等性 |
| `ckit_test_my_pmr_cross` | 远程释放 + owner drain、无 TCB 线程释放、线程 churn/orphan 领养、双模板域并发 |
| `ckit_test_my_pmr_adversarial` | owner 退出与远程释放并发、全 owner 退出后的 orphan 邮箱、零尺寸/大对齐、同 block 轮转释放 |
| `ckit_test_my_pmr_stress` | 8 线程混合 size class + 跨线程 free + big block + churn 随机压力（`<iters> <workers>` 可调） |
| `ckit_test_my_pmr_lifecycle` | 正常释放后 `shutdown()`、orphan 邮箱 drain 后 `shutdown()`、重复 `shutdown()` 幂等 |

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCKIT_BUILD_BENCHMARKS=OFF
cmake --build build -j
ctest --test-dir build -R my_pmr --output-on-failure

# ASan / TSan（全仓库配置；也可只跑 -R my_pmr）
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
      -DCKIT_SANITIZER=address,undefined -DCKIT_BUILD_BENCHMARKS=OFF
cmake --build build-asan -j && ctest --test-dir build-asan -R my_pmr --output-on-failure
```

集成验证（2026-12-05，Ubuntu 22.04 / 12 vCPU / GCC 11.4 / Clang 14 / C++20）：
GCC Release、Clang Release、ASan+UBSan、TSan 下全仓库 **17 / 17** 测试通过，其中 5 个
`my_pmr` 测试全部通过且无 sanitizer 报告；`-Wall -Wextra -Werror` 在断言构建与
`-DNDEBUG` 构建下均无告警。设计演进过程中完整
的 plain / Debug / ASan / TSan / GenMC 证据、尾延迟与消融实验保留在学习包
`MY_PMR_v4_验证与尾延迟报告.md`、`MY_PMR_v4b_验证与尾延迟报告.md` 及其 `pmr_malloc_test/`
日志中（本地材料，不进入本仓库）。

## 4. 已知限制

- **实验性实现**：线程模型与生命周期契约是显式的；不支持在 `shutdown()` 并发时使用域。
- **跨线程释放带宽**：远程释放依赖 owner 的慢路径扫描/按需 drain；极端持续的跨线程 free
  压力下可能出现 chunk 滞留与尾延迟抬升（设计上以孤儿领养与自适应回收缓解）。
- **大块路径有互斥**：big-block 释放使用分片 `std::mutex`；本层不承诺 wait-free。
- **没有 upstream 语义**：`std::pmr::memory_resource` 的 `monotonic_buffer_resource` 等
  标准资源不在此实现；本模块只提供 `my_pmr` 本身。
- **平台**：在 Linux x86-64 + GCC/Clang 上验证；64 KiB chunk 与 cache line 假设按 x86-64
  设定，跨架构需要复测。
