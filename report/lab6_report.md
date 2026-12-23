# Lab6 进程调度实验报告

- 课程：操作系统实验
- 实验：Lab6 进程调度
- 小组成员学号：2410959、2411966、2412168
- 源码目录：`lab6/lab6_new`

## 1 实验目的

在 Lab5 用户进程的基础上，理解操作系统的处理器调度机制，熟悉 ucore 的调度器框架，并完成以下内容：

1. 更新进程控制块中的调度字段和时钟中断处理；
2. 理解 `sched_class`、`run_queue` 以及调度器框架与具体算法的解耦；
3. 实现 Round-Robin（RR）时间片轮转调度算法；
4. 实现基于斜堆优先队列的 Stride Scheduling；
5. 在 `sched_init()` 中切换调度类；
6. 完成 Challenge 1 中的非抢占式 FIFO 调度算法；
7. 使用 QEMU 和评分脚本验证调度行为。

Lab6 的代码建立在 Lab2～Lab5 已经完成的物理内存管理、虚拟内存管理、进程创建、系统调用、Trap 和进程退出机制之上。

## 2 实验环境与项目结构

实验平台为 RISC-V 64 位 ucore，使用 RISC-V GCC 交叉编译，QEMU `virt` 机器运行，OpenSBI 作为固件。

与 Lab5 相比，Lab6 新增或修改的主要内容如下：

- `kern/process/proc.h`：增加 `rq`、`run_link`、`time_slice`、`lab6_run_pool`、`lab6_stride`、`lab6_priority`；
- `kern/schedule/sched.h`：定义 `struct sched_class`、`struct run_queue`；
- `kern/schedule/sched.c`：实现调度器框架；
- `kern/schedule/default_sched.c`：实现 RR 调度器；
- `kern/schedule/default_sched_stride.c`：实现 Stride 调度器；
- `libs/skew_heap.h`：提供斜堆优先队列；
- `kern/syscall/syscall.c`：增加 `sys_gettime`、`sys_lab6_set_priority`；
- `user/priority.c`、`user/matrix.c`：调度测试程序；
- `user/fifo.c`：本实验为 Challenge 1 增加的 FIFO 测试程序。

## 3 整体逻辑线

本实验按照下面的顺序展开：

```text
Lab2～Lab5 基础功能回填
  -> alloc_proc 初始化 Lab6 调度字段
  -> 时钟中断接入调度节拍
  -> 建立 sched_class / run_queue 调度框架
  -> 实现 RR 调度器
  -> 实现 Stride 调度器
  -> 在 sched_init 中选择具体调度类
  -> 使用 priority / fifo 测试观察调度行为
```

调度框架与具体策略的关系为：

```text
通用调度框架 sched.c
  -> sched_class 函数指针
       -> RR_scheduler
       -> Stride_scheduler
       -> FIFO_scheduler
```

## 4 Lab2～Lab5 内容回填

在实现 Lab6 前，先将 Lab2～Lab5 的内容按函数合并回填到 Lab6 骨架中，主要包括：

- Lab2：`default_pmm.c` 的物理页分配与释放、`pmm.c` 的 `page_init()`；
- Lab3：Trap 入口 `__alltraps` 调用 `trap(sp)`；
- Lab4：`switch_to()`、`page_remove()`、`page_insert()`、进程基础创建和 `schedule()`；
- Lab5：`copy_range()`、`dup_mmap()`、`do_execve()`、`load_icode()`、`do_fork()`、`do_wait()`、`do_exit()`、系统调用和 U/S Trap 切换。

在回填时保留了 Lab6 新增的调度字段、系统调用和用户测试程序，没有直接用 Lab5 文件覆盖 Lab6 骨架。例如：

- `do_fork()` 继续使用 Lab6 的 `wakeup_proc()`，由 `wakeup_proc()` 负责将新进程加入运行队列；
- `syscall.c` 在回填 Lab5 系统调用时保留 Lab6 的 `sys_gettime()` 和 `sys_lab6_set_priority()`；
- `trap.c` 同时包含 Lab5 的异常处理和 Lab6 的调度节拍处理；
- `kmalloc.c` 保留 `slob_nr_pages()`，用于进程退出后的内存泄漏检查。

## 5 功能模块一：调度器框架准备

### 5.1 `alloc_proc()` 更新

在 `kern/process/proc.c` 的 `alloc_proc()` 中，除保留 Lab4/Lab5 原有字段初始化外，增加：

```c
proc->rq = NULL;
list_init(&(proc->run_link));
proc->time_slice = 0;
skew_heap_init(&(proc->lab6_run_pool));
proc->lab6_stride = 0;
proc->lab6_priority = 1;
```

含义：

- `rq`：进程所属运行队列，尚未入队时为 `NULL`；
- `run_link`：RR/FIFO 使用的链表节点；
- `time_slice`：剩余时间片；
- `lab6_run_pool`：Stride 斜堆节点；
- `lab6_stride`：当前虚拟执行时间；
- `lab6_priority`：进程优先级，优先级越大获得的 CPU 时间越多。

初始化时不能让进程提前进入运行队列，因此这里只初始化数据结构和字段，不调用 `enqueue`。

### 5.2 `interrupt_handler()` 更新

在 `kern/trap/trap.c` 的 `IRQ_S_TIMER` 分支中，每次时钟中断完成：

```c
clock_set_next_event();
ticks++;
if (current != NULL)
{
    sched_class_proc_tick(current);
}
if (ticks % TICK_NUM == 0)
{
    print_ticks();
}
```

其中 `sched_class_proc_tick(current)` 将当前时钟节拍交给调度类处理。具体调度类在 `proc_tick()` 中决定：

- RR：递减时间片，减到 0 时设置 `need_resched`；
- Stride：同样递减时间片，减到 0 时设置 `need_resched`；
- FIFO：`proc_tick()` 为空，不进行时间片抢占。

这样中断处理函数不需要知道当前使用的是哪一种调度算法，保持了框架与策略的解耦。

`print_ticks()` 在 `DEBUG_GRADE` 下会打印 `End of Test.` 并触发 EOT panic，用于结束评分环境中的 QEMU。

### 5.3 `struct sched_class` 分析

调度类结构定义如下：

```c
struct sched_class {
    const char *name;
    void (*init)(struct run_queue *rq);
    void (*enqueue)(struct run_queue *rq, struct proc_struct *proc);
    void (*dequeue)(struct run_queue *rq, struct proc_struct *proc);
    struct proc_struct *(*pick_next)(struct run_queue *rq);
    void (*proc_tick)(struct run_queue *rq, struct proc_struct *proc);
};
```

各函数指针的作用和调用时机：

| 接口 | 作用 | 调用位置 |
|---|---|---|
| `init` | 初始化运行队列 | `sched_init()` |
| `enqueue` | 将可运行进程加入运行队列 | `wakeup_proc()`、`schedule()` |
| `dequeue` | 将进程从运行队列取出 | `schedule()` 选中进程后 |
| `pick_next` | 选择下一个进程 | `schedule()` |
| `proc_tick` | 处理时钟节拍和时间片 | `sched_class_proc_tick()` |

使用函数指针而不是在 `sched.c` 中写死 `if (RR) ... else if (Stride) ...` 的原因是：

1. 新增调度算法时不需要修改通用调度流程；
2. 不同算法可以共享统一接口；
3. 调度框架只负责调度流程，具体策略由调度类封装。

### 5.4 `struct run_queue` 的 Lab5/Lab6 对比

Lab5 没有独立的 `run_queue`，调度器直接在 `proc_list` 中扫描 `PROC_RUNNABLE` 进程，FIFO 语义隐含在扫描逻辑中。

Lab6 引入了：

```c
struct run_queue {
    list_entry_t run_list;
    unsigned int proc_num;
    int max_time_slice;
    skew_heap_entry_t *lab6_run_pool;
};
```

- `run_list`：RR 和 FIFO 使用的双向链表；
- `proc_num`：队列中的进程数；
- `max_time_slice`：最大时间片；
- `lab6_run_pool`：Stride 使用的斜堆根节点。

需要同时保留链表和斜堆的原因是：

- RR/FIFO 按到达顺序进行队列操作，链表最自然；
- Stride 每次要选择 `lab6_stride` 最小的进程，斜堆优先队列更高效；
- 两者复用同一个 `struct run_queue`，使调度类接口保持统一。

### 5.5 `sched_init()`、`wakeup_proc()` 和 `schedule()` 的变化

#### `sched_init()`

```c
sched_class = ...;
rq = &__rq;
rq->max_time_slice = MAX_TIME_SLICE;
sched_class->init(rq);
```

负责选择具体调度类并初始化运行队列。

#### `wakeup_proc()`

当进程从睡眠态被唤醒时：

```c
proc->state = PROC_RUNNABLE;
proc->wait_state = 0;
if (proc != current)
{
    sched_class_enqueue(proc);
}
```

即新唤醒且不是当前进程的任务会进入当前调度类的运行队列。

#### `schedule()`

```c
local_intr_save(intr_flag);
current->need_resched = 0;

if (current->state == PROC_RUNNABLE)
{
    sched_class_enqueue(current);
}

if ((next = sched_class_pick_next()) != NULL)
{
    sched_class_dequeue(next);
}

if (next == NULL)
{
    next = idleproc;
}

next->runs++;
if (next != current)
{
    proc_run(next);
}
local_intr_restore(intr_flag);
```

流程含义：

1. 进入调度时先清除 `need_resched`；
2. 当前进程如果仍然可运行，则重新入队；
3. 从当前调度类选择一个可运行进程；
4. 被选中的进程从运行队列出队，准备运行；
5. 没有可运行进程时选择 `idleproc`；
6. 调用 `proc_run()` 切换地址空间和上下文。

该函数不包含任何 RR 或 Stride 的具体逻辑，完全通过 `sched_class_*` 接口与调度类交互。

### 5.6 调度初始化流程和完整调度流程

#### 初始化流程

```text
kern_init
  -> pmm_init
  -> vmm_init
  -> sched_init
       -> 选择 sched_class
       -> sched_class->init(rq)
  -> proc_init
       -> 创建 idleproc
       -> kernel_thread(init_main)
            -> do_fork
            -> wakeup_proc
            -> sched_class_enqueue
  -> clock_init
  -> intr_enable
  -> cpu_idle
       -> schedule
```

#### 调度流程

```text
时钟中断
  -> interrupt_handler
  -> sched_class_proc_tick(current)
  -> proc_tick()
  -> 时间片递减
  -> 时间片为 0
  -> current->need_resched = 1
  -> Trap 返回路径
  -> schedule()
  -> 当前进程若 RUNNABLE 则入队
  -> pick_next()
  -> dequeue()
  -> proc_run()
  -> switch_to()
```

`need_resched` 是一个“请求调度”标记，而不是立即切换。内核只有在合适的调度点，例如 Trap 返回路径、主动调用 `schedule()` 或 `cpu_idle()` 中，才真正进行上下文切换。

### 5.7 调度算法切换机制

在 `kern/schedule/sched.c` 中通过 `sched_class` 指针切换：

```c
#if defined(LAB6_SCHED_RR)
    sched_class = &default_sched_class;
#elif defined(LAB6_SCHED_FIFO)
    sched_class = &fifo_sched_class;
#else
    sched_class = &stride_sched_class;
#endif
```

默认选择 Stride。

- 编译时定义 `LAB6_SCHED_RR`：运行 RR；
- 编译时定义 `LAB6_SCHED_FIFO`：运行 FIFO；
- 两个宏都不定义：运行 Stride。

如果需要在系统运行过程中动态切换调度算法，不能只修改指针，因为旧运行队列中可能仍有进程。动态切换还需要关闭中断、取出旧运行队列中的进程、重新初始化 `rq`、重新入队，并恢复中断。

## 6 功能模块二：Round Robin 调度

### 6.1 Spec

- 实现 `RR_init`、`RR_enqueue`、`RR_dequeue`、`RR_pick_next`、`RR_proc_tick`；
- 可运行进程按 FIFO 顺序排列；
- 时间片初始化为 `rq->max_time_slice`；
- 时间片耗尽后设置 `need_resched = 1`；
- 正确维护 `run_link`、`rq`、`proc_num`；
- 空队列返回 `NULL`；
- 定义 `default_sched_class`，名称为 `RR_scheduler`。

### 6.2 Prompt

> 请在 RISC-V ucore Lab6 中实现 Round-Robin 调度类。复用 `sched.h` 中的 `run_queue` 和 `proc_struct`，在 `kern/schedule/default_sched.c` 中实现 `RR_init`、`RR_enqueue`、`RR_dequeue`、`RR_pick_next` 和 `RR_proc_tick`。要求使用 `run_list` 链表维护队列，按队尾入队、队首选取；进程时间片无效时设置为 `rq->max_time_slice`；时钟节拍每次递减时间片，耗尽时设置 `need_resched`；维护 `rq`、`proc_num` 和链表节点状态。最后定义名为 `RR_scheduler` 的 `default_sched_class`，保证空队列、重复入队和非法时间片等边界情况处理正确。

### 6.3 实现分析

#### `RR_init`

```c
list_init(&(rq->run_list));
rq->proc_num = 0;
rq->max_time_slice = MAX_TIME_SLICE;
rq->lab6_run_pool = NULL;
```

初始化空运行队列，并保证单独调用初始化时 `max_time_slice` 也有确定值。

#### `RR_enqueue`

```c
assert(list_empty(&(proc->run_link)));
if (proc->time_slice <= 0 || proc->time_slice > rq->max_time_slice)
{
    proc->time_slice = rq->max_time_slice;
}
proc->rq = rq;
list_add_before(&(rq->run_list), &(proc->run_link));
rq->proc_num++;
```

- 断言防止重复入队；
- 修正无效时间片；
- 通过 `list_add_before(&rq->run_list, ...)` 加入队尾。

#### `RR_dequeue`

```c
assert(!list_empty(&(proc->run_link)));
list_del_init(&(proc->run_link));
proc->rq = NULL;
rq->proc_num--;
```

从链表移除节点，并把 `run_link` 重置为空节点，方便下一次入队。

#### `RR_pick_next`

```c
if (list_empty(&(rq->run_list)))
{
    return NULL;
}
return le2proc(list_next(&(rq->run_list)), run_link);
```

始终选择队首元素。

#### `RR_proc_tick`

```c
if (proc->time_slice > 0)
{
    proc->time_slice--;
}
if (proc->time_slice == 0)
{
    proc->need_resched = 1;
}
```

时间片耗尽时只设置调度请求，真正切换发生在 `schedule()` 中。

### 6.4 与 Lab5 的调度函数对比

Lab5 的 `schedule()` 直接扫描 `proc_list` 选取下一个 `PROC_RUNNABLE` 进程；Lab6 的 `schedule()` 则通过：

```text
sched_class_enqueue
sched_class_pick_next
sched_class_dequeue
```

完成同样的调度流程。

如果不做这个改动，Lab6 新增的 RR、Stride、FIFO 调度类无法接管调度策略，所有算法都会继续使用 Lab5 的固定扫描逻辑，调度框架就失去了可扩展性。

### 6.5 QEMU 现象

在 RR 环境下运行 `fifo` 测试时，可以观察到三个子进程先先后开始执行，再分别结束，说明 RR 会按时间片在可运行进程之间轮转。由于标准 RR 不区分优先级，`priority` 测试在 RR 下不会呈现 Stride 那样的优先级比例分配效果。

### 6.6 RR 的优缺点

优点：

- 实现简单，公平性较好；
- 每个可运行进程都有机会在有限时间内得到 CPU；
- 响应时间较稳定。

缺点：

- 不区分进程优先级；
- 时间片过短会增加上下文切换开销；
- 时间片过长会降低交互性；
- 不同进程的计算量差异较大时，公平性只是按时间片轮转意义的公平。

### 6.7 拓展思考

#### 优先级 RR

可以为每个优先级建立独立运行队列，调度时从最高非空优先级队列取进程；时间片可设为与优先级相关的权重。还需要处理优先级耗尽、饥饿和优先级反转。

#### 多核调度

当前 ucore 只支持单个 CPU 核，只有一个全局 `run_queue`。多核实现需要：

- 每个 CPU 拥有独立运行队列；
- 加锁保护共享进程状态和迁移过程；
- 支持进程 affinity；
- 增加负载均衡和跨核迁移；
- 处理当前进程在核间迁移时的上下文一致性问题。

## 7 功能模块三：Stride Scheduling

### 7.1 Spec

- 使用 `lab6_stride` 表示进程当前虚拟时间；
- 使用 `lab6_priority` 表示优先级；
- 每次调度选择 `stride` 最小的进程；
- 选中后执行：

```text
pass = BIG_STRIDE / priority
stride += pass
```

- 使用斜堆优先队列组织运行队列；
- 正确处理 32 位无符号整数溢出；
- 实现 `proc_stride_comp_f`、`stride_init`、`stride_enqueue`、`stride_dequeue`、`stride_pick_next`、`stride_proc_tick`；
- 定义名为 `stride_scheduler` 的 `stride_sched_class`。

### 7.2 Prompt

> 请在 RISC-V ucore Lab6 中实现 Stride Scheduling。以 `BIG_STRIDE = 0x7FFFFFFF` 为基准，按 `pass = BIG_STRIDE / priority` 更新被调度进程的 `lab6_stride`。使用 `skew_heap` 作为运行队列，`proc_stride_comp_f` 通过 `(int32_t)(p->lab6_stride - q->lab6_stride)` 比较两个进程并处理无符号整数溢出。实现 `stride_init`、`stride_enqueue`、`stride_dequeue`、`stride_pick_next`、`stride_proc_tick`，保证 `lab6_run_pool`、`rq`、`proc_num` 和 `rq->lab6_run_pool` 一致。空队列返回 `NULL`，优先级为 0 时按 1 处理；时间片耗尽时设置 `need_resched`。最后定义 `stride_sched_class`。

### 7.3 实现分析

#### 比较函数

```c
static int
proc_stride_comp_f(void *a, void *b)
{
    struct proc_struct *p = le2proc(a, lab6_run_pool);
    struct proc_struct *q = le2proc(b, lab6_run_pool);
    int32_t c = (int32_t)(p->lab6_stride - q->lab6_stride);
    if (c > 0)
    {
        return 1;
    }
    else if (c < 0)
    {
        return -1;
    }
    return 0;
}
```

`skew_heap` 的合并函数在 `comp(a, b) == -1` 时选择 `a` 作为根，因此返回 `-1` 表示 `p` 的 `stride` 更小、优先级更高。

使用减法后再转 `int32_t` 可以处理 `uint32_t` 溢出回绕。因为任意两个可运行进程的 `stride` 差值不会超过一次最大的 `pass`，而 `pass <= BIG_STRIDE = 0x7FFFFFFF`，所以差值可以安全放入有符号 32 位整数。

#### `stride_init`

```c
list_init(&(rq->run_list));
rq->lab6_run_pool = NULL;
rq->proc_num = 0;
rq->max_time_slice = MAX_TIME_SLICE;
```

`run_list` 虽然不参与 Stride 的调度选择，但仍进行初始化，保持 `run_queue` 结构状态完整。

#### `stride_enqueue`

```c
if (proc->time_slice <= 0 || proc->time_slice > rq->max_time_slice)
{
    proc->time_slice = rq->max_time_slice;
}
if (proc->lab6_priority == 0)
{
    proc->lab6_priority = 1;
}
proc->rq = rq;
rq->lab6_run_pool =
    skew_heap_insert(rq->lab6_run_pool,
                     &(proc->lab6_run_pool),
                     proc_stride_comp_f);
rq->proc_num++;
```

处理时间片、0 优先级和斜堆插入，维护运行队列计数。

#### `stride_pick_next`

```c
if (rq->lab6_run_pool == NULL)
{
    return NULL;
}

struct proc_struct *proc = le2proc(rq->lab6_run_pool, lab6_run_pool);
uint32_t priority = proc->lab6_priority ? proc->lab6_priority : 1;
proc->lab6_stride += BIG_STRIDE / priority;
return proc;
```

斜堆根节点就是当前 `stride` 最小的进程；返回它之前增加它的 `stride`，为下一次竞争作准备。

#### `stride_dequeue`

```c
assert(rq->lab6_run_pool != NULL);
rq->lab6_run_pool = skew_heap_remove(rq->lab6_run_pool,
                                     &(proc->lab6_run_pool),
                                     proc_stride_comp_f);
proc->rq = NULL;
rq->proc_num--;
```

从斜堆移除被调度类取出的节点，并清除所属队列。

#### `stride_proc_tick`

与 RR 类似，时间片递减，减到 0 后设置 `need_resched = 1`。

### 7.4 为什么 Stride 能让时间与优先级成正比

设进程 `i` 的优先级为 `priority_i`，每次被调度时其 `stride` 增加：

```text
pass_i = BIG_STRIDE / priority_i
```

调度器总是选择当前 `stride` 最小的进程。因此在很多次调度之后，各进程的 `stride` 会保持在相差不超过一次最大 `pass` 的范围内。经过 `n_i` 次调度后，进程 `i` 的 `stride` 近似为：

```text
n_i × BIG_STRIDE / priority_i
```

如果 `stride` 近似相等，则有：

```text
n_i / priority_i ≈ 常数
```

所以：

```text
n_i ∝ priority_i
```

即优先级越高，`pass` 越小，`stride` 增长越慢，获得的调度次数和 CPU 时间越多，长期比例近似等于优先级比例。

### 7.5 测试结果

`priority` 测试设置 5 个不同优先级的子进程，运行约 2 秒后比较累计执行计数。测试可以观察到高优先级子进程获得更多的 CPU 时间，`sched result` 会在不同运行环境中有所波动。本实验一次 QEMU 运行示例为：

```text
sched result: 1 2 3 3 4
```

符合指导书中“随时间片和环境波动，但大致符合优先级比例”的描述。

## 8 Challenge 1：非抢占式 FIFO 调度

### 8.1 实现

在 `default_sched.c` 中复用 RR 的队列操作，只把 `proc_tick` 替换为空实现：

```c
static void
FIFO_proc_tick(struct run_queue *rq, struct proc_struct *proc)
{
    (void)rq;
    (void)proc;
}

struct sched_class fifo_sched_class = {
    .name = "FIFO_scheduler",
    .init = RR_init,
    .enqueue = RR_enqueue,
    .dequeue = RR_dequeue,
    .pick_next = RR_pick_next,
    .proc_tick = FIFO_proc_tick,
};
```

FIFO 与 RR 具有相同的 `enqueue/dequeue/pick_next` 队列语义，区别在于 FIFO 不在时钟中断中触发抢占。当前进程只有主动 `yield`、阻塞或退出时，才会切换到下一个进程。

在 `sched.c` 中增加编译时选择：

```c
#if defined(LAB6_SCHED_RR)
    sched_class = &default_sched_class;
#elif defined(LAB6_SCHED_FIFO)
    sched_class = &fifo_sched_class;
#else
    sched_class = &stride_sched_class;
#endif
```

### 8.2 FIFO 测试程序

新增 `user/fifo.c`。父进程创建 3 个子进程，每个子进程打印开始信息后忙等约 300ms，再打印结束信息：

```c
unsigned int start = gettime_msec();
while (gettime_msec() - start < WORK_TIME_MS)
{
}
```

### 8.3 FIFO 与 RR 对比

FIFO 构建：

```bash
make clean
make build-fifo DEFS=-DLAB6_SCHED_FIFO
make qemu
```

输出顺序：

```text
sched class: FIFO_scheduler
fifo test start.
child 0 start.
child 0 done.
child 1 start.
child 1 done.
child 2 start.
child 2 done.
fifo pass.
```

RR 构建：

```bash
make clean
make build-fifo DEFS=-DLAB6_SCHED_RR
make qemu
```

输出顺序：

```text
sched class: RR_scheduler
fifo test start.
child 0 start.
child 1 start.
child 2 start.
child 0 done.
child 1 done.
child 2 done.
fifo pass.
```

结果说明：

- FIFO 非抢占，子进程 0 必须运行结束，子进程 1 才能开始；
- RR 在时间片耗尽后抢占当前进程，三个子进程可以交替推进；
- 对比验证了 `proc_tick` 是否是 FIFO 与 RR 的关键差异。

### 8.4 FIFO 分析

FIFO 实现简单，适合顺序批处理，但在交互式场景中响应较差。若存在长时间不主动让出 CPU 的进程，后续进程会产生明显等待，甚至出现饥饿。Challenge 2 的 CFS 调度算法未实现。

## 9 实现过程中遇到的问题和解决方法

| 问题 | 原因 | 解决方法 |
|---|---|---|
| `print_pgdir` 未定义导致链接失败 | Lab6 骨架保留了 `perm2str/get_pgtable_items`，但缺少 Sv39 页表打印函数 | 从 Lab5 回填 `print_pgdir()` |
| `init_main` 使用 `slob_nr_pages()` 编译失败 | Lab6 的 SLOB 分配器没有统计页数 | 回填 `slob_nr_pages()` 并在 alloc/free 中维护计数 |
| `make grade` 提前输出 `End of Test` | 原 `TICK_NUM=100`，DEBUG_GRADE 约 1 秒就 EOT，priority 测试尚未结束 | 将 `TICK_NUM` 调整为 1000，让 priority 先完成 |
| Stride 比较受无符号溢出影响 | 直接比较 `uint32_t` 在回绕后顺序错误 | 使用 `(int32_t)(a - b)` 进行环形比较 |
| 0 优先级可能导致除零 | `BIG_STRIDE / priority` 未检查 priority 为 0 | 入队时将 0 修正为 1，选择时再次使用安全默认值 |
| FIFO 测试输出与 RR 无明显差异 | 固定空循环时间太短，未超过时间片 | 改为基于 `gettime_msec()` 的 300ms 忙等，确保 RR 触发抢占 |
| `make qemu` 运行完成后持续打印 tick | 普通 QEMU 不定义 DEBUG_GRADE，`init_main` 在结束后保持睡眠 | 属于正常现象，使用 `make grade` 或 Ctrl-A X 退出 |

## 10 测试与验证

### 10.1 构建和运行

在 WSL Linux 环境中，确保 RISC-V 工具链加入 PATH 后执行：

```bash
make grade
```

评分脚本会：

1. 复制项目到临时目录；
2. 注入 `test_lab6.c`；
3. 分别运行 RR 调度测试和 Stride 调度测试；
4. 运行 `priority` 用户程序；
5. 检查内核初始化、内存和调度相关输出。

### 10.2 实际结果

```text
lab6 injection complete
priority:                (10.7s)
  -check result:
    -RR Scheduler:         OK
    -Stride Scheduler:     OK
  OK
  -check output:           OK
Total Score: 60/60
```

`priority` 测试中也观察到：

```text
set priority to 6
main: fork ok,now need to wait pids.
set priority to 5
set priority to 4
set priority to 3
set priority to 2
set priority to 1
main: wait pids over
all user-mode processes have quit.
init check memory pass.
```

## 11 重要知识点与 OS 原理对照

| 实验知识点 | 对应 OS 原理 | 含义、关系与差异 |
|---|---|---|
| `sched_class` 函数指针框架 | 调度策略与机制分离 | 实验将 RR/Stride/FIFO 封装为统一接口；原理中的调度器也常采用策略对象与通用调度机制分离，差异是 ucore 采用静态函数指针表。 |
| RR 时间片轮转 | 时间片/抢占式调度 | 实验通过时钟中断递减时间片并设置 `need_resched` 实现轮转；原理一致，差异是 ucore 只在单核、简单时间片下实现。 |
| Stride 与斜堆 | 比例公平调度、优先队列 | 实验用 `stride += BIG_STRIDE / priority` 和斜堆实现长期比例公平；原理中的公平调度更复杂，通常结合 CFS、虚拟运行时间、红黑树等机制。 |

## 12 本实验未覆盖的重要 OS 原理

1. **多核调度与负载均衡**：实验只有一个全局运行队列和单核上下文，未涉及每核 runqueue、锁、迁移、亲和性和负载均衡。
2. **实时调度与优先级反转**：实验没有截止时间、实时优先级、优先级继承和优先级反转处理。
3. **高级公平调度与文件/IO 调度**：实验未实现 CFS、磁盘 IO 调度、文件系统缓冲区和持久化模型，Challenge 2 的 CFS 也未实现。

## 13 实验总结

Lab6 在 Lab5 用户进程的基础上完成了处理器调度的框架化实现：

- 通过 `sched_class` 将调度策略从通用调度流程中解耦；
- 实现了时间片轮转的 RR 调度器；
- 实现了基于斜堆优先队列的 Stride 调度器；
- 增加了编译时可选的 FIFO Challenge 1 调度器；
- 通过 `alloc_proc()`、`interrupt_handler()`、`wakeup_proc()` 和 `schedule()` 把调度字段、时钟节拍、运行队列和上下文切换连成完整闭环。

实验结果表明，Stride 调度能够根据优先级分配 CPU 时间，RR 能够在进程之间按时间片轮转，FIFO 在非抢占语义下按到达顺序运行。最终 `make grade` 得分为：

```text
Total Score: 60/60
```
