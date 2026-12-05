# Lab5 用户程序实验报告

- 课程：操作系统实验
- 实验：Lab5 用户程序
- 小组成员学号：2410959、2411966、2412168
- 代码目录：`lab5_new/lab5_new`

## 1 实验目的

Lab4 已经实现了内核线程及其调度，但所有执行仍发生在 S 态。Lab5 的目标是在此基础上实现真正的用户进程，使用户程序运行在 U 态，并在需要内核服务时通过系统调用进入 S 态。具体目标包括：

1. 建立用户态与内核态之间的系统调用链路；
2. 创建并装载第一个用户进程，完成第一次 U/S 态切换；
3. 实现用户进程地址空间的复制，使 `fork` 具有独立进程语义；
4. 实现进程退出、等待、主动让出 CPU 和终止等生命周期管理；
5. 将 Lab2、Lab3、Lab4 的实现接入 Lab5，并扩展 Trap 返回路径以支持 U/S 双向切换。

## 2 实验环境与项目结构

实验目标平台为 RISC-V 64 位 ucore，运行于 QEMU 的 virt 机器，固件使用 OpenSBI。内核及用户程序使用 RISC-V GCC 交叉编译，系统通过 Makefile 将内核和用户程序一起构建成 `ucore.img`。

除 Lab5 新增的进程与系统调用代码外，本实验还依赖前序实验中的以下能力：

- `pmm.c`：物理页分配、页表操作、页复制与回收；
- `vmm.c`：`mm_struct`、`vma_struct`、用户地址检查与地址空间复制；
- `trapentry.S`：异常入口和返回；
- `sched.c`：可运行进程的选择与上下文切换；
- `kmalloc`：进程控制块、`mm_struct` 和 `vma_struct` 的动态分配。

Lab5 的主要修改集中在 `kern/process/proc.c`、`kern/syscall/syscall.c`、`kern/trap/trap.c`、`kern/trap/trapentry.S`、`kern/mm/pmm.c` 和 `kern/mm/vmm.c`。

## 3 整体逻辑线

本实验可以概括为一条从内核线程到用户进程、再通过系统调用管理进程的完整链路：

```text
kern_init
  -> pmm_init / vmm_init
  -> proc_init
       -> 创建 idleproc
       -> kernel_thread(init_main)
            -> init_main
                 -> kernel_thread(user_main)
                 -> do_wait 等待用户进程退出
                      -> user_main
                           -> kernel_execve
                                -> do_execve
                                     -> load_icode
                                -> forkrets / __trapret / sret
                                     -> 进入 U 态执行用户程序
                                          -> ecall
                                               -> trap
                                                    -> syscall
                                                         -> do_fork / do_wait /
                                                            do_exit / do_yield / do_kill
                                                         -> 返回值写回 trapframe
                                                         -> sret 返回 U 态
```

这条链路包含两个关键闭环：

1. 启动闭环：内核线程准备用户地址空间和 trapframe，再通过 Trap 返回路径第一次进入 U 态；
2. 服务闭环：用户程序通过 `ecall` 陷入内核，内核完成服务后通过 `sret` 返回用户程序。

## 4 功能模块一：用户态系统调用

### 4.1 系统调用约定

用户态库将系统调用号放入 `a0`，将最多 5 个参数放入 `a1` 至 `a5`，随后执行 `ecall`。内核从当前进程的 `current->tf` 中读取这些寄存器。

`syscall()` 根据 `a0` 查询系统调用表：

```c
uint64_t num = tf->gpr.a0;
if (num > 0 && num < NUM_SYSCALLS && syscalls[num] != NULL) {
    ret = syscalls[num]((uint64_t *)&tf->gpr.a1);
} else {
    ret = -E_INVAL;
}
tf->gpr.a0 = ret;
```

系统调用表包括：

```text
exit fork wait exec yield kill getpid putc pgdir
```

### 4.2 异常入口

`exception_handler()` 在识别到 `CAUSE_USER_ECALL` 后，先将 `sepc` 增加 4，再调用 `syscall()`：

```c
case CAUSE_USER_ECALL:
    tf->epc += 4;
    syscall();
    break;
```

这一顺序非常重要。`copy_thread()` 会复制当前 trapframe，如果进入 `syscall()` 前没有推进 `epc`，`fork` 产生的子进程恢复上下文后可能再次执行同一条 `ecall`。

对于非法指令、断点和用户态非法访存，Trap 层也进行了区分处理。用户态不可恢复异常会调用 `do_exit(-E_KILLED)`，避免异常返回后重复执行故障指令。

### 4.3 各系统调用语义

- `sys_exit`：调用 `do_exit`，进程不再返回用户态；
- `sys_fork`：以当前用户栈和 trapframe 调用 `do_fork(0, stack, tf)`；
- `sys_wait`：将用户传入的 pid 和退出码地址交给 `do_wait`；
- `sys_exec`：转发到 `do_execve`；
- `sys_yield`：调用 `do_yield` 设置重新调度标记；
- `sys_kill`：调用 `do_kill` 设置目标进程退出标志；
- `sys_getpid`：返回 `current->pid`；
- `sys_putc`：通过 `cputchar` 输出字符；
- `sys_pgdir`：打印当前页表信息。

`do_wait` 在写入用户提供的退出码地址前，会调用 `user_mem_check()` 验证地址范围、读权限和写权限。未知系统调用号返回 `-E_INVAL`。

## 5 功能模块二：创建并启动第一个用户进程

### 5.1 idleproc 与 initproc

`proc_init()` 首先通过 `alloc_proc()` 创建 `idleproc`，设置：

```text
pid = 0
state = PROC_RUNNABLE
kstack = bootstack
name = "idle"
```

然后由 `kernel_thread(init_main, ...)` 创建 `initproc`。`kernel_thread()` 手工构造 trapframe：

```text
s0 = fn
s1 = arg
epc = kernel_thread_entry
sstatus.SPP = 1
```

`kernel_thread_entry` 从 `s1` 取参数放入 `a0`，跳转执行目标函数；目标函数返回后调用 `do_exit`。

### 5.2 user_main 与用户程序选择

`init_main()` 创建 `user_main` 内核线程，并循环调用 `do_wait(0, NULL)` 回收其子进程。`user_main` 根据 `TEST` 宏选择要执行的用户程序；没有定义 `TEST` 时默认运行 `exit`。

用户程序通过如下宏获得：

```c
#define KERNEL_EXECVE(x) ({                                      \
    extern unsigned char _binary_obj___user_##x##_out_start[],   \
        _binary_obj___user_##x##_out_size[];                     \
    __KERNEL_EXECVE(#x, _binary_obj___user_##x##_out_start,      \
                    _binary_obj___user_##x##_out_size);          \
})
```

这体现了本实验“Link-in-Kernel”的加载方式：用户程序在构建阶段作为二进制目标文件链接进内核镜像，而不是在运行时从文件系统读取。

### 5.3 do_execve 与 load_icode

`do_execve()` 的主要流程为：

1. 如果当前进程已有 `mm`，先切换回内核页表；
2. 对旧 `mm` 执行引用计数减一，计数为 0 时调用 `exit_mmap`、`put_pgdir` 和 `mm_destroy`；
3. 调用 `load_icode()` 装载新程序；
4. 更新进程名称。

`load_icode()` 完成以下工作：

1. 创建新的 `mm_struct` 和页目录；
2. 校验 ELF 头和程序头，检查 `p_filesz <= p_memsz` 以及文件偏移是否越界；
3. 遍历所有 `PT_LOAD` 段，将 ELF 权限转换为 `VM_*` 和 PTE 权限；
4. 为每个虚拟页分配物理页，复制文件内容，并将 BSS 及页尾清零；
5. 在 `[USTACKTOP - USTACKSIZE, USTACKTOP)` 建立用户栈；
6. 将新 `mm` 挂到当前进程，增加引用计数并切换 `satp`；
7. 设置 trapframe 的入口地址、用户栈顶和 `sstatus`。

trapframe 的关键设置为：

```text
tf->epc = elf->e_entry
tf->gpr.sp = USTACKTOP
tf->status.SPP = 0
tf->status.SPIE = 1
```

其中 `SPP = 0` 表示 `sret` 后进入 U 态，`SPIE = 1` 表示返回用户态后开启中断。

### 5.4 第一次进入用户态

只调用 `do_execve()` 不足以进入用户态，因为执行流仍在 S 态。`kernel_execve()` 在成功装载后调用 `forkrets(current->tf)`：

```c
forkrets(current->tf);
```

`forkrets` 将栈指针设为 trapframe 地址，然后跳转到 `__trapret`。`RESTORE_ALL` 恢复寄存器后执行 `sret`，CPU 根据 trapframe 中的 `sstatus` 和 `sepc` 进入 U 态。

## 6 功能模块三：用户进程复制

### 6.1 do_fork

`do_fork()` 是进程复制的总入口，主要流程为：

1. 检查进程数是否达到 `MAX_PROCESS`；
2. `alloc_proc()` 分配 PCB；
3. 设置 `parent`；
4. `setup_kstack()` 分配内核栈；
5. `copy_mm()` 复制或共享地址空间；
6. `copy_thread()` 复制 trapframe 并设置第一次切换上下文；
7. 分配 PID，加入 PID 哈希表和进程链表；
8. `wakeup_proc()` 将子进程置为可运行；
9. 父进程返回子进程 PID，子进程的 `a0` 被设置为 0。

`copy_thread()` 将子进程 trapframe 放在内核栈顶，并设置：

```text
proc->tf->gpr.a0 = 0
proc->context.ra = forkret
proc->context.sp = proc->tf
```

因此子进程第一次被调度时从 `forkret` 开始，最终恢复自己的 trapframe 并返回用户态。

### 6.2 copy_mm

`copy_mm()` 分为三种情况：

- `oldmm == NULL`：父进程是内核线程，子进程不建立用户地址空间；
- `CLONE_VM`：共享父进程的 `mm`，仅增加引用计数；
- 普通 `fork`：创建新的 `mm`、页目录和 VMA，并复制页内容。

普通 `fork` 的失败路径按资源分配顺序逐级清理，避免页目录、VMA 和物理页泄漏。

### 6.3 dup_mmap 与 copy_range

`dup_mmap()` 按 VMA 遍历父进程地址空间：

1. 使用 `vma_create()` 创建区间和权限相同的子进程 VMA；
2. 调用 `insert_vma_struct()` 插入子进程的 VMA 链表；
3. 调用 `copy_range(..., share = 0)` 复制该区间内的页映射和页内容。

`copy_range()` 逐页处理：

- 如果父页表项无效则跳过；
- 在子进程中创建对应页表项；
- 普通复制时调用 `alloc_page()` 分配新页，使用 `memcpy` 复制整页内容，再调用 `page_insert()` 建立映射；
- 如果映射失败，释放新分配的页面；
- 支持 `share == true` 的共享路径，但当前普通 `fork` 未使用，因此本实验没有实现 COW。

## 7 功能模块四：进程退出与控制

### 7.1 do_wait

`do_wait()` 支持两类等待：

- `pid > 0`：等待指定子进程；
- `pid == 0`：等待任意子进程。

流程如下：

1. 若 `code_store` 非空，使用 `user_mem_check()` 验证用户地址；
2. 扫描进程树，判断是否存在指定子进程；
3. 若子进程已经是 `PROC_ZOMBIE`，进入回收流程；
4. 若子进程仍存活，当前进程进入 `PROC_SLEEPING`，设置 `wait_state = WT_CHILD`，调用 `schedule()`；
5. 被唤醒后重新扫描；
6. 若当前进程在等待期间被 kill，则调用 `do_exit(-E_KILLED)`；
7. 若没有可等待的子进程，返回 `-E_BAD_PROC`。

回收僵尸子进程时：

- 将退出码写入用户地址；
- 从哈希表和进程链表中移除；
- 清理父子及兄弟关系；
- 释放内核栈和进程控制块。

### 7.2 do_exit

`do_exit()` 禁止 `idleproc` 和 `initproc` 退出。其流程为：

1. 回收当前进程的用户地址空间和页表；
2. 将进程状态设为 `PROC_ZOMBIE`；
3. 保存退出码；
4. 若父进程处于 `WT_CHILD` 等待，则唤醒父进程；
5. 将自己的所有子进程转交给 `initproc`；
6. 若转交的子进程已是僵尸，则唤醒 `initproc`；
7. 调用 `schedule()` 永久让出 CPU。

当前进程的内核栈和 PCB 不能由 `do_exit()` 自己释放，因为退出代码仍在二者之上运行，必须由父进程在 `do_wait()` 中最终回收。

### 7.3 do_yield 与 do_kill

- `do_yield()` 设置 `current->need_resched = 1`，使当前进程在合适的返回路径让出 CPU；
- `do_kill(pid)` 对合法目标设置 `PF_EXITING`；
- 如果目标正在可中断等待，则调用 `wakeup_proc()` 使其尽快处理退出请求；
- 非法 pid 返回 `-E_INVAL` 或 `-E_BAD_PROC`。

定时器中断会设置 `current->need_resched = 1`，因此即使子进程在用户态执行 `while (1);`，也能被调度器抢占，父进程得以继续运行并执行 `kill`。

## 8 Trap 上下文与 U/S 双向切换

### 8.1 双栈问题

用户进程具有用户栈和内核栈。进入 Trap 后不能继续使用用户栈，否则用户程序可能破坏内核执行环境。因此 `trapentry.S` 使用 `sscratch` 辅助切换：

- 从 U 态陷入时，`sscratch` 保存该进程的内核栈顶；
- 从 S 态陷入时，`sscratch` 为 0；
- `csrrw sp, sscratch, sp` 完成用户栈与内核栈的交换；
- 若交换后 `sp == 0`，说明来自内核态，需要从 `sscratch` 恢复原内核栈；
- 用户栈指针最终被保存到 trapframe 的 `sp` 字段。

### 8.2 RESTORE_ALL

返回时根据保存的 `sstatus.SPP` 判断目标特权级：

- `SPP = 1`：返回内核态，不修改 `sscratch`；
- `SPP = 0`：返回用户态，将内核栈顶写回 `sscratch`，供下一次用户态陷入使用；
- 最后恢复 `x2/sp` 并执行 `sret`。

当前实现已经在 Lab3 纯内核返回路径的基础上扩展为支持 U/S 双向切换。

## 9 练习 Spec 与 Prompt

说明：以下内容是根据实验要求整理的规范化 spec 和 prompt，不是逐字记录的历史对话。Spec 描述功能边界和验收条件，Prompt 是根据 Spec 输入给 AI 的实现请求。

### 9.1 功能模块一：系统调用

**Spec**

- 实现 `exception_handler`、`syscall` 和全部 `sys_*` 函数；
- 使用 `a0` 传调用号，`a1` 至 `a5` 传参数；
- 用户态 `ecall` 返回前必须推进 `sepc`；
- 非法调用号必须返回 `-E_INVAL`；
- 用户指针必须检查地址合法性；
- 返回值写回 trapframe 的 `a0`。

**Prompt**

> 在 RISC-V ucore Lab5 中补全用户态系统调用链路。请在 `kern/trap/trap.c` 中处理 `CAUSE_USER_ECALL`，先将 `sepc` 增加 4，再调用 `syscall()`；在 `kern/syscall/syscall.c` 中根据 `current->tf->gpr.a0` 查表分发，参数从 `a1` 开始连续传入，返回值写回 `a0`，越界或空表项返回 `-E_INVAL`。实现 exit、fork、wait、exec、yield、kill、getpid、putc、pgdir 的 `sys_*` 包装，禁止直接信任用户指针。请保持已有接口不变，并说明 fork 时 sepc 前移的必要性。

### 9.2 功能模块二：第一个用户进程

**Spec**

- 创建 `idleproc`、`initproc` 和 `user_main`；
- 从内核镜像中取得用户程序二进制；
- 回收旧地址空间并解析 ELF；
- 建立用户代码、数据、BSS 和栈映射；
- 正确设置 trapframe，并通过 `forkrets -> __trapret -> sret` 进入 U 态；
- `init_main` 最终等待并回收用户进程。

**Prompt**

> 请在 ucore Lab5 中实现第一个用户进程的启动路径。保持 `proc_init` 创建 idleproc/initproc 的结构，补全 `kernel_thread`、`init_main`、`user_main`、`kernel_execve`、`do_execve` 和 `load_icode`。`load_icode` 需要解析 ELF 的 `PT_LOAD` 段，检查边界，复制文件内容，清零 BSS，建立用户栈，并把 trapframe 的 `epc`、`sp` 和 `sstatus.SPP/SPIE` 设置正确。`kernel_execve` 不能只调用 `do_execve`，必须通过 `forkrets` 复用 Trap 返回路径进入用户态。请处理 mm 引用计数和失败路径的资源回收。

### 9.3 功能模块三：fork 与地址空间复制

**Spec**

- 普通 fork 创建独立地址空间；
- 内核线程不复制用户地址空间；
- `CLONE_VM` 共享 mm 并增加引用计数；
- VMA 区间、权限和页内容都正确复制；
- 任一分配失败都不能泄漏页表或物理页；
- 父进程得到子进程 pid，子进程得到 0。

**Prompt**

> 请补全 `do_fork`、`copy_mm`、`dup_mmap` 和 `copy_range`。`do_fork` 按 PCB、内核栈、地址空间、trapframe、PID、哈希表和进程链表的顺序建立子进程，失败时逆序清理。`copy_mm` 区分 oldmm 为空、CLONE_VM 和普通 fork 三条路径。`dup_mmap` 按 VMA 复制区间与权限，`copy_range` 逐页分配新物理页、复制内容并建立子页表映射；当 `page_insert` 失败时释放新页。确保子进程的 `a0` 为 0，并说明为什么不能只复制 VMA 而不复制实际页面。

### 9.4 功能模块四：退出、等待和控制

**Spec**

- `do_exit` 回收用户地址空间、进入僵尸态、唤醒父进程并转交子进程；
- `do_wait` 可等待指定或任意子进程，并回收僵尸资源；
- `do_yield` 设置重新调度标记；
- `do_kill` 设置 `PF_EXITING` 并唤醒可中断等待者；
- `idleproc` 和 `initproc` 不得退出。

**Prompt**

> 请实现 ucore Lab5 的 `do_exit`、`do_wait`、`do_yield` 和 `do_kill`。`do_exit` 先释放用户 mm，再设置 PROC_ZOMBIE 和退出码，唤醒 WT_CHILD 父进程，把自己的子进程转交 initproc，最后 schedule；不要释放当前内核栈和 PCB。`do_wait` 要检查用户退出码地址，遍历子进程，必要时睡眠等待，并在找到僵尸后解除哈希和进程树链接、释放内核栈和 PCB。`do_kill` 只设置退出标志，不能直接破坏目标上下文。请说明退出和等待为什么必须配套实现。

### 9.5 Trap 入口扩展

**Spec**

- `SAVE_ALL` 同时支持从 U 态和 S 态进入；
- `RESTORE_ALL` 根据 SPP 返回 U 态或 S 态；
- 正确保存和恢复用户栈、内核栈以及 `sscratch`；
- 保持 `forkrets` 可用于新进程第一次进入用户态。

**Prompt**

> 请修改 ucore 的 RISC-V `trapentry.S`，使上下文保存和恢复支持用户态与内核态双向切换。进入 Trap 时用 sscratch 交换并识别当前栈，从用户态陷入时保存用户 sp 并切换到内核栈；返回时根据 sstatus.SPP 判断目标态，返回用户态前把内核栈顶写回 sscratch，最后恢复所有寄存器和 sp 并执行 sret。请逐项解释 csrrw、SPP 分支和 forkrets 的作用。

## 10 实现过程中遇到的主要问题与解决方法

| 问题 | 原因 | 解决方法 |
|---|---|---|
| fork 后子进程反复执行同一条 ecall | 复制 trapframe 时 `sepc` 仍指向 ecall | 在进入 `syscall()` 前执行 `tf->epc += 4` |
| 只调用 `do_execve` 后没有进入用户态 | 仅完成地址空间装载，CPU 仍在 S 态 | 调用 `forkrets(current->tf)` 进入 `__trapret` 并执行 `sret` |
| 用户态发生非法访存后反复触发异常 | Trap 返回后仍执行同一故障指令 | 用户态不可恢复异常调用 `do_exit(-E_KILLED)` |
| 进程退出后内存检查不通过 | 页表、用户页或 mm 引用计数未正确释放 | 统一在 `do_exit` 中回收 mm，在 `do_wait` 中回收 PCB 和内核栈；`load_icode` 增加 mm 引用计数 |
| 死循环用户进程阻止父进程执行 | 没有及时产生调度请求 | 定时器中断设置 `need_resched`，Trap 返回路径调用 `schedule()` |
| 多 VMA 情况下页表释放不完整 | 遍历提前被 end 截断，可能漏掉同一 1GB 区域的其他 VMA | `exit_range` 遍历完整页目录区域，仅释放已空的页表 |
| forktest 后内存统计出现偏差 | SLOB 保留已分配 arena 页，不一定立即归还页分配器 | 内存检查同时比较空闲页和 SLOB 页增长量 |


## 11 重要知识点与 OS 原理对照

| 实验知识点 | 对应 OS 原理 | 含义、关系与差异 |
|---|---|---|
| 用户态/内核态切换与系统调用 | 特权级、异常与系统调用机制 | 实验通过 `ecall -> trap -> syscall -> sret` 实现用户请求内核服务；原理相同，差异是实验采用固定寄存器传参和精简系统调用表。 |
| `fork` 与地址空间复制 | 进程创建、地址空间隔离 | 实验通过 `do_fork -> copy_mm -> dup_mmap -> copy_range` 复制 PCB、页表和用户页；原理一致，差异是实验采用全量页复制，未实现 COW。 |
| 进程退出、等待与僵尸回收 | 进程生命周期管理 | 实验用 `do_exit/do_wait` 完成僵尸态、父进程唤醒、孤儿子进程转交和资源回收；原理相同，差异是实验简化为进程树管理，没有信号和会话机制。 |

## 12 本实验未覆盖的重要 OS 知识点

1. **文件系统与持久化 I/O**：实验用户程序直接链接进内核镜像，没有文件系统、磁盘文件和 VFS。
2. **并发同步与多核调度**：实验主要是单核进程切换，缺少互斥锁、信号量、死锁和多核一致性内容。
3. **按需分页与页面置换**：实验主要一次性建立映射并复制页面，未覆盖缺页按需加载、COW、页面回收和 Swap。

## 14 Challenge 讨论



### 14.1 用户程序何时被加载

本实验中的用户程序在构建阶段通过 `--format=binary` 链接进内核镜像，启动时随内核一起进入物理内存。`kernel_execve` 或 `load_icode` 执行时，再把对应二进制复制到新建的用户虚拟地址空间并建立页表。

普通操作系统通常在进程执行 `exec` 时从磁盘文件系统读取 ELF，再按需建立映射。ucore 采用 Link-in-Kernel 的原因是实验尚未实现文件系统，这样可以简化加载流程，使实验重点集中在进程、地址空间和系统调用上。


