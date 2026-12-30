# BroadcastSPMC（Disruptor 独立游标广播队列）：算法、RC11 形式化证明与内存序审校

> 本文参照 `ebr_rc11.md`、`xenium_qsbr_smr.md`、`qsbr_eventcount_online形式化证明.md` 与 `chase_lev_rc11.md` 的 C++20 / RC11 形式化框架，对 `broadcast_spmc.hpp` 中的 `ob::BroadcastSPMC<T, MaxConsumers>` 重写完整的正确性证明与内存序审校。全文按函数名定位代码，统一使用 C++20 / RC11 记号，并修正旧版 `spmc_rc11.md` 中关于 `subscribe()` CAS 最小内存序的归因偏差，补全 `ack_batch` 分段确认证明、典型反例集与未验证边界清单。

核心结论先行：
  
1. **两层正交契约闭合非原子槽位 DRF**：第一层在生产者与消费者之间通过 `write_seq_`（正向发布）与 `cursors_[i]`（反向复用 + 跨任期槽位接力）建立 `release`/`acquire` 传递链；第二层通过冷路径 `refresh_min_read_seq()` 与动态 `subscribe()` 之间的一对 `seq_cst` 闸（Dekker 三明治）保证新接入消费者从起点 $w_2$ 起永不被绕圈覆写。因此物理环 `slots_` 可以直接使用普通非原子 `std::vector<T>`，无需像 Chase-Lev 队列那样退化为 `std::atomic<T>`。
    
2. **两阶段动态订阅（`w1` 占位 $\to$ 闸 $\to$ 重读 `w2`）数学上不可省略**：与 EBR 必须「先公告再放闸再读纪元」同构，若试图省去保守占位 `w1` 改为先读 `write_seq_` 再写游标，三明治右半段反向，将直接开出绕圈覆写与长抢占 UAF 窗口。
    
3. **槽位复用接力与全写点审计（纠偏旧版归因）**：`cursors_[i]` 存在多处写点且跨消费者生命周期复用。在 C++20（P0982R1）废除普通写延续 release sequence 后，`subscribe()` 的抢槽 CAS **必须包含 `acquire`** 以继承前任注销者的 `hb` 前缀，且其后每一处普通写（`w2` 修正、`consume_all` 推进、`unsubscribe` 写 `-1`）**都必须为 `release`**。从 RC11 理论最小序看，抢槽 CAS 本身只需 `acquire`（因其作为原子 RMW 天然延续前任注销写的释放序列，且本线程此前无槽位读可发布；旧版所谓「`release` 使占位对生产者可见」属概念偏差），当前代码保留 `acq_rel` 属于零 x86 额外代价的防御性自包含写法。
    
4. **冷路径付全屏障账，热路径零 `seq_cst`**：生产者只在 `w - cached_min_read_seq_ >= cap_` 的追尾冷路径执行 `fence(seq_cst)` 与全槽扫描，消费者只在 `subscribe()` 冷路径执行 `fence(seq_cst)`；正常生产与消费热路径（含 `ack_batch > 0` 分段确认）全为 `release`/`acquire`。
    

## 0. 记号、前置契约与 RC11 公理

### 0.1 记号与代码位置

|**记号**|**含义**|**代码位置**|
|---|---|---|
|$C$|环形缓冲区物理容量（固定 $2^k \ge 16$，永不扩容）|`cap_`（`mask_ = cap_ - 1`）|
|$W_{\text{slot}}(s)$|生产者向 `slots_[s & mask_]` 写入第 $s$ 条消息（非原子写）|`try_publish()` / `try_publish_with()`|
|$W_{\text{pub}}(s + 1)$|生产者发布：`write_seq_.store(s + 1, release)`|`try_publish()` / `try_publish_with()`|
|$F_p$ / $R_{\text{cur}}[i]$|生产者冷路径 `fence(seq_cst)` 与 `cursors_[i].seq.load(acquire)`|`refresh_min_read_seq()`|
|$R_{w1}^X$|消费者 $X$ 保守预读：`w1 = write_seq_.load(relaxed)`|`subscribe()`|
|$W_{\text{cas}}^X(w_1)$|消费者 $X$ 抢槽：`cursors_[i].seq.CAS(-1 -> w1, acq_rel, relaxed)`|`subscribe()`|
|$F_s^X$|消费者 $X$ 订阅闸：`fence(seq_cst)`|`subscribe()`|
|$R_{w2}^X$|消费者 $X$ 起点重读：`w2 = write_seq_.load(acquire)`|`subscribe()`|
|$W_{\text{upd}}^X(w_2)$|若 $w_2 \neq w_1$，修正占位：`cursors_[i].seq.store(w2, release)`|`subscribe()`|
|$R_{\text{pub}}^X$|消费快照读：`w = write_seq_.load(acquire)`|`Subscriber::consume_all()`|
|$R_{\text{slot}}^X(s)$|消费者 $X$ 在回调 `fn` 中读取 `slots_[s & mask_]`（非原子读）|`Subscriber::consume_all()`|
|$W_{\text{adv}}^X(r)$|消费者 $X$ 确认进度：`cursors_[i].seq.store(r, release)`|`Subscriber::consume_all()`|
|$W_{\text{unsub}}^X$|消费者 $X$ 注销释放槽位：`cursors_[i].seq.store(-1, release)`|`unsubscribe()`（经 `reset()` / `~Subscriber()`）|
|$W_{\text{close}}$ / $R_{\text{close}}$|`closed_.store(true, release)` / `closed_.load(acquire)`|`close()` / `is_closed_and_drained()`|
|$sb, rf, sw, hb$|sequenced-before / reads-from / synchronizes-with / happens-before|C++20 `[intro.races]`|
|$mo(x)$ / $cob$|原子对象 $x$ 的修改序 / coherence-ordered-before|C++20 `[atomics.order]/3`|
|$S$|全部 `seq_cst` 操作与 `seq_cst` 闸的单一全序|C++20 `[atomics.order]/4`|

  

### 0.2 前置使用契约

以下契约不属于协议自身检查范围，而是调用方必须遵守的前提：
  
- **单生产者**：`try_publish()`、`try_publish_with()` 及 `close()` 仅由同一生产者线程串行调用（或外部保证所有发布均 $hb$-先于 `close()`，且 `close()` 之后不再发布）；
    
- **单所有者 `Subscriber`**：每个 `Subscriber` 实例同一时刻仅由单一消费者线程操作（若通过移动语义移交另一线程，移交操作自身须具备外部 $hb$ 同步）；
    
- **句柄有效性**：`subscribe()` 在全部 `MaxConsumers` 个槽位已满时返回空 `Subscriber{}`（`q_ == nullptr, id_ == -1`），调用方必须在调用 `consume_all()` / `is_closed_and_drained()` 前检查 `valid()`；
    
- **元素与序号域**：`T` 满足 `std::is_trivially_copyable_v<T>`（且 `fn` 仅以只读方式访问槽位，不修改共享 `slots_[s & mask_]`）；逻辑序号 `int64_t` 单调递增不溢出（$10^9\text{ msg/s}$ 需约 292 年）；
    
- **反压活性纪律**：任何存活且未调用 `reset()`/`~Subscriber()` 的 `Subscriber` 若长期不调用 `consume_all()`，会把 `cached_min_read_seq_` 钉在旧位置并导致 `try_publish*()` 返回 `false`（这是无丢消息广播环的固有反压语义）。
    

### 0.3 所用 C++20 / RC11 公理与传播引理

证明只使用五条标准公理：
  

- **CoRR（读-读一致性，`[intro.races]/17`）**：同线程 $R_1 \xrightarrow{sb} R_2$ 读取同一原子对象 $M$，若 $mo(M)$ 单调不减，则 $\text{val}(R_1) \le \text{val}(R_2)$。
    
- **CoWR（写-读一致性，`[intro.races]/18`）**：若原子写 $W \xrightarrow{hb} R$（同对象 $M$），则 $R$ 读不到 $mo(M)$ 中早于 $W$ 的写（即 $\neg(R \xrightarrow{cob} W)$）。
    
- **C++20 Release Sequence（P0982R1，`[intro.races]/6`）**：以 `release` 写 $A$ 为首的释放序列仅包含 $A$ 自身及其后在 $mo(M)$ 上**连续的原子 RMW 操作**；任何普通原子写（哪怕同线程 `relaxed` 写）都会立即终止前序释放序列。
    
- **公理 `(4.4)`（`[atomics.order]/4.4`）**：若闸 $X \xrightarrow{hb} A$、$B \xrightarrow{hb}$ 闸 $Y$，且同一原子对象上 $A \xrightarrow{cob} B$，则 $X \prec_S Y$。
    
- **传播引理（引理 0，`(4.4)` 的逆否命题）**：设 $W, R$ 为同一原子对象 $M$ 上的写与读，$F_1, F_2$ 为 `seq_cst` 闸。若 $W \xrightarrow{hb} F_1$、$F_1 \prec_S F_2$、$F_2 \xrightarrow{hb} R$，则 $\neg(R \xrightarrow{cob} W)$（$R$ 读不到比 $W$ 旧的值）。
    
    - _证明_：反设 $R \xrightarrow{cob} W$，在 `(4.4)` 中取 $X = F_2, A = R, B = W, Y = F_1$，推出 $F_2 \prec_S F_1$，与 $F_1 \prec_S F_2$ 矛盾。$\blacksquare$
        

$hb$ 管顺序与非原子数据可见性，$S$ 管跨对象的原子“看得见”；跨对象互斥只能靠 `fence(seq_cst)` 借 `(4.4)` 在 $S$ 中切开。
  

## 1. 第一性原理：两层正交同步模型、算法骨架与内存序全景

### 1.1 两层正交同步模型

与 Chase-Lev 工作窃取队列将同步拆成「生命周期同步」与「消费者仲裁」同构，`BroadcastSPMC` 的全部同步账同样分为两层正交职责：
  

|**同步层次**|**核心职责**|**同步原语**|**在 BroadcastSPMC 中的落点**|
|---|---|---|---|
|**第一层：生命周期同步**<br><br><br>（正向发布 & 反向复用 & 跨任期接力）<br>|1. **正向发布**：消费者读取 `slots_[s & mask_]` 时必见生产者完整写入；<br><br><br>2. **反向复用**：生产者绕圈覆写 `slots_[(s + C) & mask_]` 前，所有曾读过 `s` 的消费者已读完（防写上溢）；<br><br><br>3. **槽位接力**：新消费者 B 复用刚注销的消费者 A 的 `cursors_[i]` 时，不斩断 A 留给生产者的反向 $hb$ 链。<br>|仅需 `release` / `acquire`（单对象 $sw$ 与跨任期接力）。|• **正向**：$W_{\text{pub}}$（`release`）$\to$ $R_{\text{pub}}^X$（`acquire`）；<br><br><br>• **反向**：$W_{\text{adv}}^X$ / $W_{\text{unsub}}^X$（`release`）$\to$ $R_{\text{cur}}[i]$（`acquire`）；<br><br><br>• **接力**：$W_{\text{cas}}^B$ 必须带 `acquire` 承接 $W_{\text{unsub}}^A$，且后续 $W_{\text{upd}}^B$ / $W_{\text{adv}}^B$ / $W_{\text{unsub}}^B$ 全为 `release`。<br>|
|**第二层：动态订阅与追尾仲裁**<br><br><br>（Dekker 双闸三明治）<br>|保证运行期中途调用 `subscribe()` 接入的新消费者 B，绝不会同时出现「生产者漏看 B 的占位并绕圈覆写」且「B 读到陈旧 `write_seq_` 进而去读被覆写槽位」。|跨两原子对象（`write_seq_`、`cursors_[i]`）的 Store-Load 互斥，必须用一对 `fence(seq_cst)`（$F_p$ 与 $F_s$）按 $S$ 序二分。|• 生产者冷路径：$W_{\text{pub}}(w^*) \xrightarrow{sb} F_p \xrightarrow{sb} R_{\text{cur}}[i]$；<br><br><br>• 消费者订阅：$W_{\text{cas}}^B(w_1) \xrightarrow{sb} F_s^B \xrightarrow{sb} R_{w2}^B$。<br>|

  

### 1.2 核心算法骨架（与 `broadcast_spmc.hpp` 逐一对应）

C++

```cpp
// ---------- 生产者（单线程）----------
bool try_publish(const T& item) {
  int64_t w = write_seq_.load(relaxed);
  if (w - cached_min_read_seq_ >= cap_) {
    // refresh_min_read_seq(w):
    fence(seq_cst);                                            // F_p
    int64_t min_seq = w;
    for (size_t i = 0; i < MaxConsumers; ++i) {
      int64_t r = cursors_[i].seq.load(acquire);               // R_cur[i]
      if (r >= 0 && r < min_seq) min_seq = r;
    }
    cached_min_read_seq_ = min_seq;
    if (w - min_seq >= cap_) return false;
  }
  slots_[w & mask_] = item;                                    // W_slot(w)（非原子）
  write_seq_.store(w + 1, release);                            // W_pub(w + 1)
  return true;
}

// ---------- 消费者动态订阅（多消费者并发抢槽）----------
Subscriber subscribe() {
  for (size_t i = 0; i < MaxConsumers; ++i) {
    if (cursors_[i].seq.load(relaxed) != -1) continue;
    int64_t expected = -1;
    int64_t w1 = write_seq_.load(relaxed);                     // R_w1
    if (cursors_[i].seq.compare_exchange_strong(
            expected, w1, acq_rel, relaxed)) {                 // W_cas(w1)
      fence(seq_cst);                                          // F_s
      int64_t w2 = write_seq_.load(acquire);                   // R_w2
      if (w2 != w1) {
        cursors_[i].seq.store(w2, release);                    // W_upd(w2)
      }
      return Subscriber(this, i, w2);
    }
  }
  return Subscriber{};
}

// ---------- 消费者消费与注销 ----------
size_t consume_all(Fn&& fn, size_t ack_batch = 0) {
  int64_t w = write_seq_.load(acquire);                        // R_pub
  if (w - local_read_ <= 0) return 0;
  // 按整批（ack_batch == 0）或分段（ack_batch > 0）推进 cur -> next：
  for (/* 每段 [cur, next) ⊆ [local_read_, w) */) {
    for (int64_t s = cur; s < next; ++s) fn(slots_[s & mask_]);// R_slot(s)（非原子）
    local_read_ = next;
    cursors_[id_].seq.store(local_read_, release);             // W_adv(next)
  }
  return w - old_local_read;
}

void unsubscribe(int id) {
  cursors_[id].seq.store(-1, release);                         // W_unsub
}
```

  

### 1.3 全操作内存序全景审校表

下表严格区分 **RC11 理论最小序** 与 **`broadcast_spmc.hpp` 当前实现**，并指出每一处的精确根因：
  

| **函数与原子操作**                                | **所属层次**    | **当前代码内存序**           | **RC11 理论最小序**                                  | **精确根因与工程取舍**                                                                                                             |
| ------------------------------------------ | ----------- | --------------------- | ----------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------- |
| `try_publish*`: `write_seq_.load`          | 单写者自读       | `relaxed`             | `relaxed`                                       | `write_seq_` 仅由唯一生产者写入                                                                                                    |
| `try_publish*`: `write_seq_.store(w+1)`    | 第一层（正向）     | `release`             | `release`                                       | 发布 $W_{\text{slot}}(w)$ 的非原子写                                                                                             |
| `refresh_min_read_seq`: `fence` ($F_p$)    | 第二层（Dekker） | `seq_cst`             | `seq_cst`                                       | 与 $F_s$ 构成全序 $S$ 二分（公理 `(4.4)`）                                                                                           |
| `refresh_min_read_seq`: `cursors_[i].load` | 第一层（反向）     | `acquire`             | `acquire`（或 `relaxed` + 尾部无条件 `fence(acquire)`） | 承接各消费者的 `release` 槽位归还；当前逐槽 `acquire` 对 TSan 友好，ARM64 可选优化见 §3.4                                                          |
| `subscribe`: 预检 `cursors_[i].load`         | 缓存滤波        | `relaxed`             | `relaxed`                                       | 仅跳过忙碌槽位，减少无效 CAS 引起的缓存行 RFO                                                                                               |
| `subscribe`: `w1 = write_seq_.load`        | 第二层         | `relaxed`             | `relaxed`                                       | 仅取保守占位初值；同线程 CoRR 保证 $w_1 \le w_2$                                                                                        |
| `subscribe`: `cursors_[i].CAS(-1 -> w1)`   | 第一层 + 第二层   | `acq_rel` / `relaxed` | **`acquire` / `relaxed`**                       | **`acquire` 不可降级**（承接前任 $W_{\text{unsub}}$ 防 P0982R1 断链）；**`release` 理论可省**（见 §2.3 辨析）；保留 `acq_rel` 在 x86-64 零额外开销且防御性自包含 |
| `subscribe`: `fence` ($F_s$)               | 第二层（Dekker） | `seq_cst`             | `seq_cst`                                       | 锚定 $W_{\text{cas}}(w_1) \xrightarrow{sb} F_s \xrightarrow{sb} R_{w2}$ 入全序 $S$                                             |
| `subscribe`: `w2 = write_seq_.load`        | 第二层         | `acquire`             | **`relaxed`**                                   | `(4.4)` 与 CoRR 均不要求 `acquire`，实际数据同步发生在 `consume_all` 的 $R_{\text{pub}}$；保留 `acquire` 在冷路径无损                              |
| `subscribe`: `cursors_[i].store(w2)`       | 第一层（接力）     | `release`             | **`release`**                                   | 普通写会切断前任释放序列，必须 `release` 将 `CAS(acquire)` 继承的 $hb$ 前缀继续接力                                                                |
| `consume_all`: `write_seq_.load`           | 第一层（正向）     | `acquire`             | `acquire`                                       | 承接 $W_{\text{pub}}(w)$，同步整个 `[local_read_, w)` 槽位写入                                                                       |
| `consume_all`: `cursors_[i].store`         | 第一层（反向）     | `release`             | `release`                                       | 防止 $R_{\text{slot}}(s)$ 下沉越过确认点，同时延续接力链                                                                                   |
| `unsubscribe`: `cursors_[i].store(-1)`     | 第一层（反向）     | `release`             | `release`                                       | 将本任期全部槽位读提交给生产者及下一任槽位复用者                                                                                                  |
| `close`: `closed_.store(true)`             | 关闭协议        | `release`             | `release`                                       | 发布最终序号 $W_{\text{pub}}(W_{\text{final}})$ 与关闭标志                                                                           |
| `is_closed_and_drained`: `closed_.load`    | 关闭协议        | `acquire`             | `acquire`                                       | 同步 `close()` 之前的最终 `write_seq_` 写入                                                                                        |
| `is_closed_and_drained`: `write_seq_.load` | 关闭协议        | `acquire`             | **`relaxed`**                                   | 前序 `closed_.load(acquire)` 已建立 $W_{\text{pub}}(W_{\text{final}}) \xrightarrow{hb} \text{本读}$，CoWR 已够；保留 `acquire` 使其自包含   |

  

## 2. 第一层证明与全写点审计

### 2.1 引理 1（正向数据发布无竞争）

**命题**：对任意活跃消费者 $X$ 执行的非原子槽位读 $R_{\text{slot}}^X(s)$，恒有 $W_{\text{slot}}(s) \xrightarrow{hb} R_{\text{slot}}^X(s)$。
  
**证明**：
  

1. $X$ 仅在 `consume_all()` 中经 $R_{\text{pub}}^X$（`write_seq_.load(acquire)`）读到满足 $s < w$（即 $w \ge s + 1$）的值后，才读取 `slots_[s & mask_]`。
    
2. 因 `write_seq_` 仅由单生产者按 $+1$ 递增写入，故 $W_{\text{slot}}(s) \xrightarrow{sb} W_{\text{pub}}(s + 1) \xrightarrow{sb} W_{\text{pub}}(w)$（当 $w = s + 1$ 时后两项为同一写）。
    
3. $R_{\text{pub}}^X$ 读取 $W_{\text{pub}}(w)$ 建立 $W_{\text{pub}}(w) \xrightarrow{sw} R_{\text{pub}}^X \xrightarrow{sb} R_{\text{slot}}^X(s)$。
    
4. 由 $hb$ 传递性得 $W_{\text{slot}}(s) \xrightarrow{hb} R_{\text{slot}}^X(s)$。$\blacksquare$
    

### 2.2 引理 2（跨任期槽位复用接力链与 C++20 P0982R1 闭环）

**命题**：设消费者 $X$ 占有槽位 `cursors_[i]` 期间完成了槽位读 $R_{\text{slot}}^X(s)$，随后在该任期内释放了对 $s$ 的占用（经由满足 $r > s$ 的推进写 $W_{\text{adv}}^X(r)$，或经由注销写 $W_{\text{unsub}}^X$ 写回 `-1`），记该释放写为 $W_{\text{rel}}^X$。则对 `mo(cursors_[i])` 中任意满足 $W_{\text{rel}}^X \preceq_{mo} W^*$ 的写 $W^*$，只要生产者经 $R_{\text{cur}}[i]$（`load(acquire)`）读到 $W^*$，恒有：
  
$$R_{\text{slot}}^X(s) \xrightarrow{hb} R_{\text{cur}}[i]$$
**证明（对槽位任期交替次数 $k$ 归纳）**：
  

- **基例（$k = 0$，$W^*$ 仍在 $X$ 同一任期内）**： $W^*$ 要么是 $W_{\text{rel}}^X$ 本身，要么是 $X$ 随后发出的 `consume_all()` 推进写或 `unsubscribe()` 注销写，全为 `release` 写。故：
    
    $$R_{\text{slot}}^X(s) \xrightarrow{sb} W_{\text{rel}}^X \xrightarrow{sb} W^* \xrightarrow{sw} R_{\text{cur}}[i]$$
- **归纳步（任期由持有者 $A$ 经注销与抢槽移交给继任者 $B$）**： 设 $A$ 在其任期末尾执行 $W_{\text{unsub}}^A$（`store(-1, release)`），由归纳假设已有 $R_{\text{slot}}^X(s) \xrightarrow{hb} W_{\text{unsub}}^A$（当 $A = X$ 时由 $sb$ 直接给出）。 因 `cursors_[i]` 从 `-1` 变为非负值的唯一途径是 `subscribe()` 的成功 CAS，继任者 $B$ 的 $W_{\text{cas}}^B$ 必然读取 $W_{\text{unsub}}^A$：
    
    1. 若 $W^* = W_{\text{cas}}^B$：$W_{\text{cas}}^B$ 既是 `acq_rel` 写（自身为 `release` 且借 `acquire` 与 $W_{\text{unsub}}^A$ 建立 $sw$），同时也是紧接在 $W_{\text{unsub}}^A$ 之后的原子 RMW（落入 $W_{\text{unsub}}^A$ 的释放序列），故 $R_{\text{cur}}[i]$ 读到它必然建立 $W_{\text{unsub}}^A \xrightarrow{hb} R_{\text{cur}}[i]$；
        
    2. 若 $W^*$ 是 $B$ 任期内更晚的任意普通写（$W_{\text{upd}}^B(w_2)$、$W_{\text{adv}}^B(r)$ 或 $W_{\text{unsub}}^B$）：这些普通写虽然终止了 $W_{\text{unsub}}^A$ 的释放序列，但因为 $W_{\text{cas}}^B$ 包含 **`acquire`**，已经先建立了 $W_{\text{unsub}}^A \xrightarrow{sw} W_{\text{cas}}^B$；而 $B$ 的全部后续写点又均标为 **`release`**，于是构成完整接力链：
        
        $$R_{\text{slot}}^X(s) \xrightarrow{hb} W_{\text{unsub}}^A \xrightarrow{sw} W_{\text{cas}}^B \xrightarrow{sb} W^*(\text{release}) \xrightarrow{sw} R_{\text{cur}}[i]$$
    3. 若 $B$ 随后注销并移交给任期 $k + 2$，由上述 (2) 得 $R_{\text{slot}}^X(s) \xrightarrow{hb} W_{\text{unsub}}^B$，归纳闭环。$\blacksquare$
        

### 2.3 全写点审计与深度辨析：`subscribe()` CAS 的两半语义

对照 `ebr_rc11.md` §7.3、`xenium_qsbr_smr.md` §5.2 与 `chase_lev_rc11.md` §2.1，这里呈现出完全同构的 **跨模块全写点审计铁律**：一旦某个对外可见的同步字段存在**多个写点**且跨越**线程/槽位生命周期**，必须把该字段上的全部写点拉成一张表逐一验明是否会覆盖或屏蔽前序 `release` 上下文。
  
`cursors_[i]` 共有四处写点：$W_{\text{cas}}$、$W_{\text{upd}}$、$W_{\text{adv}}$、$W_{\text{unsub}}$。把 $W_{\text{cas}}$ 的 `acquire` 与 `release` 两半拆开审视，能澄清旧版文档中一处容易混淆的直觉：
  

1. **为什么 $W_{\text{cas}}$ 的 `acquire` 绝对不可省**： 若将 $W_{\text{cas}}^B$ 降为仅 `release`（无 `acquire`），它确实还能作为 RMW 延续 $W_{\text{unsub}}^A$ 的释放序列；但只要紧接着 $B$ 执行了任意一次普通写（`w2 != w1` 时的 $W_{\text{upd}}^B$、随后的 $W_{\text{adv}}^B$ 或 $W_{\text{unsub}}^B$），按 C++20 P0982R1，普通写立刻斩断 $W_{\text{unsub}}^A$ 的释放序列，且 $W_{\text{unsub}}^A \to W_{\text{cas}}^B$ 之间缺失 $sw$ 边，导致生产者读到 $B$ 的写时与前任 $A$ 之间只剩 **0 条 $hb$ 边**（详细反例见 §5.3）。
    
2. **为什么 $W_{\text{cas}}$ 的 `release` 在 RC11 下理论上可省（纠偏旧版表述）**： 旧版 `spmc_rc11.md` 称「`release` 使占位对生产者可见」——这是常见的内存模型误区。在 C++20 / RC11 中，**`release` 从不负责让单次原子写本身对其他线程可见**（占位能否被生产者看见，完全由 Dekker 双闸 $F_s / F_p$ 借公理 `(4.4)` 强制，与 `release` 无关）；`release` 的唯一作用是把写之前的内存访问发布给以 `acquire` 读到本次写的读者。 而在 $W_{\text{cas}}^B$ 之前：
    
    - 消费者 $B$ 自身尚未访问过任何 `slots_[]` 槽位，没有本线程的非原子数据需要发布；
        
    - 前任 $A$ 的非原子访问已由 $W_{\text{unsub}}^A$（`release`）发布；即便 $W_{\text{cas}}^B$ 仅标为 `acquire`（无 `release`），它仍是紧跟在 $W_{\text{unsub}}^A$ 之后的原子 RMW，按 `[intro.races]/6` 依然落入 $W_{\text{unsub}}^A$ 的释放序列，生产者用 `acquire` 直接读到 $W_{\text{cas}}^B$ 时依然与 $W_{\text{unsub}}^A$ 建立 $sw$！ 因此 $W_{\text{cas}}^B$ 的 **RC11 理论最小序是 `acquire` / `relaxed`**。`broadcast_spmc.hpp` 当前保留 `acq_rel` / `relaxed`（x86-64 下 `lock cmpxchg` 本身就是全屏障，零额外指令），属于良好的防御性工程写法。
        

### 2.4 为何 `slots_` 可以是普通非原子 `std::vector<T>`

对照 `chase_lev_rc11.md` §2.4，环形槽位是否必须包装为 `std::atomic<T>`，取决于协议是**先读后仲裁**还是**先防覆写后读取**：
  

|**维度**|**Chase-Lev Work-Stealing Deque**|**BroadcastSPMC（Disruptor 独立游标）**|
|---|---|---|
|读槽位与所有权确认顺序|**先投机读槽位** $\to$ **后 CAS 仲裁**|**先靠游标防覆写** $\to$ **后读取已发布快照 `[local_read_, w)`**|
|失败/过期线程能否触碰槽位|**能**（挂起恢复后仍会读已绕圈覆写的槽位）|**不能**（无投机读；任何消费读必位于有效游标保护窗口内）|
|槽位元素类型要求|必须 `std::atomic<T>`（兜底失败路径并发读）|普通 `std::vector<T>` 即可（由引理 1 + 定理 1 保证全局零并发读写）|

  

## 3. 第二层证明：冷路径 Dekker 三明治与绕圈防覆写

### 3.1 闸的两个职责与跨线程三明治

与 `ebr_rc11.md` §3 完全一致，同一道 `seq_cst` 闸从两侧看承担两种职责：
  

- **写后职责**：$\text{写} \xrightarrow{hb} \text{闸}$ $\implies$ 把写锚定在闸前，用于挡住对方读回旧值；
    
- **读前职责**：$\text{闸} \xrightarrow{hb} \text{读}$ $\implies$ 让后续读受全序 $S$ 约束，用于排除漏看。
    

生产者冷路径 $F_p$ 与新消费者订阅 $F_s^B$ 构成对称的跨线程双三明治（用于对 $F_p$ 与 $F_s^B$ 在 $S$ 中的先后作二分）：
  

|**方向**|**左半（写 → 闸）**|**中（全序 S）**|**右半（闸 → 读）**|**传播引理推论**|
|---|---|---|---|---|
|**情形 1（生产者闸在前）**|$W_{\text{pub}}(w^*) \xrightarrow{sb} F_p^*$|$F_p^* \prec_S F_s^B$|$F_s^B \xrightarrow{sb} R_{w2}^B$|$w_2 \ge w^*$（新消费者起点必不早于 $w^*$）|
|**情形 2（订阅闸在前）**|$W_{\text{cas}}^B(w_1) \xrightarrow{sb} F_s^B$|$F_s^B \prec_S F_p^*$|$F_p^* \xrightarrow{sb} R_{\text{cur}}^*[i]$|$R_{\text{cur}}^*[i]$ 必见 $W_{\text{cas}}^B(w_1)$ 或更晚的写（绝不漏看为旧 `-1`）|

  

### 3.2 定理 1（无写上溢 / 反向生命周期安全，含 `ack_batch` 分段确认）

**命题**：设任意消费者 $B$ 经由 `subscribe()` 获得槽位 $i$ 与起始逻辑序号 $w_2$，并在其任期内实际执行了槽位读 $R_{\text{slot}}^B(s)$（必满足 $s \ge w_2 \ge 0$）。若生产者此后向同一物理槽位执行绕圈覆写 $W_{\text{slot}}(s + C)$，则必有：
  
$$R_{\text{slot}}^B(s) \xrightarrow{hb} W_{\text{slot}}(s + C)$$
（对更晚的绕圈覆写 $W_{\text{slot}}(s + mC)$，$m \ge 2$，由单生产者 $W_{\text{slot}}(s + C) \xrightarrow{sb} W_{\text{slot}}(s + mC)$ 传递覆盖；结合引理 1，任意物理槽位上的全部读写均严格 $hb$-有序，构成全局 DRF。）
  
**证明**：
  
#### 第一步：锁定放行覆写的最近一次扫描调用 $P^*$

生产者在执行 $W_{\text{slot}}(s + C)$ 前，必先通过反压判定：
  
$$(s + C) - \text{cached\_min\_read\_seq\_} < C \iff \text{cached\_min\_read\_seq\_} > s$$
由于 `write_seq_` 初值为 $0$ 且单调递增，每条被读取的序号满足 $0 \le w_2 \le s$；而 `cached_min_read_seq_` 初始值为 $0 \le s$，因此**在首圈 $w < C$ 结束后、执行 $W_{\text{slot}}(s + C)$ 之前，生产者必然至少执行过一次 `refresh_min_read_seq()`**。
  
取 $W_{\text{slot}}(s + C)$ 之前**最近一次**对 `refresh_min_read_seq` 的调用（可能发生在本次 `try_publish(s + C)` 内部，也可能发生在更早的 `try_publish` 中，且无论之前 `cached_min_read_seq_` 是否因陈旧 `w1` 发生过短暂回落，本次反压检查读取的必是这最后一次调用写入的值），记为 $P^* = \text{refresh\_min\_read\_seq}(w^*)$，其返回值记为 $m^*$，其闸记为 $F_p^*$，扫描槽位 $i$ 的读记为 $R_{\text{cur}}^*[i]$。由此可得三条硬约束：
  

1. $R_{\text{cur}}^*[i] \xrightarrow{sb} W_{\text{slot}}(s + C)$；
    
2. 因 `min_seq` 初值为 $w^*$ 且循环只减不增，必有**严格不等式**：
    
    $$w^* \ge m^* > s \ge w_2 \ge 0$$
    
    （注意：即使此前无消费者在线使 $P^*$ 将 `cached_min_read_seq_` 快进到 $w^*$，若 $w^* = s$ 仍无法满足严格不等式 $m^* > s$，生产者绝不可能凭 $m^* = s$ 跳过扫描直接覆写 $s + C$。）
    
3. 由 $w^* \ge 1$ 及单生产者按 $+1$ 递增发布，必已先执行过 $W_{\text{pub}}(w^*)$，故 $W_{\text{pub}}(w^*) \xrightarrow{sb} F_p^*$。
    

#### 第二步：对 $(F_p^*, F_s^B)$ 在全序 $S$ 中二分

- **情形一：$F_p^* \prec_S F_s^B$（生产者扫描闸在前）** 已知 $W_{\text{pub}}(w^*) \xrightarrow{sb} F_p^* \prec_S F_s^B \xrightarrow{sb} R_{w2}^B$。由传播引理（引理 0），$\neg(R_{w2}^B \xrightarrow{cob} W_{\text{pub}}(w^*))$。因 `mo(write_seq_)` 与数值序同构，得 $w_2 \ge w^*$，与第一步的 $w^* > w_2$ **矛盾**。故情形一不可能发生。
    
- **情形二：$F_s^B \prec_S F_p^*$（消费者订阅闸在前）** 已知 $W_{\text{cas}}^B(w_1) \xrightarrow{sb} F_s^B \prec_S F_p^* \xrightarrow{sb} R_{\text{cur}}^*[i]$。由传播引理（引理 0），$\neg(R_{\text{cur}}^*[i] \xrightarrow{cob} W_{\text{cas}}^B(w_1))$，故 $R_{\text{cur}}^*[i]$ 读到 `mo(cursors_[i])` 中某个满足 $W_{\text{cas}}^B(w_1) \preceq_{mo} W^*$ 的写 $W^*$。按 $W^*$ 是否位于 $B$ 释放槽位 $s$ 之前分两子情况：
    
    - **子情况 2a（$W^*$ 属于 $B$ 释放 $s$ 之前的任期内写）**： 枚举 $B$ 在完成 $R_{\text{slot}}^B(s)$ 并释放 $s$ 之前可能写入 `cursors_[i]` 的全部写点：
        
        1. $W_{\text{cas}}^B(w_1)$：由 $R_{w1}^B \xrightarrow{sb} R_{w2}^B$ 及单变量 CoRR，有 $0 \le w_1 \le w_2 \le s$；
            
        2. $W_{\text{upd}}^B(w_2)$：写入值为 $w_2 \in [0, s]$；
            
        3. 更早的确认写 $W_{\text{adv}}^B(r')$（**同时覆盖 `ack_batch == 0` 整批与 `ack_batch > 0` 分段确认**）：无论是否分段，每次 `cursors_[i].seq.store(next, release)` 仅在循环读完 `[cur, next)` 之后写入 `next`，且 `local_read_` 单调推进；在 $R_{\text{slot}}^B(s)$ 之前已执行的任意分段确认写，其 `next` 必然满足 $0 \le r' \le s$（当前段及后续待读段仍满足 $s \ge \text{cur}$）。
            
        
        综上，只要 $W^*$ 落在子情况 2a，读到的值 $r$ 恒满足 $0 \le r \le s$。于是在 $P^*$ 中 `if (r >= 0 && r < min_seq) min_seq = r` 强制推出 $m^* \le r \le s$，与 $m^* > s$ **矛盾**！ （推论：若 $B$ 永久停留在 $s$ 既不推进也不注销，则所有可能写都落在子情况 2a，从而 $W_{\text{slot}}(s + C)$ 永远无法发生——反压保护严格成立。）
        
    - **子情况 2b（$W^*$ 晚于或等于 $B$ 对 $s$ 的首次释放写 $W_{\text{rel}}^B$）**： 即 $B$ 已在 $R_{\text{slot}}^B(s)$ 之后通过满足 $r'' > s$ 的 $W_{\text{adv}}^B(r'')$（含 `ack_batch > 0` 跨过 $s$ 的那一段确认写）或 $W_{\text{unsub}}^B$ 释放了 $s$，且 $W_{\text{rel}}^B \preceq_{mo} W^*$（$W^*$ 可属于 $B$ 本任期，或后续接管槽位 $i$ 的任意新消费者）。 直接套用**引理 2**，得 $R_{\text{slot}}^B(s) \xrightarrow{hb} R_{\text{cur}}^*[i]$；再结合第一步的 $R_{\text{cur}}^*[i] \xrightarrow{sb} W_{\text{slot}}(s + C)$，即得：
        
        $$R_{\text{slot}}^B(s) \xrightarrow{hb} W_{\text{slot}}(s + C)$$

两情形穷尽，定理得证。$\blacksquare$
  

### 3.3 边界审计：`w1` 预读与 `CAS` 之间的长抢占窗口

设新消费者 $B$ 刚读完 `w1 = write_seq_.load(relaxed)`（例如读到 `0`）就被操作系统长时间挂起，期间生产者已推进到 `write_seq_ = 100000`（远超 `cap_`），随后 $B$ 恢复并 CAS 成功将过期的 `0` 写入 `cursors_[i]`：
  

- **安全性零受影响**：定理 1 从未假设 $w - w_1 < C$，仅依赖 CoRR 给出 $w_1 \le w_2 \le s$；$B$ 的真实起始消费点是 $F_s^B$ 之后重读的 $w_2 = 100000$，绝不会触碰已覆写的 $[w_1, w_2)$。
    
- **活性影响仅限瞬时保守反压**：若生产者在 $W_{\text{cas}}^B(w_1)$ 与 $W_{\text{upd}}^B(w_2)$ 之间的极短窗口内触发 `refresh_min_read_seq()`，会看到过期的 `0` 导致 `cached_min_read_seq_` 短暂回落、`try_publish()` 暂时返回 `false`；待 $B$ 执行完 $W_{\text{upd}}^B(w_2)$ 后，生产者下次扫描立刻解除反压。


#### 修正占位与两种 $S$ 序的关系

你的直觉非常敏锐——你察觉到「修正占位」似乎是冲着注册闸在前（$F_s \prec_S F_p$）那条分支去的。顺着这个直觉再往前推半步，就能把整个因果链钉死。
  
##### 1. 先切开两件事：「重读 `w2`」与「修正占位 `store(w2)`」

看 `subscribe()` 的核心四行：
  
```cpp
if (cursors_[i].seq.compare_exchange_strong(expected, w1, acq_rel, relaxed)) { // (1) 占位 w1
    std::atomic_thread_fence(std::memory_order_seq_cst);                       // (2) 切刀 F_s
    int64_t w2 = write_seq_.load(std::memory_order_acquire);                   // (3) 重读 w2
    if (w2 != w1) {
        cursors_[i].seq.store(w2, std::memory_order_release);                  // (4) 修正占位
    }
    return Subscriber(this, static_cast<int>(i), w2);                          // 以 w2 为起点
}
```

把 (3) 和 (4) 彻底剥离：
  
- **(3) 重读 `w2` 并赋给 `local_read_`**：管的是**安全性**。
    
    - 在 $F_p^* \prec_S F_s$（扫描闸在前）时，生产者漏看了我并放行了覆写，重读 `w2` 保证 $w_2 \ge w^*$，把我跳过所有可能被覆写的旧槽位；
        
    - 即使在 $F_s \prec_S F_p^*$（注册闸在前）时，如果在读完 `w1` 到执行 `CAS(-1 -> w1)` 之间我被长抢占，生产者早在 $F_s$ 之前就已经绕圈覆写过 `w1` 了，重读 `w2` 同样负责跳过抢占期间已经失效的旧区间 $[w_1, w_2)$。
        
- **(4) 修正占位 `cursors_[i].store(w2, release)`**：**与安全性完全无关**！ 假设把第 (4) 步整段删掉，让 `cursors_[i]` 继续留着 `w1`，同时依然返回 `Subscriber(this, i, w2)`：
    
    - 回看定理 1 的证明，无论 $F_p^* \prec_S F_s$ 还是 $F_s \prec_S F_p^*$，安全证明一行都不依赖 `W_upd(w2)`——因为 $w_1 \le w_2 \le s$，留着更小的 `w1` 只会把生产者拦得更早，绝不会放它覆写 `s + cap_`。
        

##### 2. 那删掉修正占位到底会出什么事？——**永久反压死锁**

看 `consume_all()` 的前两行：
  
```cpp
const int64_t w = q_->write_seq_.load(std::memory_order_acquire);
const int64_t avail = w - local_read_;
if (avail <= 0) return 0;   // 没有新消息，直接返回，不会写回 cursors_[id_]！
```

如果删掉第 (4) 步修正占位，只需一次普通的线程抢占就能立刻制造**死锁**：
  
1. 设环容量 `cap_ = 16`。消费者 B 读到 `w1 = 0` 后被操作系统挂起；
    
2. 期间生产者正常发布了 16 条消息（`write_seq_ = 16`）；
    
3. 消费者 B 恢复执行：`CAS(-1 -> 0)` 把 `cursors_[0]` 写成了过期的 `0`，经过 $F_s$ 后重读到 `w2 = 16`，构造出 `local_read_ = 16` 的 `Subscriber`；
    
4. 生产者调用 `try_publish` 发布第 `16` 条：触发 `refresh_min_read_seq(16)`，读到 `cursors_[0] == 0`，算出 `16 - 0 >= 16`，**返回 `false` 拒绝发布**，`write_seq_` 永远停在 `16`；
    
5. 消费者 B 循环调用 `consume_all()`：每次读到 `write_seq_ == 16`，算出 `avail = 16 - 16 = 0`，**直接 `return 0`，永远不会去更新 `cursors_[0]`**。
    

结果是完美的循环互等：**生产者等消费者把 `cursors_[0]` 推过 `0`，消费者等生产者把 `write_seq_` 推过 `16`**——整个队列永久卡死。
  
（即便抢占没超过整整一圈，即 $0 < w_2 - w_1 < C$，虽然还能勉强发几条消息让消费者解除阻塞，但在消费者下次拉取前，环形缓冲区的有效容量被凭空吃掉了 $w_2 - w_1$，会引发无意义的虚假反压。）
  

##### 3. 为什么不是“只在 $F_s \prec_S F_p$ 下才需要，因无法区分才都做”？

这里藏着一个很容易混淆的视角差：**全序二分 $(F_p, F_s)$ 是针对“某一次具体的扫描调用 $P$”而言的，但生产者一生中会调用无数次 `refresh_min_read_seq()`**。
  
- 你的直觉有一半完全准确：真正触发上述卡死的，确实是**某次扫描落在 $F_s$ 之后（$F_s \prec_S F_p$）**，从而看到了那个陈旧的 `w1`；
    
- 但反过来问：假设在 B 订阅的这一刻，生产者刚好并发执行了一次扫描 $P_1$ 且恰好满足 **$F_{p1} \prec_S F_s$**（扫描闸在前，$P_1$ 没看到 `w1`），这时难道就可以不修正占位吗？ **不行！** 因为 $P_1$ 放行了当前消息，让 `write_seq_` 继续往前走；紧接着生产者再往后推、触发**下一次**扫描 $P_2$ 时，由生产者自身程序序 $F_{p1} \xrightarrow{sb} F_{p2}$，这一次扫描 $P_2$ 落在 $F_s$ 之后（$F_s \prec_S F_{p2}$），还是会正面撞死在那个没被修正的 `cursors_[0] == 0` 上——而此时 B 早已通过 `w2` 把自己的 `local_read_` 设在了最新的 `write_seq_` 上，照样触发上面的永久互锁！

换句话说，**只要 `w1` 停留在小于 `w2` 的过期位置，无论当前并发的那次扫描排在 $F_s$ 之前还是之后，这颗定时炸弹都留在 `cursors_[i]` 里等着下一轮扫描去踩**。所以修正占位不是“因为分不清当前哪边在前而被迫做的冗余动作”，而是只要 `w2 != w1` 就必须立刻拆弹的活性刚需。
  

#### 对照 `liburcu` 与 `EBR`：为什么有的当场修，有的能拖延？

把这三者并排对比，就能彻底看穿“第四步修正”的取舍边界：
  

- **`BroadcastSPMC` 必须当场修**：因为消费者只有消费到新消息（`write_seq_ > local_read_`）才会推进游标；一旦过期 `w1` 把生产者堵死，消费者就永远拿不到新消息，形成**生产-消费死锁闭环**，必须在 `subscribe()` 内部立刻收口到 `w2`。
    
- **`EBR` 必须当场修（`update_local_epoch(e)`）**：如果不把 `local_epoch` 从旧值追平到 `e`，虽然不会像固定环一样死锁，但这个线程会在整个临界区期间把 `global_epoch` 永久钉死在 `e`，且所有线程的本地退休链持续膨胀无法回收。
    
- **`liburcu` `thread_online()` 敢不修（延迟到下次 QS）**：因为 RCU 读者退出临界区并调用 `quiescent_state()` 是由读者自身业务流驱动的，**不依赖写者先产出新数据**，不存在循环死锁——即使 `ctr` 暂时停在旧 `gp1` 把写者多拦了一小会儿，读者走出当前临界区时一定会主动执行 `quiescent_state()` 重读新 `gp`、更新 `ctr` 并唤醒写者。
    

所以，这整套跨协议的底层规律可以压缩成一句话：**重读定的是安全边界（解决无锁下无法原子“读+公告”的本质困境），修正收的是活性边界（在单调空间里无需重放屏障即可拆掉旧占位留下的阻塞炸弹）；能不能推迟修正，只取决于「对手被堵住后，我自己还能不能靠外部推进把旧占位覆盖掉」**。


### 3.4 工程优化注记：ARM64 下的 `refresh_min_read_seq()`

当前 `refresh_min_read_seq()` 在循环内对每个槽位执行 `cursors_[i].seq.load(acquire)`（x86-64 下零额外指令，且天然适配 TSan）。在 ARM64 且 `MaxConsumers` 较大时，可仿照 `ebr.hpp` / `xenium_qsbr.hpp` 将循环内降为 `relaxed` 读，并在循环结束后补一道 `fence(acquire)`（按 `[atomics.fences]/4` 一次性同步全部 `MaxConsumers` 次读）。若采用该改法，必须遵守 EBR/QSBR 的**无条件获取闸铁律**——该 `fence(acquire)` 必须排在循环结束、`cached_min_read_seq_ = min_seq` 之前无条件执行，严禁放入 `if (w - min_seq < cap_)` 之类的条件分支内部（否则即使本次 `try_publish` 失败，更新后的 `cached_min_read_seq_` 也可能在未来被快路径复用而缺少 $hb$）。
  

## 4. 关闭与排空协议证明（`close()` / `is_closed_and_drained()`）

### 定理 2（零丢消息关闭与排空）

**前提**：单生产者完成最后一条消息发布 $W_{\text{pub}}(W_{\text{final}})$ 后调用 `close()`（即 $W_{\text{pub}}(W_{\text{final}}) \xrightarrow{sb} W_{\text{close}}$），此后不再发布新消息。
  
**命题**：对任意已订阅消费者 $X$，一旦 `is_closed_and_drained()` 返回 `true`，则 $X$ 已通过 `consume_all()` 完整消费了 $[w_2, W_{\text{final}})$ 内的每一条消息，绝不遗漏。
  
**证明**：
  

1. `is_closed_and_drained()` 返回 `true` 当且仅当短路 `&&` 的左半 $R_{\text{close}}$（`closed_.load(acquire)`）读到 `true`，且右半 `local_read_ >= write_seq_.load(acquire)` 成立。
    
2. $R_{\text{close}}$ 读到 $W_{\text{close}}$ 建立同步边：
    
    $$W_{\text{pub}}(W_{\text{final}}) \xrightarrow{sb} W_{\text{close}}(\text{release}) \xrightarrow{sw} R_{\text{close}}(\text{acquire}) \xrightarrow{sb} \text{write\_seq\_.load}$$
3. 由 CoWR（写-读一致性），`write_seq_.load` 读不到比 $W_{\text{final}}$ 更旧的值；又因 $W_{\text{final}}$ 是最终值，该次读**必然**返回 $W_{\text{final}}$（即使它降级为 `relaxed` 依然成立）。
    
4. 于是 `local_read_ >= W_final` 成立，而 `local_read_` 仅随 `consume_all()` 消费并推进，故 $[w_2, W_{\text{final}})$ 已全部消费完毕。$\blacksquare$
    

**两种常见消费退出循环的完备性**：
  

- **形态 A**：`while (!sub.is_closed_and_drained()) { sub.consume_all(fn); }` 若生产者已 `close()` 且存在未消费消息，`is_closed_and_drained()` 必读到 `write_seq_ == W_final > local_read_` 而返回 `false`；随后 `consume_all()` 的 `write_seq_.load(acquire)` 借同线程 CoRR 必读到 `W_final` 并消费完结，下一轮循环安全退出。
    
- **形态 B**：`for (;;) { if (sub.consume_all(fn) == 0 && sub.is_closed_and_drained()) break; }` 若 `consume_all()` 恰好在末批发布前读到旧 `w` 返回 `0`，随后 `is_closed_and_drained()` 若见 `closed_ == true` 则必见 `W_final > local_read_` 返回 `false`（不退出）；若见 `closed_ == false` 也返回 `false`（不退出），下一轮继续拉取，同样零丢失。
    

## 5. 五个典型反例与 RC11 冲突图

### 5.1 反例一：删去 $F_p$ 或 $F_s$（Dekker 失效 $\implies$ 绕圈覆写非原子竞争）

缺少 $F_p$ 或 $F_s$ 任意一道 `seq_cst` 闸，公理 `(4.4)` 失去对端锚点，两对象（`write_seq_`、`cursors_[i]`）出现经典 Store Buffering 双向漏看：
  
Plaintext

```
Producer（w = C）                           Consumer B（subscribe）
-----------------------------------------   -----------------------------------------
W_pub(C): write_seq_.store(C, release)      W_cas(0): cursors_[0].CAS(-1 -> 0, acq_rel)
// [缺失 F_p]                               // [缺失 F_s]
R_cur[0]: cursors_[0].load(acq) == -1!      R_w2: write_seq_.load(acq) == 0! (旧值)
// 漏看 B，cached_min_read_seq_ = C         // B 以 w2 = 0 启动，consume_all 读 slots_[0]
W_slot(C): 覆写 slots_[0] (非原子写)         R_slot(0): 读 slots_[0] (非原子读)
          ================> RC11 Non-atomic race / 读脏数据！<================
```

把 `write_seq_.store` 或 `cursors_[0].CAS` 单独改成 `seq_cst` 也救不了：跨对象累积性只属于成对的 `fence(seq_cst)`（与 `ebr_rc11.md` §0 / §8.2 及 `qsbr_eventcount_online形式化证明.md` §4.2 S3 同构）。
  

### 5.2 反例二：`subscribe()` 省掉两阶段占位，直接先读 `w` 再 `CAS(-1 -> w)`

若把 `subscribe()` 简写为 `w = write_seq_.load(acq); CAS(-1 -> w); fence(seq_cst);`，则读 `write_seq_` 落在 `CAS` 和 $F_s$ **之前**，三明治右半段反向（与 `ebr_rc11.md` §8.2「闸放在纪元读之后」完全同构）：
  

1. 消费者 $B$ 读到 `w = 0` 后被抢占（尚未写入 `cursors_[i]`）；
    
2. 生产者发布 `0 .. C - 1`，在 `w = C` 时扫描见全部槽位为 `-1`，将 `cached_min_read_seq_` 推至 `C` 并开始覆写 `slots_[0]`（逻辑序号 `C`）；
    
3. $B$ 醒来执行 `CAS(-1 -> 0)` 并进入 `consume_all()` 读取 `slots_[0]`，正面撞上正在覆写的生产者。
    

### 5.3 反例三：`subscribe()` 的 CAS 降为纯 `release`（缺 `acquire`，P0982R1 断链）

若将 `cursors_[i].seq.compare_exchange_strong(expected, w1, ...)` 错写为仅 `memory_order_release`（缺失 `acquire`），在 C++20 下与 `xenium_qsbr_smr.md` §5.2 和 `chase_lev_rc11.md` §4.2 同构的断链冲突图立即成立：
  
Plaintext

```
Consumer A（前任持有槽位 0）     Consumer B（复用槽位 0）            Producer
-------------------------------   ----------------------------------  ------------------------------
Rna  slots_[0]
Wrel cursors_[0] = -1             // unsubscribe()
                                  CAS_rel cursors_[0]: -1 -> w1       // 缺 acquire，无 sw(A -> B)!
                                  fence(seq_cst); w2 = write_seq_     // w2 != w1（或后续 consume_all）
                                  Wrel cursors_[0] = w2               // 普通写：P0982R1 切断 A 释放序列!
                                                                      Racq cursors_[0] == w2 [读自 B]
                                                                      // Producer 仅 hb-after B，与 A 零 hb 边!
                                                                      Wna  slots_[0] (逻辑序号 C)
                                  ================> RC11 Non-atomic race (UB)! <================
```

### 5.4 反例四：`W_upd(w2)` 或 `W_adv(r)` 降为 `relaxed`

- **`W_upd(w2)` 降为 `relaxed`**：即使 `CAS` 保留了 `acq_rel`，`W_upd(w2)` 作为普通 `relaxed` 写仍会覆盖 `CAS` 的 `release` 状态并切断前任 $A$ 的传递链——与 `ebr_rc11.md` §7.3 及 `xenium_qsbr_smr.md` §5.2 中「TCB 复用后 `local_epoch.store(relaxed)` 覆盖前任 `release`」为**同一类 Bug**；
    
- **`W_adv(r)` 降为 `relaxed`**：`consume_all()` 的非原子读 `R_slot(s)` 失去向上屏障保护，可合法下沉越过游标推进，与生产者绕圈覆写构成非原子竞争。
    

### 5.5 反例五：`is_closed_and_drained()` 颠倒读取顺序

若写成 `local_read_ >= write_seq_.load(acquire) && closed_.load(acquire)`：
  

1. 消费者先读 `write_seq_ == 0`（等于 `local_read_ == 0`，左半为真）；
    
2. 生产者发布最后一条消息（`write_seq_ = 1`）并调用 `close()`（`closed_ = true`）；
    
3. 消费者随后读 `closed_ == true`（右半为真），返回 `true` 提前退出循环，**静默丢失末条消息**。因此 `closed_.load(acquire)` 必须严格位于 `write_seq_.load` 之前。
    

## 6. 与同家族无锁协议的同步范式对照

把 `BroadcastSPMC` 放回 EBR、xenium QSBR、liburcu QSBR 与 Chase-Lev WSQ 的统一坐标系中，可以一眼看清所有 `seq_cst` 闸的出现条件：
  

|**协议**|**核心共享状态**|**同步范式**|**seq_cst 闸位置与数量**|**槽位/节点是否需原子或延迟回收**|
|---|---|---|---|---|
|**xenium 三纪元 QSBR** (`xenium_qsbr.hpp`)|单核心：`global_epoch`|单变量 `acq_rel` CAS 链串行化（含注册 no-op CAS）|**0 道**|三纪元延迟回收（$i + 3$）|
|**EBR / NEBR** (`ebr.hpp`)|双对象：`is_in_cr` + `global_epoch`|跨对象 Store-Load 互斥（进入闸 + 扫描闸）|**2 道**（region 入口 + 扫描前）|三纪元延迟回收（$e + 3$）|
|**liburcu QSBR** (`liburcu-qsbr.hpp`)|多组双对象：(`ctr`, `writers_waiting_`) / (`ctr`, `head`/`gp_ctr_`)|Eventcount（纯 MP）+ Dekker 过滤 + 无锁 `online` 三明治|**3 道**（`fence1` / `fence2` / `fence_online`）|阻塞等 1 个宽限期后立删|
|**Chase-Lev WSQ** (`chase_taskflow.hpp`)|双对象：`_bottom` + `_top`|跨阶段 `F_pop <_S C_r <_S F_steal` + 单元素 CAS 仲裁|**2 道**（`pop` 与 `steal` 热路径）|须 `std::atomic<T>`（先读后仲裁）|
|**`BroadcastSPMC`** (`broadcast_spmc.hpp`)|双对象：`write_seq_` + `cursors_[i]`|独立游标 MP + **冷路径** Dekker 三明治 + 槽位复用接力|**2 道**（`refresh_min_read_seq` 与 `subscribe` 冷路径）|**普通非原子 `T`**（反压禁止绕圈覆写）|

  
本质规律高度一致：**凡只需围绕单一原子对象传递数据时，纯 `release`/`acquire`（或单变量 `acq_rel` RMW 链）即完全闭合；一旦存在跨两个不同原子对象的双向漏看（Store-Load 互斥），就必须成对布置 `fence(seq_cst)` 借 `(4.4)` 在全序 $S$ 中二分**。`BroadcastSPMC` 的工程巧思在于把这组昂贵的双闸完全压进了**追尾重扫**与**动态订阅**两条冷路径里。
  

## 7. 验证现状、未覆盖边界与 GenMC `--rc11` 模型设计

### 7.1 当前验证状态（如实标注）

|**论断 / 条款**|**当前状态**|**说明**|
|---|---|---|
|正向发布、跨任期槽位复用接力（引理 1、引理 2）|**仅 RC11 形式化证明**|尚未编写并运行 GenMC 模型|
|冷路径 Dekker 防覆写与 `ack_batch` 分段确认（定理 1）|**仅 RC11 形式化证明**|尚未编写并运行 GenMC 模型|
|关闭排空协议与反例集（定理 2、§5）|**仅 RC11 形式化证明**|尚未进行 GenMC / TSan / ASan 实测|

### 7.2 GenMC 回归验证方法论与模型矩阵

按 `qsbr_eventcount_online形式化证明.md` §4.1 总结的方法论铁律：**GenMC 的 `--ra` 模型不建模公理 `(4.4)` 所对应的 `seq_cst` 闸全序 $S$**，在 `--ra` 下跑 Dekker 双闸会直接给出假阳性竞争。因此下列模型**一律必须在 `--rc11`（及 `--imm` 交叉验证）下运行**，且每个模型必须配齐负例变异体（mutant）确认检测器确实能抓住对应缺陷：

|**建议模型**|**最小配置**|**默认形态预期（--rc11）**|**必测变异体（预期必报错）**|**对应条款**|
|---|---|---|---|---|
|`spmc_reuse_model.cpp`|`cap = 2, MaxConsumers = 1`，3 线程（Producer + Consumer A 读 `0` 注销 + Consumer B 复用槽 `0` 写 `w2 != w1`）|**CLEAN**|`-DCAS_REL_ONLY`（`CAS` 降为 `release`）$\to$ `Non-atomic race`；`-DWUPD_RELAXED`（`W_upd` 降为 `relaxed`）$\to$ `Non-atomic race`|引理 2、§5.3、§5.4|
|`spmc_dekker_model.cpp`|`cap = 2, MaxConsumers = 1`，2 线程（Producer 连续发布 `0, 1, 2, 3` 覆写非原子槽 + Consumer B 中途 `subscribe()` 并校验读值等于逻辑序号）|**CLEAN**|`-DNO_FP` / `-DNO_FS` $\to$ `Non-atomic race` 或 `Assertion violation`；`-DNO_W2_REREAD`（先读 `w` 再 `CAS`）$\to$ `Non-atomic race`|定理 1、§5.1、§5.2|
|`spmc_batch_model.cpp`|`cap = 2, MaxConsumers = 1`，2 线程（Producer 发布 `0, 1, 2`，Consumer 以 `ack_batch = 1` 分段确认并逐条校验非原子槽）|**CLEAN**|`-DADV_RELAXED`（`W_adv` 降为 `relaxed`）$\to$ `Non-atomic race`|定理 1（2a/2b）、§5.4|
|`spmc_close_model.cpp`|`cap = 2, MaxConsumers = 1`，2 线程（Producer 发布 `0` 后 `close()`，Consumer 执行形态 A/B 退出循环并断言消费计数 `== 1`）|**CLEAN**|`-DREVERSE_CLOSE_CHECK`（先读 `write_seq_` 再读 `closed_`）$\to$ `Assertion violation`；`-DCLOSE_RELAXED` $\to$ `Assertion violation`|定理 2、§5.5|

## 8. 结论

- `BroadcastSPMC` 靠「第一层 `release`/`acquire` 生命周期同步 + 第二层冷路径 Dekker 双闸」构成完备闭环：正向由 `write_seq_` 发布，反向由 `cursors_[i]` 归还，动态订阅边界由 $F_p$ 与 $F_s$ 在全序 $S$ 中二分锁死，且非原子 `std::vector<T>` 槽位在整批与 `ack_batch > 0` 分段确认下均严格 DRF。
    
- `subscribe()` 的两阶段写法（`w1` 占位 $\to$ $F_s$ $\to$ 重读 `w2` $\to$ 修正占位）是 Dekker 三明治的几何必然，不可合并为单次读后 CAS；长抢占导致的陈旧 `w1` 只带来瞬时保守反压，不损安全。
    
- 在 C++20（P0982R1）下，槽位复用接力要求 `subscribe()` 的抢槽 CAS 必须携带 `acquire`（理论上最小序为 `acquire`，当前保留 `acq_rel` 属零 x86 代价防御写法），且其后 `cursors_[i]` 上的全部普通写点（`W_upd`、`W_adv`、`W_unsub`）必须无一例外保持 `release`。
    
- `is_closed_and_drained()` 依赖 `closed_.load(acquire)` $\xrightarrow{sb}$ `write_seq_.load` 的固定顺序与 CoWR 保证零丢消息退出，二者顺序不可颠倒。后续将该证明纳入机器回归时，应按 §7.2 在 GenMC `--rc11` 下补齐四组模型及负例变异体。
## 9. 验证注记（2026-12，入库时补充）

本节只记录入库后的实测结果与勘误，不改写上文。

- 已按 §7.2 实现四组 `tests/broadcast_spmc/genmc/` 模型（`--rc11 --unroll=8`，容量 2、MaxConsumers = 1），clean 完整执行数：reuse 14980、dekker 2668、batch 1031、close 35；模型同时模拟非平凡析构路径（见 §10）。变异开关 `MUT_NO_FP`、`MUT_NO_FS`、`MUT_NO_W2_REREAD`、`MUT_WADV_RELAXED`、`MUT_REVERSE_CLOSE_CHECK`、`MUT_CLOSE_RELAXED` 均使 GenMC 报错。
- **§5.3 / §5.4 的归因需修正**：`subscribe()` 中 CAS 之后紧跟的 `atomic_thread_fence(seq_cst)` 同时是 acquire fence 与 release fence。按 C++ 的 atomic-fence 同步（release 写 → 任意内存序读读到该值 → 读 sequenced-before acquire fence）和 fence-atomic 同步（release fence → sequenced-before 任意内存序写 → acquire 读读到该值），CAS 的 `acquire` 与 `w2` 的 `release` 在这两条路径上都是冗余的。GenMC 中把 CAS 降为 release-only（`MUT_CAS_REL_ONLY`）或把 `w2` 写成 relaxed（`MUT_WUPD_RELAXED`）仍为 clean；只有去掉 fence（`MUT_NO_FS`）才会出错。因此 §7.2 中这两个变异体的预期应改为 CLEAN（fence 兜底），而不是 Non-atomic race。
- §7.1 的“尚未实测”已过时：运行时测试（TSan / ASan+UBSan）与 GenMC 均已完成，结果见仓库 README 与 `tests/README.md`。
- 代码与原文的若干差异：`subscribe()` 的 CAS 在代码中是 `acquire`（不是 `acq_rel`）；`try_publish_with()` 与 `Subscriber::valid()` 未实现（对应 `try_publish()` 与 `explicit operator bool()`）；容量可小于 16（`std::bit_ceil`，0→1、5→8）；`T` 只要求 nothrow 析构（不再要求 trivially destructible，见 §10）。

## 10. 生命周期管理更新（2026-12-30）

从这一版起支持非平凡析构的 `T`（`static_assert(std::is_nothrow_destructible_v<T>)`；析构不抛异常是基本前提），不再把 `T` 限制为 trivially destructible：

- 新增成员 `to_destroy`（尚未析构的最小逻辑序号），保持不变式 `cached_min_read_seq_ <= to_destroy <= write_seq_`。
- `refresh_min_read_seq(w)` 在算出最小活跃游标 `min_seq` 后，把 `[to_destroy, min_seq)` 的槽位逐个 `~T()` 并推进 `to_destroy`（包在 `if constexpr (!std::is_trivially_destructible_v<T>)` 内，平凡析构类型完全跳过）。
- `~BroadcastSPMC()` 销毁 `[to_destroy, write_seq_)` 中尚未回收的元素。析构要求无并发：所有 `Subscriber` 必须比队列先析构（原契约不变，否则 `Subscriber::reset()` 会访问已析构的队列）。
- 安全性仍由原有 release/acquire 链保证：被析构的序号都小于所有活跃订阅者游标（游标只增；动态订阅者的起点 `w2` 不小于旧 `cached_min`，Dekker fence 保证它从 `w2` 开始而不会读到更早的槽位）；订阅者对这些槽位的最后一次读 happens-before 其 release 游标写，生产者在 `refresh_min_read_seq()` 里 acquire 读到该游标后才把它们列入回收。`ack_batch` 分段确认同理：游标按段推进，回收只发生在游标之前。
- 验证：`ckit_test_broadcast_spmc` 新增 `Tracked` 析构计数用例（refresh 回收、队列析构排空、慢订阅者钉住、注销未读元素、`ack_batch`、`close`、晚订阅、`shared_ptr` 释放）与并发析构计数用例；GenMC 模型同步模拟析构——`refresh` 把回收的槽位标成 `kDestroyed`，`consume_all` 读到已析构槽位即断言失败、覆盖前要求旧槽位已析构。GCC 11.4 / Clang 14 / ASan+UBSan / TSan 下 20/20 通过。