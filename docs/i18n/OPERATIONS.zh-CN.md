# ngx_cache_purge

[README](README.zh-CN.md) · [指令](DIRECTIVES.zh-CN.md)

<a id="generation-invalidation"></a>

## generation 键失效

当 PURGE 完成后，新到达的请求必须立即停止使用旧内容时，应使用 generation 键。已经在向源站取数的请求可能稍后才结束，但它写入的旧缓存不会成为新请求的 HIT。物理文件另行删除。

命名空间把共享同一套失效规则的键分组。它的 epoch、generation 计数器和规则位于共享内存中。完全重启会把每个键重置到 generation 1，使所有既有缓存文件不可达，因此模块可以把它们持久化到状态目录，并在下次启动时恢复——但只有在持久化状态可证明可信时才这么做。跨多个缓存路径共享命名空间即共享失效，而清理只作用于请求所指向的那条路径。部署前请先阅读[性能调优](#performance-tuning)。

<a id="the-clean-restart-contract"></a>

### 干净重启契约

契约是：只恢复可信的状态，否则冷启动，绝不复活。

- **冷启动。** 找不到可信快照的启动会从操作系统 CSPRNG 得到一个新的 10 位 epoch。命名空间的所有既有缓存文件在被再次请求之前都不可达，因此在缓存变暖之前，源站会看到整个命名空间的 miss。已失效条目绝不会回来：它们的文件要么携带旧 epoch，要么 generation 低于恢复后的 baseline。
- **暖恢复。** master 只有在以下条件全部成立时才恢复 `<hex(name)>.state`：不存在 `<hex(name)>.running` 脏标记；`/var/lib/ngx-cache-purge` 中的 CLEAN 恢复租约精确指向该状态路径、epoch、serial 和 baseline；状态目录的父目录归 master 所有且组和其他用户不可写；快照和 lineage 记录都是归 master 所有的单链接普通文件，组和其他用户无权限；lineage 记录中对完整快照字节的 SHA-1 摘要及其头部字段匹配；快照在触碰任何共享状态之前已通过完整格式校验并载入私有临时模型。任何失败都会带原因记录日志，命名空间冷启动；绝不部分恢复。
- **不可信状态绝不复活。** 降级运行在提供服务前通过污染 lineage 记录来撤销自动恢复；无法在接受第一次变更前发布 RUNNING 租约的运行根本不缓存。模块从不删除快照或 lineage 记录。
- **没有安全 epoch 就不缓存。** 当无法建立安全 epoch——操作系统没有随机数、状态目录无法可靠使用、另一个存活 master 持有锁、lineage 父目录或控制目录不可信，或本应降级却无法撤销可信 lineage 记录的运行（例如父目录非 master 私有的 `same-uid` 或 `watchdog`）——命名空间缓存被禁用，每个请求都直通源站，直到 nginx 重启。没有可预测计数器的回退。
- **持久化绝不会让 nginx 停止。** 上述每一种情况都会记录日志，并在[状态响应](DIRECTIVES.zh-CN.md#cache_purge_queue_status)中显示为 `persistence: degraded` 或 `disabled` 以及 `degraded_reason`；参见[原因表](DIRECTIVES.zh-CN.md#namespace-degraded-and-disabled-modes)。

<a id="shutdown-early-and-final-snapshots"></a>

### 关闭：提前快照与最终快照

| 部署方式 | SIGTERM/SIGQUIT 时的行为 | 被强杀之后 |
|---|---|---|
| 前台 master（`daemon off`，例如以前台方式运行 nginx 的容器）与单进程模式 | master 自有的看门狗线程观察到关闭信号，在 worker 仍在退出时进行有界、尽力的提前快照；master 最终退出时再次提交 | 已完成的提前 CLEAN 保留；否则脏标记留下，下次启动为冷启动 |
| 默认的 `daemon on` | 模块在守护 master 中有意不启动看门狗，因此不会有提前快照；只有 master 最终退出时提交。reload 时仅当上一代运行的看门狗线程仍在运行才会附着 | 下次启动为冷启动 |

提前快照的重试次数是有界的：最多 50 次尝试，间隔约 100 ms，这些间隔加起来大约 5 秒；每次尝试还包括一次快照的写入和 fsync，这部分没有时间上限。不做无上限重试，信号处理器中不做任何文件 I/O。第一次尝试会把命名空间标记为 draining：之后到达的每个 PURGE 或 REFRESH 失效都会被拒绝并记录日志，客户端得不到成功响应，因此在丢掉脏标记的快照之后不可能再有变更。

两种快照使用同一发布顺序：快照 → 可信 lineage 记录 → CLEAN 租约 → 移除 running 标记并对其目录 fsync。标记移除之前的每个窗口——写入、fsync、close、rename、目录 fsync、lineage 或租约发布——都 fail closed：脏标记保留或被恢复，失败的发布绝不会报告干净的已提交状态。标记移除是最后一步，只有一种例外：标记已被移除，但随后的目录 fsync 失败时，错误会被记录，标记不会被重建。这仍然是安全的，因为快照、lineage 记录和 CLEAN 租约在移除之前已经提交；没有落盘的移除只会让标记重新出现，下次启动为冷启动。

| 提前快照 | 最终快照 | 对下次启动的结果 |
|---|---|---|
| 成功 | 成功 | 正常的 CLEAN 重启 |
| 成功 | 失败 | 保留提前的 CLEAN；不重新创建脏标记 |
| 失败 | 成功 | 由最终快照覆盖 |
| 失败 | 失败 | 没有可信的 CLEAN；下次启动轮换 epoch |

崩溃遗留的 `<hex(name)>.*.tmp` 会在下次启动时于状态锁下被清扫。任意 SIGKILL 不在任何承诺之内：快照期间被杀最多留下一个临时文件和脏标记，下次启动为冷启动。只有已测试的提交点和故障时序是 fail closed 的。

`nginx -t` 和 `nginx -T` 从不创建看门狗、注册 atfork 处理器或写入持久化状态。reload 保留共享内存中的命名空间状态，master 保留其描述符，新的 worker 和缓存辅助进程再次关闭继承的描述符；在带有看门狗的运行中（前台 master 或单进程模式），最新的 cycle 会被发布给它。运行时降级（例如 fork 之后无法重启看门狗）会在本次运行剩余时间内撤销恢复：它把命名空间降级，或在无法撤销 lineage 记录时禁用其缓存；两种情况下该命名空间都不再进行任何提前或最终快照。

对"持久化绝不会让 nginx 停止"有一个狭窄的例外：master 只在创建看门狗线程前后屏蔽全部信号，并且总是恢复之前的信号掩码。如果经过一次有界重试后仍无法恢复掩码，进程会记录 `[emerg]` 并以状态 2 退出，因为若单进程 nginx 在 TERM/HUP 被屏蔽的状态下继续运行，它将永远无法被停止或 reload。这是不可恢复的进程控制状态，不是持久化失败的处理策略；普通的看门狗不可用仍然只是降级并继续服务。

<a id="mutation-commits-and-snapshots"></a>

### 变更提交与快照

一次 generation 失效是一个持久化序列，而不是一次存储：它在命名空间锁内开始，推进 serial，应用规则变更（精确或前缀规则，或整个命名空间的重置），发布使规则对查找可见的 generation，然后提交。共享状态记录提交证据——`committed_serial`、`mutation_in_progress`、`poisoned`，在[状态响应](DIRECTIVES.zh-CN.md#cache_purge_queue_status)中可见——每个快照在发布前都会先查询它：只要有变更未完成，任何快照都不能发布干净状态。提前尝试只是拒绝；最终尝试会拒绝并把 `poisoned` 闩上，因为此时 worker 已经退出，未完成的证据意味着变更者已死。因此在持久步骤之间被杀的 worker 会留下证据，让脏标记保持原位，下次启动轮换 epoch，绝不会让已失效条目复活。

各步骤之间会重新获取命名空间锁，因此在变更中途被杀的 worker 会释放锁，而不是把命名空间卡死。有一种卡死按设计不在范围内：nginx 共享区互斥锁不是健壮锁，持有接纳锁或命名空间锁时被杀的进程会让该锁一直保持锁定，直到完全重启。该状态不做恢复，也不声称能恢复；脏标记仍会让下次启动 fail closed。

<a id="trust-model"></a>

### 信任模型

- **看实际权限，不看标签。** 信任由 master 的有效 UID 与核心配置中的 worker 用户决定。非 root 的 master 无法切换用户，因此其 worker 总是与它同 UID；使用 `user root` 的 root master 同样如此。同 UID 的 master 与 worker 没有独立的信任域，也没有可以选择加入的开关：这样的运行从不恢复也不发布快照。只有在 lineage 记录能够被撤销时——即状态目录的父目录归 master 所有且组和其他用户不可写时——它才以非持久方式运行（内存中的新 epoch，失效在内存中生效，不写入任何可恢复的状态）。否则缓存被禁用、请求直通，原因仍显示为 `same-uid`，`persistence: "disabled"`。被完全控制的普通 worker 得不到攻击 root master 的通道：`init_process` 之后它不持有任何通往状态目录的描述符，无法解锁它已不再持有的锁，也无法在 master 退出后让锁继续存活。
- **受保护路径。** 状态目录、其父目录（存放 lineage 记录）、控制目录 `/var/lib/ngx-cache-purge` 及其父目录，以及所有相关祖先，在缓存的整个生命周期内都必须保持不可被攻击者写入。代码会拒绝当前不可信的路径；它不、也不能检测在假设边界之外完成的整体回滚。发生此类违规后，运维必须重置状态或改用新路径（参见[迁移](MIGRATION.zh-CN.md#resetting-and-recovering-namespace-state)）；仅修复权限不是恢复程序，不可回滚的信任锚点不在范围内。
- **lineage 是完整性校验，不是身份认证。** lineage 记录用单缓冲 SHA-1 链绑定完整快照。它能检测从状态目录内部替换或回滚的正文；它不是针对恶意同 UID 写入者的身份认证，而这种写入者本来就不会得到可恢复的命名空间。
- **信任边界不保护什么：规则本身。** 规则、epoch 和 generation 计数器位于每个 worker 都可写的共享内存中。干净关闭会把它们原样持久化，master 无法区分合法的 PURGE 与被攻陷的 worker 所做的修改。任何 worker 入侵之后都要重置状态（参见[迁移](MIGRATION.zh-CN.md#resetting-and-recovering-namespace-state)）；否则下一次重启会把被修改的规则当作可信状态恢复。
- **Linux OFD 锁。** master 在 `<state-directory>/.lock` 上取得独占的 open-file-description 锁，并在整个运行期间保持状态目录描述符和锁描述符；worker、缓存管理器和缓存加载器只会关闭继承的描述符。OFD 只解决锁和打开文件描述符的生命周期，不扩大平台保证。没有旧的进程锁回退，也没有独立的锁进程：没有锚定描述符后端或 OFD 后端时，命名空间以非持久方式运行。第二个存活的 master（二进制升级、第二个容器）会让命名空间缓存在该 master 的整个生命周期内被禁用，而不是冒两个写入者的风险。运行期没有任何东西会重新启用它，即使第一个 master 已经退出并释放了锁也是如此；只有在上一个 master 退出之后才启动的 master 才会正常恢复（参见[迁移](MIGRATION.zh-CN.md#binary-upgrade)）。
- **被保留的描述符。** 如果某个 worker 设法在 `init_process` 运行之前保留了继承的锁描述符副本，它可以让锁在 master 退出后仍然存活。锁会一直被持有到该进程消失；在此期间启动的 master 会发现锁被持有，并在自己的整个生命周期内以缓存禁用（`lock-contention`）的方式运行，因此仍需要完整重启。这个窗口位于任何请求被处理之前，容器的 cgroup 会回收残留进程；主机上的部署需要把这一点作为残余风险接受。
- **平台范围。** 持久化面向具备描述符相对后端和 OFD 锁的 Linux 实现。在其他 POSIX 平台上，命名空间以非持久方式运行。Windows 上信任预检、锁步骤、lineage 与租约检查以及恢复都被编译掉，Windows 不在受支持的持久化契约之内。按实际构建，Windows 上的命名空间会以 active 启动，其状态条目不显示 `persistence` 字段，却从不恢复任何快照，而关闭时仍会写出快照。这是对构建的描述，不是受支持的行为。
- **排除项。** 不同模块版本之间共享的状态和网络文件系统不在可信保证之内；reload 时遇到不同的共享状态布局或另一种格式版本的快照会被拒绝，而不是去解释它。

<a id="origin-load"></a>

### 源站负载

- 无论出于什么原因的冷启动（首次启动、非干净关闭、失败或不可信的快照、降级运行）都会更换 epoch：命名空间的每个既有缓存文件都不可达，在缓存变暖之前每个请求对源站都是 miss。请据此安排重启，并预期与命名空间规模成正比的源站流量。
- 被禁用的命名空间把每个请求都直通源站，直到 nginx 重启；模块从不在运行时切回，因此抖动的环境不会让缓存来回开关。
- 暖恢复保留 epoch 和规则，nginx 开始接受请求后 HIT 就会恢复。原生缓存加载器仍会从磁盘重建自己的共享内存索引，但对于尚未进入该索引的键，nginx 会按文件名直接打开缓存文件，因此暖恢复不需要等待加载器。加载器完成之前，受影响的只有缓存管理，例如 `inactive` 清理。在一次本地测量中（100,000 个对象，每秒 200 个请求，单个容器，回环网络），优雅重启后的 120 秒内所有请求都是 HIT，源站没有收到任何请求，而加载器用了约 111 秒；同一场景下轮换 epoch 的运行向源站发送了 21,349 个请求。测试套件不重复这项测量。
- 关闭期间的持久化失败会让提前快照在最终快照运行之前反复重试：最多 50 次尝试，间隔合计约 5 秒，再加上每次尝试中写入和 fsync 的时间，这部分没有时间上限。5 秒不是总延迟的上限。请为这些重试和最终快照给停止超时留出余量；在任何快照完成之前到达的强杀会让下次启动为冷启动。

<a id="reading-cache-files"></a>

### 在 generation 模式下读取缓存文件

缓存浏览器、预加载器或用量报告无法仅凭文件判断 generation 是否有效：失效后旧文件仍可能存在，即使尚无替代文件。generation 文件的 `KEY:` 行内容为 `p4:<namespace>:<epoch>:<generation>:<logical key>`。[状态端点](DIRECTIVES.zh-CN.md#cache_purge_queue_status)提供命名空间状态。键的当前 generation 为 `baseline`，除非精确匹配或前缀规则已将其提升；响应不包含这些规则本身。

| 文件所属命名空间的状态 | 判定 |
|---|---|
| 命名空间不在列表中 | `unknown` |
| 文件的 epoch 与 `epoch` 不同 | `stale` |
| Epoch 相同；文件的 generation 小于 `baseline` | `stale` |
| Epoch 相同；generation 不小于 `baseline`；`rules` 为 `false` | `live` |
| Epoch 相同；generation 不小于 `baseline`；`rules` 为 `true` | `unknown` |

这里的 **live** 仅表示文件未因命名空间 generation 而过时，并不证明内容新鲜、TTL 有效或 NGINX 缓存会 HIT。`namespaces_complete=false` 时，已返回的条目仍可使用，被省略的命名空间才属于未知。

如果另一个文件的命名空间、epoch 和逻辑键相同，但 generation 更高，就能证明较低 generation 的文件已过时：键的当前 generation 在同一 epoch 内不会下降。其他情况下，应保留 unknown 判定。

扫描前后各读取一次状态，按命名空间名称匹配条目。只有命名空间同时出现在两次响应中，且 `epoch`、`baseline`、`serial` 均未变化时，才使用基于状态的判定。状态缺失或变化时，应丢弃该命名空间的判定。Epoch 只比较是否相等。这些观测并不能阻止后续失效。

清理队列为空不能证明有效。失效前开始的请求可能在清理完成后写入旧 generation 文件；文件会保留到后续清理或原生缓存淘汰时。此外，清理只针对 PURGE location 的缓存路径，而一个命名空间可能由多条路径共享。

---

<a id="performance-tuning"></a>

## 性能调优

三个参数控制不同限制：`queue_size` 限制未完成工作，`batch_size` 按 worker 将任务分组，`throttle_ms` 设定组间暂停。修改前后应测量请求延迟、存储竞争和队列年龄。增加队列容量不会提升处理吞吐量。

以下预设只是起始配置，不是硬件性能承诺。列名省略公共前缀 `cache_purge_`。

| 负载／存储预算 | `queue_size` | `batch_size` | `throttle_ms` |
|---|---:|---:|---:|
| 资源受限的主机或存储 | 512 | 5 | 25ms |
| 通用起点 | 2048 | 20 | 10ms |
| 已测得剩余容量的高速存储 | 8192 | 50 | 5ms |
| 短时突发且保守后台处理 | 8192 | 5 | 50ms |

例如，通用预设为：

```nginx
cache_purge_background_queue on;
cache_purge_queue_size        2048;
cache_purge_batch_size        20;
cache_purge_throttle_ms       10ms;
```

较大队列能够吸收突发，但持续到达率高于完成率仍会将其填满。可用 `max(0, arrival_rate - completion_rate) * burst_seconds` 估算额外所需任务空间，速率应使用去重后实测的任务/秒。为任务时长差异和已有积压预留余量。接纳等待会增加打开的请求与连接；存储饱和时应将其内存和 FD 开销计入预算。

<a id="memory-sizing"></a>

### 内存计算

配置的共享区大小按本机构造体尺寸计算：

```text
Q = cache_purge_queue_size; P = native page size
I = sizeof(ngx_http_cache_purge_queue_item_t)
H = sizeof(ngx_http_cache_purge_queue_t)
A = max(ngx_cacheline_size, 64)
R = align(sizeof(ngx_http_cache_purge_stats_t), A)
S = 2 * (I + 2 * (512 + 1))
M = sum over cache paths of
    2 * (sizeof(ngx_http_cache_purge_path_t) + path_length + 1
         + A + R * NGX_MAX_PROCESSES)
zone_bytes = max(8 * P, align(H + Q * S + M, P))
```

| 组成部分 | 预留或占用内存 |
|---|---|
| 任务预留 | `Q * S`，含 slab 取整、内联键及池名称的余量 |
| 单路径指标 | `R * NGX_MAX_PROCESSES` 加对齐空间；192 字节步长、1024 槽位时为 192 KiB |
| 队列控制 | `H`，含进程所有者和代次数组 |
| 路径预留 | `M`，含名称、rbtree 根、对齐及指标数组 |
| 最小共享区 | 八个本机内存页 |

对实测的 LP64 布局（`I=184`、`H=20576`、路径记录 104 字节、统计记录 144 字节），假设缓存行 64 字节、页大小 4 KiB，且仅有一个长度 20 字节的缓存路径，公式给出：

| 容量 | 共享区字节数 | 共享区 MiB |
|---:|---:|---:|
| 512 | 1654784 | 1.58 |
| 2048 | 5373952 | 5.12 |
| 8192 | 20242432 | 19.30 |

任务的实际存储在 slab 舍入前为 `I + index_bytes + 1 + pool_name_bytes`。内嵌索引包含一个操作标记字节及传统键，或用于 generation 扫描的命名空间名。传统 `purge_all` 仅存储标记。容量同时约束待执行和执行中的分配。原生结构大小、缓存行、`NGX_MAX_PROCESSES` 和配置路径决定最终用量，Windows 和 32 位布局不同。reload 的保护记录额外占用 SHM，因此分配可能在任务数达到上限前失败。

进程内存单独计算。每个活动遍历使用固定键缓冲区、可复用的路径缓冲区，以及每个打开目录的固定大小栈帧。栈帧只存前缀长度，不复制祖先路径，因此存储为 `O(depth + longest_path)`，与文件总数无关。目录流还具有平台缓冲区。等待请求仅保留小型定时器／cleanup 状态，不持有遍历游标。线程栈和核心线程池有额外内存成本。

命名空间 SHM 使用单独配置的大小。测量的 LP64 布局中，一个 REFRESH 扫描器的固定候选缓冲区／上下文为 283864 字节（32 项），另有遍历帧和 HTTP 请求池内最多 32 个核心子请求。页完成后释放请求，续查使用新请求。其他等待者不分配候选数组。

<a id="throughput-and-latency"></a>

### 吞吐量与延迟

对持续忙碌的 worker，可使用以下近似：

```text
B = tasks completed in a batch
T = throttle delay in milliseconds
D = elapsed batch processing time in milliseconds, including slice waits
rate_per_worker ~= 1000 * B / (D + T) tasks/s
```

忽略 `D` 后仅得到调度上限 `1000 * B / T`，默认是每个 worker 每秒 1000 个任务。这既不是文件删除速率，也不是测量结果。若十个任务共耗时 200 ms，再加相同的 10 ms 暂停，则约为 47.6 任务/秒。worker 共享存储，因此乘以 worker 数并非吞吐保证。空闲 worker 检查新工作前，最多可能等待 `10 * T` 加事件循环延迟。

减小批次或增加暂停，可减少休息间隔之间的工作量。要降低磁盘操作时的 worker 延迟，请使用线程池。这些设置均无法限制单个系统调用，也不会将线程任务切分为多个批次。

---

<a id="monitoring-and-debugging"></a>

## 监控与调试

通过[状态端点](DIRECTIVES.zh-CN.md#cache_purge_queue_status)观察待处理工作、活动任务、接纳等待、重复请求、unlink 结果和 HIT/MISS。`202 Accepted` 确认接纳或合并，不证明删除完成或立即逻辑失效。应同时监控请求延迟、队列年龄及存储竞争。

请在 `http` 上下文中配置 `cache_purge_traffic_class`。变量在 log phase 刷新，因此 `$upstream_http_*` 等不可缓存的 upstream 变量会在收到响应头后读取。类别明细位于 `responses.by_class`；未匹配的值只计入总数。SHM 区在 reload 后保留三个类别槽位。需要第四个新名称的 reload 会被拒绝，且 `nginx -t` 无法检测该限制。参见 [cache_purge_traffic_class](DIRECTIVES.zh-CN.md#cache_purge_traffic_class)。

| 级别 | 条件 |
|---|---|
| `warn` | 键过长、任务所用池被移除，或配置值被限制 |
| `error` | 拒绝访问、缓存查找或 REFRESH 配置失败、清理重试耗尽；核心线程池或 Windows 读取失败 |
| `crit` | 文件打开／元数据查询／删除或目录操作失败；POSIX 核心读取失败 |
| `alert` | 文件关闭失败；master 与 worker 同 UID（`same-uid`）；epoch 标记无法持久化；没有安全 epoch（缓存被禁用）；快照放不进共享区；看门狗不可用 |
| `emerg` | 无效配置、不兼容 SHM、调整共享区大小，或 reload 元数据分配失败；信号掩码无法恢复，随后 `exit(2)`。命名空间持久化方面：脏标记无法创建、同步或替换，或 epoch 标记无法创建；中止的启动在回滚时有步骤失败；两个命名空间解析到同一状态目录或使用同一锁 inode；reload 时找不到可用的共享状态或命名空间身份已变更 |
| `debug` | 额外请求和遍历上下文 |

命名空间持久化诊断（均带 `ngx_cache_purge: ` 前缀；命名空间级别的消息还带命名空间名称）：

| 消息主题 | 级别 | 含义 |
|---|---|---|
| `master and worker processes run as the same user` | `alert` | lineage 记录可撤销时的非持久运行，`same-uid`；否则随后出现 `no safe cache epoch` alert，缓存被禁用且原因不变 |
| `cannot create state directory`、`cannot open state path`、`must be owned by the user running the nginx master`、`cannot restrict the state directory` | `warn` | 非持久运行，`state-directory`；修正属主和权限后重启 |
| `has no fork-safe open-file-description lock backend`、`cannot open namespace lock`、`namespace lock file is not a regular file` | `warn` | 非持久运行，`state-lock` |
| `is locked by another live nginx master` | `warn` | 缓存被禁用，`lock-contention`；不支持第二个 master |
| `the parent directory of the state path must be owned by the user running the nginx master` | `warn` | 缓存被禁用，`parent-directory` |
| `cannot precommit a running restore lease` | `alert` | 缓存被禁用，`control-directory` |
| `cannot create a running marker`、`cannot sync the running marker`、`cannot replace` | `emerg` | 脏标记无法创建或无法证明持久；命名空间缓存被禁用（`state-directory`），随后出现 `no safe cache epoch` alert |
| `cannot create a new epoch` | `emerg` | epoch 标记无法创建（I/O 错误）；运行被降级（`state-directory`），或在无法撤销 lineage 记录时被禁用 |
| `no safe cache epoch can be established` | `alert` | 缓存被禁用：操作系统 CSPRNG 不可用时为 `no-entropy`，否则是持久状态不可用（标记无法证明持久、父目录或控制目录不可信，或降级结果无法撤销 lineage 记录）；修正原因后重启 |
| `resolve to the same state directory`、`use the same lock inode` | `emerg` | 两个命名空间指向同一目录或同一锁 inode；整个启动带回滚中止 |
| `has no shared state`、`has no initialized shared state`、`has no active master persistence registry`、`changes state path`、`has shared state version`、`cache purge namespace zone identity changed` | `emerg` | reload 时找不到可用的共享状态或命名空间身份已变更；需要完全重启 |
| `cannot restore state directory mode during rollback`、`cannot remove new state directory` | `emerg` | 中止的启动在回滚时有步骤失败；重启前请检查状态目录 |
| `refusing to restore the persisted state` | `warn` | 以新 epoch 冷启动；消息指明失败的租约、lineage 或格式契约以及运维重置方式 |
| `was not shut down cleanly; rotating its epoch` | `warn` | 发现脏标记；冷启动 |
| `running non-persistent for this run` | `warn` | 带原因的降级模式；失效仍在内存中生效，但该命名空间不再进行任何提前或最终快照，下次启动为冷启动 |
| `is draining for a shutdown snapshot; the invalidation is rejected`、`nginx is shutting down; the purge request is rejected` | `warn` | 关闭期间晚到的 PURGE/REFRESH 被拒绝 |
| `refusing to publish a clean snapshot because a generation mutation is unfinished` | `error` | 保留脏标记；下次启动轮换 |
| `the early shutdown snapshot attempt budget is exhausted` | `warn` | 最终快照会再重试一次 |
| `cannot restore the master signal mask ... exits now` | `emerg` | 进程以状态 2 退出；请修复导致 `pthread_sigmask` 失败的环境 |
| `runs with its cache disabled; the purge request is refused` | `warn` | PURGE/REFRESH 返回 `500 cache_unavailable` |

模块诊断使用 NGINX 原生日志函数，消息以 `ngx_cache_purge: ` 开头。严重级别、时间戳、进程／线程 ID、errno 说明及请求或配置上下文由 NGINX 按配置的输出格式添加。文件系统消息标明实际失败的操作及带引号的路径；namespace 和 REFRESH 错误标明对象与拒绝原因。日志采集应使用标准 NGINX 错误日志解析器，并按消息前缀筛选。

调试消息使用 `NGX_LOG_DEBUG_HTTP`，需要同时启用 `--with-debug` 构建及 `error_log /var/log/nginx/error.log debug;`。

队列压力通过接纳等待指标表示，而非每次重试输出警告。文件已消失属于预期竞态，不产生模块诊断。NGINX 核心函数输出的消息（包括配置解析器、内存分配器、I/O 和线程池）保留核心格式；排障时请查看完整日志。

```bash
tail -f /var/log/nginx/error.log | grep 'ngx_cache_purge:'
```

已覆盖的诊断见[日志检查](../../t/TESTING.md#logging-contracts)。

---

<a id="troubleshooting"></a>

## 故障排查

| 症状 | 检查或调整 |
|---|---|
| 大遍历期间 worker 延迟升高 | 启用后台队列并使用 I/O 线程池。精确键／Vary 及后台关闭时的操作仍同步执行。 |
| 接纳等待者增加 | 检查到达率、队列年龄、池容量和磁盘负载。增加任务容量只缓冲突发，调整大小需重启。 |
| iowait 高 | 减小 `cache_purge_batch_size`，增大 `cache_purge_throttle_ms`，并限制清理请求流入。 |
| 队列处理慢 | 增大批次或减少暂停前，先测量任务耗时和存储竞争。 |
| 客户端仍期望旧的 `412`/`404` | 删除 `cache_purge_legacy_status`；处理 `200` 和 `Cache-Purge-Code: no_match`。 |
| Vary 变体残留 | 启用 `cache_purge_vary_aware`，检查主文件清理结果及 511 字节变体键上限。 |
| 已接纳工作似乎未完成 | 检查活动任务、恢复和文件错误。`202` 不是完成回执；疑似 SHM 损坏需要重启。 |
| 状态显示 `persistence: "degraded"`、`degraded_reason: "same-uid"` | master 与 worker 同一 UID。让 worker 以其他用户运行（root master 下配置 `user ...;`）并重启；reload 不会重新评估。在此之前失效在内存中生效，每次重启都是冷启动。这种降级模式只在状态目录的父目录为 master 私有时存在；若原因相同而 `persistence: "disabled"`，说明 lineage 记录无法撤销，缓存被关闭。 |
| `degraded_reason: "state-directory"` | 检查状态目录是否存在、是否为目录、是否归 master 用户所有、组和其他用户是否不可写（`chown`、`chmod 0700`），然后重启。 |
| `degraded_reason: "state-lock"` | 平台没有 OFD 锁后端，或 `.lock` 不是归 master 所有、权限为 `0600` 的单链接普通文件。持久化需要 Linux。 |
| `degraded_reason: "watchdog"` | 无法创建或重启关闭看门狗，命名空间因此在本次运行中被降级。它不再进行任何提前或最终快照：lineage 记录被污染，下次启动为冷启动，失效仍在内存中生效。查看前面关于 `pthread_create`、`pthread_atfork` 或信号掩码错误的 `alert`。 |
| `persistence: "disabled"`，每个请求对源站都是 MISS | 阅读 `degraded_reason`：`no-entropy`（操作系统随机数）、`lock-contention`（第二个存活 master）、`parent-directory`（修正状态目录的父目录）、`control-directory`（修正 `/var/lib/ngx-cache-purge` 及其父目录）、`state-directory`（标记无法持久化），或 `same-uid` 与 `watchdog`：运行本应被降级，但因为状态目录的父目录不是 master 私有或 lineage 记录无法写入而无法撤销它，缓存因此被禁用。修正原因和该父目录后重启；运行时不会自动重新启用缓存。 |
| 重启后所有请求都是 MISS | 冷启动的正常现象：非干净关闭、失败或不可信的快照，或上一次降级运行都会轮换 epoch。在日志中查找 `was not shut down cleanly` 或 `refusing to restore`，并在状态响应中查看降级模式。 |
| 状态响应中 `committed_serial` 落后于 `serial` 或 `mutation_in_progress: true` | 在 active 命名空间（没有 `persistence` 字段）中表示有变更正在进行；提交后这三个字段会消失。如果持续存在，说明 worker 在变更步骤之间死亡：所有快照拒绝发布干净状态，下次启动轮换 epoch。`degraded` 或 `disabled` 条目始终带这三个字段，即使取的是健康值：它们单纯出现并不说明什么，只有 `committed_serial` 低于 `serial` 或 `mutation_in_progress: true` 才有意义。 |
| 最终关闭时日志出现 `refusing to publish a clean snapshot because a generation mutation is unfinished` | 保留脏标记，下次启动轮换 epoch；除冷启动带来的源站负载外无需处理。`poisoned` 只由该最终快照闩上，而此时 worker 已经退出，所以状态响应通常无法显示 `poisoned: true`；不要在那里找它。 |
| 关闭期间 PURGE 或 REFRESH 没有响应 | 正常现象：提前快照开始后，失效会被拒绝并记录日志。重启后重试。 |
| PURGE 或 REFRESH 返回 `500 cache_unavailable` | 命名空间缓存被禁用；参见 `persistence: "disabled"` 一行。 |

---

<a id="temporary-directories"></a>

## 临时目录

遍历按完整路径组件比较，跳过缓存根下已配置的临时目录。未配置为临时路径时，`proxy_temp` 之类名称并非保留名。只有文件名恰为 32 个十六进制字符的普通文件才是删除候选。数字名和带后缀的缓存写入临时文件会跳过，包括 `use_temp_path=off` 的写入。

所有扫描还会验证原生头版本、偏移、完整 `KEY: ` 标记、CRC32 及键／变体文件名哈希，键上限固定为 8192 字节。即使 purge-all 也会跳过损坏、截断、版本不符或不匹配的文件。ETag/Vary 长度等于核心上限时允许通过。格式验证不能证明恶意文件可信。

配置的缓存根目录可为符号链接或 Windows junction；子级符号链接／重解析点会跳过。POSIX 在完整功能探测通过后，使用核心 `ngx_openat_file`／`ngx_file_at_info` 及 no-follow 标记访问子目录和文件，并相对已持有的父目录删除。这可防止子级链接被替换后重定向路径，但不是防御已打开目录被移动的沙箱。Windows 和旧 Unix 使用核心完整路径操作及链接检查，仍存在路径替换竞争。传统精确键的核心查找／删除也使用完整路径。缓存根目录应保持私有，不允许不可信写入者。

配置路径应采用统一、规范的拼写。比较不会解析符号链接、挂载或 Unicode 别名。任务保留保护集合，新的重复请求更新等待任务或下一轮重跑；当前运行的遍历保留原集合。这不是所有存活 worker 代次设置的并集。相关任务仍待处理或运行时，不要改变这些路径的用途。

---

<a id="testing"></a>

## 测试

[测试覆盖说明](TEST_COVERAGE.zh-CN.md)列出了已验证的行为与尚未覆盖的情况。

在 Docker 中构建并运行全部套件：

```sh
make test-all
NGINX_VERSION=1.31.11 make test-all
```

在 `t/` 中仍可使用原有 Compose 服务：

```sh
docker-compose -f docker-compose.test.yml build nginx-test
docker-compose -f docker-compose.test.yml run --rm nginx-test

docker-compose -f docker-compose.test.yml run --rm test-basic
docker-compose -f docker-compose.test.yml run --rm test-queue
docker-compose -f docker-compose.test.yml run --rm test-config
docker-compose -f docker-compose.test.yml run --rm test-memory
docker-compose -f docker-compose.test.yml run --rm test-performance
docker-compose -f docker-compose.test.yml run --rm test-native
docker-compose -f docker-compose.test.yml run --rm test-runtime
```

使用 Compose 插件时，将 `docker-compose` 换成 `docker compose`。Makefile 会识别两者。`nginx-test` 和 `make test-all` 通过与 CI 相同的 `prove` 入口运行全部七个 `t/*.t` 套件。集成镜像包括原生辅助函数／布局检查和线程池运行时测试。禁用线程的严格构建负责验证增量执行。任何测试失败都会使命令失败。

严格构建、sanitizer、Valgrind、平台作业和报告见 [`t/TESTING.md`](../../t/TESTING.md)。所有 GitHub 作业都定义在 `build-test-release.yml` 中。

<a id="security"></a>

## 安全

- 用 `allow` / `deny` 或上游认证层限制 PURGE 端点，切勿公开暴露。
- 按流量规模设置 `cache_purge_queue_size`，限制请求洪峰下的共享内存占用。
- 可为清理 location 配置 `limit_req`，把清理请求的速率与普通流量分开限制。
- 世代模式：状态目录必须归运行 nginx master 的用户所有，且组和其他用户不可写；在 Linux 上持久化还要求 master 与 worker 使用不同用户。目录违规、同 UID、第二个存活 master 或操作系统没有随机数，都会以可见的状态和日志让命名空间降级或禁用，而不是让 nginx 停止；参见[信任模型](#trust-model)和[原因表](DIRECTIVES.zh-CN.md#namespace-degraded-and-disabled-modes)。在缓存的整个生命周期内保持控制路径、状态路径及其所有祖先不可被攻击者写入，并在任何违规之后[重置状态](MIGRATION.zh-CN.md#resetting-and-recovering-namespace-state)：模块会拒绝当前不可信的路径，但无法检测历史回滚。
- 世代模式：每个不同的清理选择器都可能新增规则，单个选择器最长 8096 字节。耗尽 `cache_purge_namespace` 会重置命名空间，使其所有条目失效，并返回 `507`。请限制 PURGE 和 REFRESH 的发送者，并对状态响应中持续增长的 `full` 计数设置告警。
