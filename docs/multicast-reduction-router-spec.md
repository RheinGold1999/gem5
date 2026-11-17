# gem5 Garnet3 Multicast + In-network Reduction Router 实现设计规格

**目标：** 在 gem5 Garnet3 中实现 Router 内部 Multicast Packet Replication 和 Tree-based In-network Reduction。

**实现对象：** Garnet3 Router、InputUnit、SwitchAllocator、CrossbarSwitch、OutputUnit，以及必要的 NetworkInterface 和配置接口。

**开发原则：**
- 以当前项目实际使用的 Garnet3 源码为准，不假设不同版本的内部实现完全相同。
- 保持原有 Unicast 路径和行为。
- Multicast 和 Reduction 独立开发、独立测试。
- 两者最终通过统一 Output Port 资源管理和仲裁机制接入 Router。
- 优先保证功能正确性、资源生命周期正确性和死锁安全性，再考虑性能优化。

---

# 第一部分：总体架构

## 1. 项目目标

在现有 Garnet3 Router 中增加两种内部网络操作：

### 1.1 Multicast

支持一个输入 Packet 在 Router 内部复制到多个 Output Port。

例如：

```text
                   Input
                     |
                InputUnit
                     |
              Shared Fork Buffer
                     |
              Branch Scheduler
                     |
          +----------+----------+
          |          |          |
       Branch A   Branch B   Branch C
          |          |          |
        Out 0      Out 1      Out 2
```

基本特征：

- 一个 Input Packet 可以产生多个输出 Branch。
- 多个 Branch 可以共享原始 flit 数据存储。
- 每个 Branch 独立维护发送进度。
- 每个 Branch 独立申请和持有下游 Output VC。
- 每个 Branch 独立处理下游 Credit。
- 不同 Branch 可以异步发送。
- 某个 Branch 被阻塞时，不应直接阻止其他 Branch 使用已经准备好的数据。
- 只有所有引用某个 flit 的 Branch 都成功消费该 flit 后，才能回收对应 Buffer entry。

### 1.2 In-network Reduction

支持多个 Input Packet 在 Router 内部进行数据归约。

采用 Tree-based Reduction / Convergecast：

```text
         Child A       Child B
             \           /
              \         /
               Router X
                   |
              Reduction
                Unit
                   |
               Parent
                   |
               Router Y
                   |
              Reduction
                Unit
                   |
                 Root
                   |
              Local Output
```

基本特征：

- 多个 Child Router 向 Parent Router 发送 Partial Result。
- Router 收集属于同一个 Reduction Operation 的数据。
- 相同 payload index 的数据进行归约。
- 每个 Router 完成局部归约后，向唯一 Parent 输出 Partial Result。
- Root 完成最终归约后，将结果发送给本地 Endpoint。
- 不需要在整个归约过程中一直持有输入 Input VC。
- Operator 必须支持扩展，不能只实现 SUM。

---

## 2. 总体模块划分

建议增加以下逻辑模块。

```text
Garnet3 Router
|
+-- InputUnit
|   |
|   +-- Existing Unicast Ingress
|   |
|   +-- Multicast Admission Control
|   |
|   +-- Reduction Ingress
|
+-- MulticastUnit
|   |
|   +-- MulticastFlowContextTable
|   +-- MulticastPacketContextTable
|   +-- SharedForkBuffer
|   +-- MulticastBranchScheduler
|   +-- MulticastBranchState
|
+-- ReductionUnit
|   |
|   +-- ReductionTreeConfig
|   +-- ReductionContextTable
|   +-- ReductionOperandBuffer
|   +-- ReductionOperatorRegistry
|   +-- ReductionScheduler
|
+-- Existing SwitchAllocator
|
+-- Existing CrossbarSwitch
|
+-- Unified Output Port Arbitration
|   |
|   +-- Normal Crossbar Request
|   +-- Multicast Branch Request
|   +-- Reduction Output Request
|
+-- OutputUnit
    |
    +-- Output VC State
    +-- Downstream Credit
    +-- Flit Transmission
    +-- Free VC Handling
```

注意：

这是逻辑模块划分，不要求把现有 Garnet 文件全部重构成这些独立文件。Agent 应首先分析现有代码，选择最小侵入式实现。

## 3. 设计范围和基础假设

第一版采用以下设计假设：

| 项目 | 设计 |
|---|---|
| 网络拓扑 | 2D Mesh |
| 路由 | DOR / XY |
| Flow Control | Wormhole |
| Credit | Flit-level Credit |
| Virtual Channel | 每个 Port 多 VC |
| Multicast | Router 内部 Fork |
| Multicast Buffer | Shared Fork Buffer |
| Multicast Branch | 独立发送状态 |
| Reduction | Tree-based Convergecast |
| Reduction Operator | Generic Operator |
| Output Arbitration | 统一仲裁 |
| 普通 Unicast | 保留原有实现 |

以上是设计目标，不代表已经证明该组合在所有配置下无死锁。Agent 必须基于实际实现完成资源依赖分析。

---

# 第二部分：开发前源码审查

## 4. Phase 0：必须首先完成源码审查

在正式修改代码前，Agent 必须检查当前项目的 Garnet3 源码。

至少检查：

- 当前 gem5 commit / branch。
- 当前使用的 Garnet3 或 HeteroGarnet 实现。
- Router::wakeup()
- InputUnit::wakeup()
- SwitchAllocator::wakeup()
- CrossbarSwitch::wakeup()
- OutputUnit::wakeup()
- flit.hh / flit.cc
- NetworkInterface.cc
- NetworkLink / CreditLink。
- VC allocation 和 switch allocation 的实际状态机。
- Input VC 的 pop 和 upstream credit return。
- Tail flit 的 Input VC 释放过程。
- Output VC 的 reservation 和 free credit 处理。
- NetworkInterface 的 Packet 注入与接收流程。

### 4.1 必须回答的问题

1. 当前 Router 每个周期的实际执行顺序是什么？
2. InputUnit 如何判断一个 flit 能否被消费？
3. pop flit 和返回 upstream credit 的具体位置在哪里？
4. Input VC 在 Head、Body、Tail 阶段如何维护状态？
5. OutputUnit 如何申请和维护 Output VC？
6. Output VC 的 free credit 如何返回？
7. SwitchAllocator 的 VC Allocation 和 Switch Allocation 是否分离？
8. Crossbar Output 与 OutputUnit 之间如何连接？
9. 一个 Output Port 是否可能同时存在多个候选 flit？
10. NetworkInterface 的 Ruby Message / flit payload 如何传递实际数据？

### 4.2 源码审查交付物

正式开发前先提交：

- 当前 Garnet3 数据通路图。
- 当前 VC 和 Credit 生命周期图。
- Router::wakeup() 时序图。
- Multicast 最小侵入式修改清单。
- Reduction 最小侵入式修改清单。
- Unified Output Arbitration 集成位置。
- 需要新增或修改的文件清单。

未经源码审查，不要直接假设某个新 MUX 或 InternalOutputRequest 能够无修改接入原有 SwitchAllocator。

---

# 第三部分：Multicast 设计

## 5. Multicast 数据通路

采用：

**Shared Fork Buffer + Independent Branches + Output-side Injection**

数据通路：

```text
Input VC
   |
   v
InputUnit
   |
   v
Multicast Admission Control
   |
   v
Shared Fork Buffer
   |
   +-------------------+
   |                   |
   v                   v
Branch Scheduler   Branch Scheduler
   |                   |
Branch A Staging    Branch B Staging
   |                   |
   +---------+---------+
             |
             v
      Unified Output
         Arbiter
             |
             v
         OutputUnit
             |
             v
       Downstream Router
```

第一版不要求把 Shared Fork Buffer 作为 Crossbar 的额外输入。

优先采用 Output-side Injection，因为每个 Branch 已经确定了目标 Output Port。

Normal Crossbar Output 和 Multicast Branch Staging Register 最终进入同一个 Output Port 仲裁机制。

如果当前 Garnet 实现无法在 Crossbar 后面直接集成，Agent 应根据实际 SwitchAllocator / OutputUnit 状态机选择最小侵入式方案。

---

## 6. Multicast Flow / Packet / Branch 层次

必须区分三个不同层次：

### 6.1 Multicast Flow

表示一个持续发送 Multicast Packet 的逻辑流。

每个 Flow 有独立的 Flow Context。

建议结构：

```cpp
struct MulticastFlowContext {
    uint32_t flow_id;

    uint32_t buffer_quota;
    uint32_t buffer_used;

    uint32_t max_outstanding_flits;

    std::vector<uint64_t> active_packets;
};
```

Flow Context 负责：

- Flow 身份。
- 资源配额。
- Buffer 使用统计。
- 并发 Packet 管理。
- Admission Policy。

### 6.2 Multicast Packet

每个具体 Packet 有独立 Packet Context。

```cpp
struct MulticastPacketContext {
    uint64_t packet_id;
    uint32_t flow_id;

    uint32_t packet_length;

    uint32_t reserved_entries;
    uint32_t occupied_entries;
    uint32_t outstanding_flits;

    uint32_t branch_count;

    bool reservation_valid;
    bool packet_complete;
};
```

Packet Context 负责：

- Packet 生命周期。
- Buffer Reservation。
- Branch 数量。
- Packet 级统计。
- Buffer 回收完成状态。

### 6.3 Multicast Branch

一个 Packet 可以对应多个 Branch。

每个 Branch 必须独立维护：

```cpp
struct MulticastBranchState {
    uint64_t packet_id;

    int output_port;
    int output_vc;

    uint32_t read_pointer;

    bool output_vc_allocated;
    bool head_sent;
    bool tail_sent;

    bool active;
    bool blocked;

    uint64_t branch_id;
};
```

Branch State 负责：

- 目标 Output Port。
- Output VC。
- 独立 read pointer。
- 发送状态。
- Credit 状态。
- Tail completion。

**禁止使用一个统一 read pointer 代表所有 Branch。**

不同 Branch 可以异步发送。

---

## 7. Shared Fork Buffer 设计

### 7.1 物理存储和逻辑资源管理分离

采用：

**一个或多个物理 Shared Buffer Pool + 独立 Flow/Packet Context。**

不建议为每个 Flow 永久分配一块固定物理 SRAM。

推荐架构：

```text
MulticastFlowContextTable
          |
          v
MulticastPacketContextTable
          |
          v
Shared Fork Buffer Manager
          |
          v
Shared Physical Buffer Pool
          |
          +------ Branch A
          +------ Branch B
          +------ Branch C
```

不同 Flow 可以共享底层物理存储，但必须独立管理：

- Flow quota。
- Packet reservation。
- Buffer entry ownership。
- Branch reference。
- Pending Admission。

### 7.2 Buffer Entry

建议结构：

```cpp
struct MulticastBufferEntry {
    bool valid;

    uint64_t packet_id;
    uint32_t flit_index;

    uint32_t ref_count;

    flit* data;
};
```

实际实现可使用 Buffer 内部 SRAM/数组，而不是每个 Entry 单独分配 flit 指针。

### 7.3 Refcount 规则

一个 flit 被复制到 N 个 Branch 时：

```text
ref_count = N
```

某个 Branch 成功发送对应 flit 后：

```text
ref_count--
```

只有：

```text
ref_count == 0
```

时才释放该 Buffer Entry。

必须注意：

- SRAM Read 不代表 flit 已经消费。
- Arbiter Grant 不代表 flit 已经消费。
- OutputUnit 接收请求不一定代表成功发送。
- 只有成功完成实际发送，才能更新 read pointer 和 refcount。

如果某个 Branch 被取消或发生异常，必须有明确的引用撤销和错误恢复规则。第一版建议不支持运行时取消 Branch，除非有完整实现。

### 7.4 Shared Buffer 读取端口

不同 Branch 的 read pointer 可能不同。

例如：

```text
Branch A read_pointer = 8
Branch B read_pointer = 5
Branch C read_pointer = 8
```

A 和 C 可以在需要相同数据时共享一次 SRAM Read，并分别送入各自的 staging register。

B 需要不同 flit，不能直接复用同一次读取结果。

实现时考虑：

- Single-port SRAM + Read Arbitration。
- Multi-bank Buffer。
- Multi-read-port Buffer。
- Time-multiplexed Read。
- Per-Branch Staging Register。

第一版可采用 Single-port 或有限读端口模型，但必须明确每周期实际可提供多少次读取。

不能假设一个共享 flit register 可以同时满足所有不同 read pointer 的 Branch。

---

## 8. Multicast Full-Packet Admission Control

这是第一版的重要设计要求。

### 8.1 基本原则

第一版采用：

**Full-Packet Reservation。**

当 InputUnit 收到 Multicast Packet 的 Head flit 时，先检查完整 Packet 所需的资源。

只有完整预留成功后，才允许接收该 Packet。

如果剩余容量不足：

- Head flit 保留在原 Input VC。
- InputUnit 不 pop 该 flit。
- 不提前返回该 flit 对应的 upstream credit。
- 不允许 Packet 部分进入 Shared Fork Buffer。
- 等待资源释放后重新尝试。

禁止先接收一部分 Packet，再等待剩余 Buffer 空间。

### 8.2 Admission Conditions

至少同时检查：

1. Shared Fork Buffer 是否有足够可预留容量。
2. Multicast Packet Context 是否有空闲项。
3. 所有 Branch Descriptor 是否有足够空间。
4. Packet 长度是否满足最大 Packet 长度限制。
5. 所有必要的本地资源是否能够完成原子预留。

所有条件满足后才允许 Admission。

### 8.3 Atomic Reservation

假设 Packet 长度为 N flits：

- 预留 N 个 Shared Buffer entry。
- 建立 Packet Context。
- 建立 Branch State。
- 记录 Flow 资源使用量。
- 标记 reservation_valid。

如果任意资源预留失败，必须回滚此前所有资源预留。

预留容量与实际占用容量分开统计。

实际写入 flit 时不能再次扣减已预留的 Buffer 容量。

示意：

```cpp
bool try_admit_multicast_packet(
    uint32_t flow_id,
    uint32_t packet_length,
    uint32_t branch_count);
```

函数应当一次性判断和预留所有必要资源，不能出现半成功状态。

### 8.4 InputUnit Backpressure

Admission 失败时：

- 保持 Head flit 在原 Input VC。
- 不 pop。
- 不返回该 flit 的 upstream credit。
- 不创建部分占用 Shared Buffer 的 Packet Context。
- 继续保持 VC 的正确状态。

Admission 成功后才允许 Packet flit 进入 Multicast Buffer。

### 8.5 最大 Packet 长度

Full-Packet Reservation 要求能够确定 Packet 长度。

可以通过：

- Head flit metadata 携带 payload flit count。
- 系统配置提供最大 Packet 长度。

如果实际 Packet 长度在 Head 到达时未知，不允许假设 Buffer 足够。

**重要限制：如果 Packet 最大长度超过 Shared Buffer 总容量，严格 Full-Packet Reservation 将无法接收该 Packet。**

此时必须采用分段 Reservation 或 Streaming Buffer 的其他设计，并重新完成死锁分析，不能直接退化为无保护的部分接收。

### 8.6 Pending Admission Fairness

建议第一版使用 FIFO Admission Queue。

- Pending Packet 按进入等待队列的顺序排队。
- Buffer 资源释放时重新检查队首 Packet。
- 队首 Packet 无法完整预留时，暂时不接纳后续 Packet。

这会产生 Head-of-Line Blocking，但更容易验证公平性。

未来可以考虑 Aging、Size-aware Scheduling 等策略。

### 8.7 Flow Quota

建议采用：

**Minimum Reservation + Dynamic Borrowing**

- 每个 Flow 可以配置最小资源保证。
- 空闲 Flow 的资源允许其他 Flow 临时借用。
- 借用不能破坏已经建立的资源保证。
- 单个 Flow 不能无限制占用整个 Shared Buffer。
- 所有借用必须有明确的回收和记账机制。

第一版可以先实现简单 quota，暂不实现复杂动态借用。

---

## 9. Multicast Branch 调度

### 9.1 独立推进

每个 Branch 独立推进自己的 read pointer。

某个 Branch 被阻塞时：

- 其他 Branch 可以继续发送。
- 其他 Branch 的 read pointer 不应被阻止。
- 但由于共享 Buffer 的 refcount，慢 Branch 仍可能延迟数据回收。

### 9.2 Branch Output VC

每个 Branch 必须独立维护：

- Output Port。
- Output VC。
- VC reservation 状态。
- Downstream credit。
- Head / Body / Tail 发送状态。

Branch 不得绕过现有 VC Allocation 机制自行获得 Output VC。

建议：

- Branch 准备发送 Head 时才申请 Output VC。
- 不要在 Packet 刚进入 Shared Buffer 时就为所有 Branch 提前占用 Output VC。
- Branch 的 VC reservation 生命周期与 Shared Buffer 生命周期分离。
- Tail 发送后按照 Garnet 原有 downstream free-VC 机制处理 VC 释放。

### 9.3 Output VC 分配失败

如果某个 Branch 尚未获得 Output VC：

- 保持该 Branch Pending。
- 不影响其他已经拥有 VC 的 Branch。
- 不得错误消费 Shared Buffer flit。
- 不能因为 Branch 已经存在 Descriptor，就认为它有权发送。

---

# 第四部分：Unified Output Port Arbitration

## 10. 统一 Output Port 仲裁架构

这是 Multicast 和 Reduction 最终集成的公共模块。

每个 Output Port 必须有统一的资源竞争机制。

数据通路：

```text
Normal Input VCs
       |
SwitchAllocator
       |
Crossbar
       |
Crossbar Output
       |
       +----------------------+
                              |
Multicast Shared Buffer       |
       |                      |
Branch Scheduler              |
       |                      |
Branch Staging Register       |
       |                      |
       +----------------------+
                              |
Reduction Unit                |
       |                      |
Reduction Output Register     |
       |                      |
       +----------------------+
                              |
                              v
                   Unified Output Arbiter
                              |
                              v
                         OutputUnit
                              |
                              v
                       Physical Link
```

图中的具体插入位置必须以当前 Garnet 版本的实际代码为准。

### 10.1 仲裁候选

一个 Output Port 可能同时收到：

```text
Normal Crossbar Request
Multicast Branch A Request
Multicast Branch B Request
Reduction Context A Request
Reduction Context B Request
```

所有候选都进入同一个 Output Port 仲裁机制。

不要采用：

```text
Normal vs Multicast
```

先进行类别仲裁，然后让多个 Multicast Branch 使用独立机制竞争的设计。

否则容易出现类别内部的不公平。

### 10.2 Eligibility

只有同时满足适用条件的请求才可以参与仲裁：

- 存在有效待发送 flit。
- 对应 Packet/Branch/Context 拥有目标 Output VC。
- Output VC reservation 状态有效。
- Downstream 对应 VC 有可用 credit。
- OutputUnit 能够接受该 flit。
- 对应数据源没有处于禁止发送的状态。

新 Packet/Branch 的 VC 分配仍然由原有 Garnet VC Allocation 机制负责。

Unified Arbiter 不得独立分配或修改 VC ownership。

### 10.3 Round-Robin

第一版采用每个 Output Port 独立的 Round-Robin。

要求：

- 每个 Output Port 独立维护仲裁状态。
- 只对有效请求进行仲裁。
- 同一 Output Port 每周期最多选择一个来源。
- 多个来源同时有效时按 Round-Robin 轮询。
- 只有成功发送后才更新仲裁状态。

Packet 已经拥有 Output VC，不代表它每个周期都独占物理 Link。

VC ownership 与物理链路使用权是两个不同概念。

### 10.4 Grant / Send / Commit

必须明确区分：

**Grant != Send != Commit**

时序：

1. Source 产生 Request。
2. Arbiter 选择 Winner。
3. Winner 的 flit 交给 OutputUnit。
4. OutputUnit 检查实际 Credit 和发送条件。
5. OutputUnit 成功发送 flit。
6. 通知对应 Source 执行 Commit。

对于 Multicast Commit：

- 推进对应 Branch read pointer。
- 更新 Buffer refcount。
- 必要时释放 Buffer entry。
- 更新 Branch Head/Body/Tail 状态。
- Tail 完成时更新 Branch Packet 状态。

对于 Reduction Commit：

- 推进对应 Output payload index。
- 更新 Reduction Context 的输出状态。
- 更新结果 Buffer 的资源使用情况。

如果实际发送失败或停顿：

- 不推进 read pointer。
- 不更新 refcount。
- 不释放数据。
- 不错误更新 Tail 状态。
- 不错误更新 Round-Robin 状态。

### 10.5 OutputUnit 职责

OutputUnit 仍然负责：

- Output VC 状态。
- Credit 计数。
- Flit 发送。
- Tail 相关状态。
- Downstream Free VC 处理。

不能让 Multicast 或 Reduction 自己维护一套与 OutputUnit 不一致的 Credit 状态。

### 10.6 公共接口

可考虑定义以下逻辑接口：

```cpp
enum class InternalTrafficType {
    NORMAL,
    MULTICAST,
    REDUCTION
};

struct InternalOutputRequest {
    InternalTrafficType type;

    int output_port;
    int output_vc;

    uint64_t context_id;
    uint64_t request_id;

    flit* flit_ptr;
};
```

这是逻辑接口示意，不要求原样使用。

必须结合当前 Garnet SwitchAllocator 的两级仲裁、VC 状态和 OutputUnit 的实际接口确定最终数据结构。

---

# 第五部分：Reduction 设计

## 11. Reduction 整体架构

Reduction 必须是独立模块。

不要直接复用 Multicast Shared Fork Buffer 作为 Reduction Operand Buffer。

原因：

- Multicast 是一份数据被多个 Branch 消费。
- Reduction 是多份不同数据按照 Operation 进行合并。
- 两者的 Buffer 生命周期和资源管理完全不同。

建议：

```text
Input VC
   |
   v
InputUnit
   |
   v
Reduction Ingress
   |
   v
Reduction Context Table
   |
   v
Reduction Operand Buffer
   |
   v
Reduction Operator
   |
   v
Reduction Result Buffer
   |
   v
Reduction Output Scheduler
   |
   v
Unified Output Arbiter
   |
   v
OutputUnit
```

---

## 12. Reduction Tree Configuration

每个 Reduction Tree 必须定义：

- tree_id。
- 当前 Router 在 Tree 中的身份。
- Parent Output Port。
- Child Input Port 列表。
- Local Contributor 是否存在。
- Root 标记。
- Expected Contributors。
- Contributor ID / Source Slot 映射。

建议：

```cpp
struct ReductionTreeConfig {
    uint32_t tree_id;

    bool is_root;

    int parent_output_port;

    std::vector<int> child_input_ports;

    bool has_local_contributor;

    uint64_t expected_source_mask;
};
```

注意：

- Root 没有 Parent Router Output。
- Root 最终结果发送到本地 Endpoint。
- 每个 Tree 的 Parent/Child 关系必须正确。
- 不允许在没有 Tree 配置的情况下盲目把输入流量视为 Reduction。

### 12.1 Tree Routing

每个非 Root Router 的 Reduction 输出必须沿 Tree 指定的 Parent 方向发送。

Child → Parent 方向必须保证每条 Tree Edge 都朝 Root 前进。

可为每个 Router 定义 rank/depth，并验证：

```text
rank(parent) < rank(child)
```

这可以证明单棵 Tree 的 Parent 方向无环，但不等于整个 NoC 已经完成死锁证明。

还必须分析：

- VC 资源依赖。
- Input Buffer。
- Output Buffer。
- Switch Allocator。
- Multicast 和 Unicast 共享资源。
- 不同 Reduction Tree 之间的资源关系。

---

## 13. Reduction Packet Protocol

Reduction Packet 至少需要包含：

```cpp
enum class ReductionOpId : uint16_t {
    SUM,
    PROD,
    MIN,
    MAX,
    BIT_AND,
    BIT_OR,
    BIT_XOR
};

enum class ReductionDataType : uint8_t {
    UINT8,
    UINT16,
    UINT32,
    UINT64,

    INT8,
    INT16,
    INT32,
    INT64,

    FLOAT32,
    FLOAT64
};

struct ReductionPacketMeta {
    uint32_t tree_id;

    uint64_t reduction_id;
    uint64_t epoch;

    ReductionOpId op_id;
    ReductionDataType data_type;

    uint32_t element_count;
    uint32_t payload_flit_count;
    uint32_t payload_bytes_per_flit;

    uint32_t flags;
};

struct ReductionFlitMeta {
    uint64_t reduction_id;
    uint64_t epoch;

    uint32_t payload_flit_index;
    uint32_t valid_bytes;
};
```

### 13.1 Reduction Context Key

一个 Operation 的唯一标识：

```text
tree_id + reduction_id + epoch
```

必须避免不同时间执行的相同 reduction_id 被误认为同一个 Operation。

### 13.2 Contributor ID

每个 Contributor 必须有唯一 Source Slot。

可以根据：

- Input Port。
- Tree Configuration。
- Local Contributor ID。

进行映射。

必须防止：

- 一个 Contributor 重复贡献。
- 一个 Input Packet 被错误归入其他 Contributor。
- 不同 Reduction Operation 的数据混合。

### 13.3 Payload Index

每个 payload flit 必须携带 index。

不同 Contributor 的相同 index 对应同一个归约位置。

例如：

```text
Contributor A: [A0, A1, A2, A3]
Contributor B: [B0, B1, B2, B3]
Contributor C: [C0, C1, C2, C3]
```

Router 必须分别执行：

```text
Result[0] = OP(A0, B0, C0)
Result[1] = OP(A1, B1, C1)
Result[2] = OP(A2, B2, C2)
Result[3] = OP(A3, B3, C3)
```

不同 Contributor 可以异步到达。

不能假设多个输入端口的 flit 会在同一周期同时到达。

---

## 14. Reduction Context Table

建议：

```cpp
enum class ReductionState {
    IDLE,
    COLLECTING,
    COMPUTING,
    READY_TO_EMIT,
    EMITTING,
    COMPLETE,
    ERROR
};

struct ReductionContext {
    bool valid;

    uint32_t tree_id;

    uint64_t reduction_id;
    uint64_t epoch;

    ReductionPacketMeta meta;

    ReductionState state;

    int expected_sources;
    uint64_t expected_source_mask;

    std::vector<bool> source_tail_received;

    int next_emit_index;

    int output_port;
    int output_vc;

    bool output_vc_allocated;

    int active_input_streams;

    uint64_t creation_cycle;
};
```

Context Table 必须支持：

- 多个 Reduction Operation 并发。
- 不同 Operation 异步到达。
- Context 生命周期管理。
- 错误和超时统计。
- 防止旧 epoch 数据污染新 Operation。

---

## 15. Reduction Operand Buffer

每个 payload index 对应一个 Operand Slot：

```cpp
struct ReductionSlot {
    bool valid;

    uint64_t reduction_id;
    uint64_t epoch;

    uint32_t payload_flit_index;

    uint64_t received_mask;

    std::vector<ReductionPayload> operands;

    bool compute_started;
    bool result_ready;

    ReductionPayload result;
};
```

一个 Slot 必须收齐所有预期 Contributor 的数据后才能执行归约。

条件：

```cpp
received_mask == expected_source_mask
```

完成后才能进入 COMPUTING / READY_TO_EMIT。

### 15.1 第一版 Buffer Reservation

建议第一版采用整 Operation Operand Buffer Reservation。

在接受某个 Reduction Operation 的输入之前，检查并预留该 Operation 所需的 Operand Buffer 容量。

如果无法预留，不接受该 Operation 的第一个 flit。

这样可以减少多个 Operation 部分占用 Operand Buffer、互相等待的风险。

如果 Operation 长度超过本地 Operand Buffer 容量，则必须采用分段或 Streaming 设计，并重新分析资源依赖，不能直接进行无保护的部分分配。

### 15.2 Input VC 释放

Reduction 与 Multicast 不同。

Reduction Input flit 在成功存入本地 Operand Buffer 后：

- 可以 pop 当前 Input VC flit。
- 可以返回 upstream credit。
- 不需要等待其他 Contributor 到达。
- 不需要等待 Reduction Operator 完成。
- 不需要等待最终结果发出。

Input VC 生命周期与 Reduction Context 生命周期分离。

如果 Buffer 没有空间，则不能 pop flit，必须执行正常 backpressure。

---

## 16. Generic Reduction Operator

Operator 必须支持扩展。

建议：

```cpp
class ReductionOperator {
public:
    virtual ~ReductionOperator() = default;

    virtual ReductionOpId getOpId() const = 0;

    virtual bool supportsType(
        ReductionDataType type
    ) const = 0;

    virtual void combine(
        ReductionPayload& output,
        const ReductionPayload& input,
        ReductionDataType type
    ) const = 0;

    virtual bool isAssociative() const = 0;

    virtual bool isCommutative() const = 0;
};
```

可以采用 Registry 或 switch 实现第一版。

### 16.1 第一版支持范围

Integer：

- SUM
- PROD
- MIN
- MAX
- BIT_AND
- BIT_OR
- BIT_XOR

Floating Point：

- FLOAT32 SUM / PROD / MIN / MAX
- FLOAT64 SUM / PROD / MIN / MAX

### 16.2 数值语义

必须明确：

- Integer overflow 行为。
- Signed / Unsigned 行为。
- Floating-point NaN 处理。
- Infinity 处理。
- Signed zero 处理。
- MIN/MAX 对 NaN 的定义。
- Operator 对 Data Type 的合法组合。

不要依赖 C++ 未定义行为。

### 16.3 归约顺序

第一版按固定 Source Slot 顺序执行归约。

例如：

```text
A → B → C → D
```

不按实际到达顺序动态归约。

这样可以保证相同 Tree 配置下的执行顺序具有可重复性。

但需要注意：

- 浮点加法不具备严格结合律。
- 固定 Source 顺序不能保证与任意串行执行顺序 bit-exact。
- 非交换 Operator 需要定义全局 Contributor 顺序。
- Tree 的层级组合顺序必须符合 Operator 的语义要求。

### 16.4 Reduction Output

只有在结果已经准备好后，才申请 Parent Output VC。

不要在等待其他 Contributor 时提前长期占用 Parent Output VC。

Root 的输出目标是 Local Endpoint，必须使用适合当前 Garnet 实现的本地输出路径，并纳入正确的资源管理。

Output VC Tail 发送后的释放仍遵循 Garnet 的下游 Free VC 协议。

Reduction Context 可以在所有 Operand 已处理、结果已成功注入输出路径且不再引用其数据后释放，不必为了等待下游 VC Free Credit 而一直保留整个 Context。

---

# 第六部分：Multicast 和 Reduction 的共存

## 17. 独立开发原则

两者在前期完全独立开发。

Multicast 自己管理：

- Flow Context。
- Packet Context。
- Shared Fork Buffer。
- Branch State。
- Refcount。
- Multicast Admission。

Reduction 自己管理：

- Tree Configuration。
- Reduction Context。
- Operand Buffer。
- Operator。
- Reduction Result。
- Reduction Output Scheduler。

两者只在以下部分共享基础设施：

- InputUnit 基础接收机制。
- Garnet VC / Credit 管理。
- OutputUnit。
- Unified Output Port Arbitration。
- Router wakeup 调度框架。

不要为了复用而把 Multicast Buffer 和 Reduction Operand Buffer 合并成一个通用数据结构。

### 17.1 推荐开发顺序

```text
原始 Garnet3 Unicast Baseline
             |
             +------------------+
             |                  |
             v                  v
       Multicast 开发       Reduction 开发
             |                  |
             v                  v
       Multicast Test       Reduction Test
             |                  |
             +---------+--------+
                       |
                       v
              Unified Output Arbiter
                       |
                       v
                 集成测试
                       |
                       v
              Mixed Traffic Test
```

可以使用独立 Git Branch：

- Agent A：Multicast。
- Agent B：Reduction。
- Agent C：Unified Output Arbitration 和最终集成。

Agent A 和 Agent B 都必须以相同的原始 Garnet3 baseline 为基础，不应依赖对方尚未完成的实现。

如果由一个 Agent 实现，也必须保持模块独立和独立测试。

---

# 第七部分：Deadlock Avoidance

## 18. Multicast Deadlock Analysis

Full-Packet Reservation 可以避免一类 Shared Buffer 部分分配导致的资源等待，但不能证明整个网络无死锁。

必须分析：

### 18.1 Shared Buffer 资源依赖

- 一个 Packet 是否可能只占用部分 Buffer？
- 一个 Packet 是否必须等待其他 Packet 释放空间才能完成接收？
- Buffer Reservation 是否原子？
- 多个 Packet 是否可能分别占据部分资源？
- Pending Admission 是否公平？

### 18.2 Input VC 资源依赖

Head flit 因 Admission 失败而停留在 Input VC 时：

- 是否会阻塞同一个 VC 中的其他 Packet？
- 是否影响其他 VNet？
- 是否影响必须经过相同 Router 的其他流量？
- 是否可能阻止其他 Packet 释放 Shared Buffer？

### 18.3 Output VC 和 Credit 资源依赖

- Branch 是否在等待 VC 时占有其他关键资源？
- 是否可能持有 VC 但无法获得 Credit？
- Output Port Arbiter 是否公平？
- Branch 是否可以独立推进？
- Tail VC Free 是否可能形成循环等待？

### 18.4 全系统资源依赖

必须分析：

```text
Input VC
   |
   v
Shared Fork Buffer
   |
   v
Branch
   |
   v
Output VC
   |
   v
Downstream Input Buffer
   |
   v
Other Packet / Branch
```

不能仅凭 XY Routing 或单棵 Reduction Tree 的方向无环就宣称整个系统无死锁。

如果无法证明所有流量类别的资源依赖图无环，应考虑：

- Escape VC。
- 独立 Traffic Class / VNet。
- 专用 Buffer。
- VC 隔离。
- 限制不同流量类别之间的资源依赖。
- 更严格的 Admission Control。

具体选择必须由实际依赖分析决定。

## 19. Reduction Deadlock Analysis

重点分析：

- Reduction Context 是否会无限期等待 Contributor？
- Operand Buffer 是否可以部分分配？
- Reduction Output VC 是否过早分配？
- Reduction 输出是否会被其他 Traffic Class 长期阻塞？
- Root Local Output 是否具有可保证的进展条件？
- 多棵 Tree 是否可能产生交叉资源依赖？

不能只根据 Tree 是有向无环结构就宣称系统无死锁。

还必须考虑共享 Buffer、VC、Credit、Allocator 和跨 Tree 资源竞争。

## 20. Starvation 和 Deadlock 区分

必须区分：

- Backpressure：资源不足，等待资源恢复。
- Starvation：请求长期得不到公平仲裁。
- Deadlock：多个资源形成循环等待。

Round-Robin 可以解决一定范围内的仲裁饥饿问题，但不能消除资源循环等待。

所有阻塞和等待都应提供统计信息，便于区分真正的死锁和正常的长时间 Backpressure。

---

# 第八部分：仿真配置和接口

## 21. 建议增加的配置参数

具体参数命名由 Agent 按当前 gem5 SimObject 风格实现。

### 21.1 Multicast

```text
enable_multicast
multicast_buffer_capacity
multicast_max_packet_flits
multicast_max_flows
multicast_max_packets
multicast_max_branches
multicast_admission_policy
multicast_flow_buffer_quota
multicast_max_outstanding_flits
multicast_buffer_read_ports
```

### 21.2 Reduction

```text
enable_reduction
reduction_max_contexts
reduction_operand_buffer_capacity
reduction_max_packet_flits
reduction_max_contributors
reduction_tree_config
reduction_enable_local_contributor
```

### 21.3 Unified Output Arbitration

```text
enable_unified_output_arbitration
output_arbitration_policy
```

第一版只需要 Round-Robin。

参数必须设置合理的默认值，并保证关闭 Multicast 和 Reduction 时原始 Garnet3 行为不变。

---

# 第九部分：Statistics

## 22. Multicast Statistics

至少统计：

- multicast_packets_received
- multicast_packets_admitted
- multicast_packets_completed
- multicast_admission_stall_cycles
- multicast_admission_failures
- multicast_buffer_occupancy
- multicast_buffer_reserved
- multicast_buffer_high_watermark
- multicast_buffer_stall_cycles
- multicast_active_flows
- multicast_active_packets
- multicast_active_branches
- multicast_branch_stall_cycles
- multicast_branch_flits_sent
- multicast_branch_output_vc_wait_cycles
- multicast_branch_credit_stall_cycles
- multicast_buffer_refcount_updates

## 23. Reduction Statistics

至少统计：

- reduction_operations_received
- reduction_operations_completed
- reduction_context_occupancy
- reduction_context_stall_cycles
- reduction_operand_buffer_occupancy
- reduction_operand_buffer_reserved
- reduction_contributor_wait_cycles
- reduction_compute_count
- reduction_output_flits
- reduction_output_vc_wait_cycles
- reduction_output_credit_stall_cycles
- reduction_operation_errors
- reduction_duplicate_contributor_errors

## 24. Unified Output Arbitration Statistics

至少统计：

- output_arbiter_requests
- output_arbiter_grants
- output_arbiter_successful_sends
- output_arbiter_normal_grants
- output_arbiter_multicast_grants
- output_arbiter_reduction_grants
- output_arbiter_wait_cycles
- output_arbiter_stall_cycles

最好能按 Output Port 分别统计。

---

# 第十部分：Assertions 和错误处理

## 25. Multicast Assertions

必须检查：

- ref_count 不得小于零。
- ref_count 不得超过初始 Branch 引用数。
- Branch read pointer 不得超过 Packet 长度。
- 已释放的 Buffer entry 不得再被访问。
- 没有有效 reservation 时不得写入 Buffer。
- Admission 失败时不得 pop Head。
- 一个 Branch 不得重复发送同一个 flit。
- Tail 发送后不得继续发送该 Branch 的 Body。
- Output VC ownership 必须与 Branch 一致。
- Shared Buffer entry 只有 refcount 为零时才能释放。

## 26. Reduction Assertions

必须检查：

- Context key 不得重复。
- 一个 Contributor 不得对相同 index 重复贡献。
- payload index 不得超出范围。
- received_mask 不得包含未配置的 Contributor。
- 未收齐数据不得执行 Operator。
- Result 不得在 READY_TO_EMIT 之前输出。
- Output index 必须按要求递增。
- Epoch 不匹配的数据必须拒绝或进入明确错误处理流程。
- 所有 Buffer Reservation 必须正确释放。

## 27. Output Arbitration Assertions

必须检查：

- 一个 Output Port 每周期最多一个成功发送来源。
- 只有 Eligibility 成立的请求才能参与仲裁。
- Grant 不等于 Send。
- Send 成功之前不得 Commit。
- Credit 不得重复消费。
- Round-Robin 状态不得因失败发送而错误更新。
- Output VC 不得被多个 Packet/Branch 同时占有。

---

# 第十一部分：测试计划

## 28. 第一阶段：Unicast Regression

必须首先建立原始 Garnet3 baseline。

测试：

1. 单跳 Unicast。
2. 多跳 XY Unicast。
3. 多 VC Unicast。
4. 高注入率 Unicast。
5. 不同 Packet 长度。
6. 高负载下 Credit Backpressure。
7. Tail / Free VC 生命周期。

所有原始 Unicast 测试必须通过。

## 29. 第二阶段：Multicast 独立测试

### Test M1：基本 1→2

```text
Input → Router → Output A + Output B
```

验证：

- 正确 Fork。
- 两个 Branch 收到相同数据。
- 两个 Branch 独立发送。
- Refcount 正确释放。

### Test M2：基本 1→N

测试 1→3、1→4。

验证每个 Branch 都收到完整 Packet。

### Test M3：不同 Branch 速度

A 快、B 慢、C 快。

验证：

- A/C 可以独立推进。
- B 不影响 A/C 的发送。
- Refcount 不会提前释放。
- Buffer 空间在所有 Branch 消费后才释放。

### Test M4：Shared Buffer 小于 Packet

```text
Packet length = 32
Buffer capacity = 16
```

如果采用 Full-Packet Reservation：

- 不得部分接收。
- Head 必须保持在 Input VC。
- 不得创建部分 Packet Context。
- 不得发生 Buffer Reservation 泄漏。

如果该配置不支持，应明确报告配置错误或不支持状态。

### Test M5：Buffer Capacity 恰好等于 Packet

```text
Packet length = 16
Buffer capacity = 16
```

验证整包预留和正常完成。

### Test M6：多个 Flow 并发

验证：

- Flow Context 独立。
- Packet Context 独立。
- Flow quota 正确。
- 一个 Flow 不会无限占用 Buffer。

### Test M7：多个 Packet 并发

验证：

- Admission Queue 正确。
- Buffer Reservation 原子。
- 不存在部分资源分配。
- FIFO Pending Admission 可以正常推进。

### Test M8：输出端竞争

Normal Unicast 和多个 Multicast Branch 同时请求同一 Output Port。

验证：

- 每周期最多一个发送。
- Round-Robin 正确。
- 不出现永久饥饿。

### Test M9：Output VC 和 Credit 阻塞

验证：

- 无 VC 时 Branch Pending。
- 无 Credit 时不消费 flit。
- 恢复 Credit 后继续发送。
- Tail / Free VC 生命周期正确。

## 30. 第三阶段：Reduction 独立测试

### Test R1：基本 2→1 SUM

两个 Child 输入，Root 输出。

验证最终结果正确。

### Test R2：基本 N→1

至少测试 4 个 Contributor。

### Test R3：异步到达

不同 Child 的 flit 在不同周期到达。

验证正确匹配 payload index。

### Test R4：多 Operation 并发

多个 reduction_id 同时运行。

验证 Context 隔离。

### Test R5：Epoch

同一个 reduction_id 使用不同 epoch。

验证旧 Operation 不污染新 Operation。

### Test R6：不同 Operator

验证：

- SUM
- PROD
- MIN
- MAX
- BIT_AND
- BIT_OR
- BIT_XOR

### Test R7：不同 Data Type

验证整数和浮点数据类型。

### Test R8：Operand Buffer Backpressure

验证 Buffer 不足时正确阻塞 Input VC，恢复资源后继续。

### Test R9：Tree Convergecast

至少测试 3 层 Reduction Tree。

验证中间 Router 的 Partial Result 正确向 Root 收敛。

### Test R10：Root Local Output

验证 Root 最终结果正确送到 Local Endpoint。

## 31. 第四阶段：Multicast + Reduction 集成

### Test I1：两种流量同时运行

Multicast 和 Reduction 同时存在。

### Test I2：与 Unicast 竞争

三种流量同时请求同一个 Output Port。

验证：

- 统一仲裁。
- Credit 正确。
- VC ownership 正确。
- 没有双重发送。

### Test I3：不同 Output Port 并行

不同流量竞争不同 Output Port。

验证不同 Output Port 的独立性。

### Test I4：Buffer 压力

同时提高 Multicast Buffer 和 Reduction Operand Buffer 压力。

验证两个模块资源独立，不会互相破坏 Context 和 Buffer 状态。

### Test I5：高负载长时间运行

验证：

- 没有数据丢失。
- 没有重复 flit。
- 没有错误释放 VC。
- 没有 Refcount 泄漏。
- 没有 Context 泄漏。
- 没有长期无法解释的停顿。

---

# 第十二部分：分阶段实施计划

## 32. Phase 0：源码审查

不修改代码。

交付：

- Garnet3 数据通路。
- Input / Output VC 生命周期。
- Credit 机制。
- SwitchAllocator 和 Crossbar 时序。
- 最小侵入式集成方案。

## 33. Phase 1：Multicast 独立实现

实现：

- Multicast Packet Metadata。
- Flow Context。
- Packet Context。
- Shared Fork Buffer。
- Full-Packet Admission。
- Branch State。
- Branch Scheduler。
- Refcount。
- Multicast Output Request。

暂时不接入 Reduction。

通过所有 Multicast 独立测试。

## 34. Phase 2：Reduction 独立实现

实现：

- Reduction Packet Metadata。
- Tree Configuration。
- Context Table。
- Operand Buffer。
- Generic Operator。
- Reduction Scheduler。
- Reduction Output Request。

暂时不依赖 Multicast 代码。

通过所有 Reduction 独立测试。

## 35. Phase 3：Unified Output Arbitration

实现：

- Per-Output-Port Arbiter。
- Request Eligibility。
- Round-Robin。
- Grant / Send / Commit。
- OutputUnit 接口。
- Normal / Multicast / Reduction 三类流量接入。

必须保持 Unicast Regression 通过。

## 36. Phase 4：完整集成

实现：

- Router Wakeup 时序协调。
- Multicast / Reduction / Unicast 同时运行。
- Output Port 竞争。
- Buffer 生命周期。
- VC 和 Credit 状态同步。

通过集成测试。

## 37. Phase 5：死锁和压力测试

重点检查：

- Shared Buffer 满。
- 多个 Pending Multicast Packet。
- 多个 Reduction Operation。
- Branch 长时间阻塞。
- Output VC 不可用。
- Credit 长时间不足。
- 多个 Traffic Class 同时竞争。
- 高注入率。

输出资源依赖分析和压力测试结果。

## 38. Phase 6：性能优化

只有正确性通过后才考虑：

- Shared Buffer Banking。
- 多读端口。
- 多 Branch 同周期读取。
- Staging Register 优化。
- Buffer 动态配额。
- Admission Policy 优化。
- Arbiter Pipeline。
- Reduction Operator Pipeline。

---

# 第十三部分：最终交付要求

## 39. 源码交付

Agent 必须提交：

1. 修改后的 Garnet3 源码。
2. 新增的 Multicast 模块。
3. 新增的 Reduction 模块。
4. Unified Output Arbitration 实现。
5. gem5 SimObject 配置参数。
6. Multicast 测试。
7. Reduction 测试。
8. 集成测试。
9. Statistics。
10. Assertions。

## 40. 文档交付

至少提供：

- Multicast 架构图。
- Reduction 架构图。
- Shared Buffer 管理说明。
- Full-Packet Admission 流程。
- Reduction Tree 配置说明。
- Unified Output Arbitration 时序图。
- Input VC / Output VC 生命周期图。
- Credit 流程图。
- Deadlock Analysis。
- 测试结果。

## 41. 验收标准

必须满足：

- 原有 Unicast 功能和 Regression 不受影响。
- Multicast 1→N 正确。
- Branch 独立发送。
- Shared Buffer Refcount 正确。
- Full-Packet Admission 正确。
- Buffer 不足时 InputUnit 正确 Backpressure。
- Reduction Tree 归约结果正确。
- Generic Operator 正确。
- 异步 Contributor 正确匹配。
- Multicast 和 Reduction 可以独立启用或关闭。
- 三类流量可以同时竞争 Output Port。
- Output VC 和 Credit 生命周期正确。
- 没有重复消费 Credit。
- 没有提前释放 Buffer。
- 没有重复发送或丢失 flit。
- 资源依赖和死锁风险有明确分析。

对于尚未完成严格证明的配置，必须明确记录其限制，不能将长时间压力测试通过等同于形式化无死锁证明。

---

# 最终架构决策摘要

| 设计项目 | 第一版采用方案 |
|---|---|
| Multicast 架构 | Router 内部 Fork |
| Multicast Buffer | Shared Fork Buffer Pool |
| Flow 管理 | Per-Flow Context |
| Packet 管理 | Per-Packet Context |
| Branch 管理 | Per-Branch State |
| Buffer 回收 | Refcount |
| Buffer Admission | Full-Packet Reservation |
| Buffer 不足 | InputUnit Pending + Backpressure |
| Admission Queue | FIFO |
| Branch 推进 | 独立 Read Pointer |
| Branch VC | 独立 Output VC Reservation |
| Multicast 输出 | Output-side Injection |
| Reduction 架构 | Tree-based Convergecast |
| Reduction Buffer | 独立 Operand Buffer |
| Reduction Context | tree_id + reduction_id + epoch |
| Reduction Matching | Contributor ID + Payload Index |
| Reduction Operator | Generic Operator Registry |
| Reduction 输出 | Reduction Result Source |
| Output 仲裁 | Per-Output-Port Unified Arbiter |
| 仲裁算法 | Round-Robin |
| Output VC / Credit | 复用 Garnet 原有机制 |
| 开发方式 | Multicast / Reduction 独立开发 |
| 集成方式 | 最后统一 Output Arbitration |
| 死锁处理 | 完整资源依赖分析 |

**最重要的实现原则：**

1. Multicast 和 Reduction 的数据管理必须独立。
2. Multicast 每个 Branch 必须独立推进。
3. Shared Buffer 的 Reservation、实际占用和 Refcount 必须分开管理。
4. Admission 失败时不能部分接收 Packet。
5. Reduction Input flit 成功写入 Operand Buffer 后即可释放 Input VC。
6. 所有输出流量必须经过统一的 Output Port 资源管理。
7. Grant、Send、Commit 必须是不同的状态事件。
8. 任何模块都不能绕过 Garnet 原有 VC 和 Credit 机制。
9. 不允许仅凭 XY Routing 或 Full-Packet Reservation 就宣称系统无死锁。
10. 先保证正确性和可验证性，再进行性能优化。