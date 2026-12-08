<!--
Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
SPDX-License-Identifier: Apache-2.0
-->

# Zephyr 4.5 原生 C11 线程与信号补丁审阅

本文按 Chris Friedt 提供的分组和顺序审阅 47 个补丁文件。原文固定在
`cfriedt/posix-next` 的 `6d4155ad169f73c387eb494c0c36020499e9f2b0`，
该快照的 west manifest 使用 Zephyr `v4.5.0`。本地集成基于 4.5 维护分支上的
`703cc753df4e`，引入这些补丁的提交为 `bfa083d2d62`。每项末尾列出 Chris 邮件
给出的源提交及对应的补丁原文。邮件把 Arm64 用户态接入与 ARM 合在一项，固定
快照中的独立 Arm64 文件在附录说明。 [补丁清单][manifest] · [west manifest][west] · [Chris 的 RFC][rfc]

## C11 如何接到 Zephyr

```mermaid
flowchart TD
    cpp["应用和 libc++"] --> c11["C11 threads.h"]
    c11 --> create["thrd_create → sys_thread → Zephyr 线程与栈池"]
    c11 --> sync["mtx / cnd / call_once → sys_mutex / sys_condvar / futex"]
    create --> exit["入口函数返回或 thrd_exit → k_thread_exit"]
    exit --> tss["在退出线程中运行 TSS 析构函数"]
    tss --> retire["线程停止并离开栈后，按 join 或 detach 回收"]
    signal["可选的内核 signal"] --> wait["可中断的等待与系统调用返回入口"]
    signal --> user["架构层用户态 signal trampoline 与异常转换"]
```

TSS 是通过 key 保存的每线程数据。多个线程可以用同一个 key，各自保存一个
指针。正常退出时，内核取出该线程注册的值并调用析构函数。后续回收的是线程
控制块和栈。把两步分开，析构函数才能继续在退出线程自己的上下文里运行。

## 第 0 组 · 通用基础和修复

### 01 `gen-syscalls-va-list-by-reference.patch`

让可变参数列表安全地跨过用户态系统调用边界。x86-64 和 Arm64 等 ABI 的
`va_list` 可能是数组或结构体，宽度超过一个寄存器。生成的用户态 wrapper
用 `va_copy()` 在调用方栈上建立副本，把地址作为一个机器字传给内核。
系统调用的封送函数验证这段内存可读，再用自己的 `va_copy()` 创建本地副本。
两侧各自调用 `va_end()`。适合单独审阅，涉及的是通用 syscall ABI。

源提交 `dd5a8d6409` · [补丁原文][patch-01]

### 02 `kernel-userspace-dynamic-thread-index-leak.patch`

把动态线程对象的权限索引还给位图。Zephyr userspace 为线程分配一个索引，
内核对象的权限位图通过这个索引记录授权。原路径在显式释放对象时归还索引，
对象因最后一个权限引用消失而自动回收时缺少这一步。补丁把置回空闲位的动作
提成 `thread_idx_map_set()`，让持有 `lists_lock` 的自动回收路径直接调用，
避免重入同一把锁。后续分配该索引时会清掉旧权限。配套测试反复分配和释放
对象、检查索引位图，也区分索引用尽和测试堆不足。 [上游修复讨论][index-pr]

源提交 `b8ceb15ce1` · [补丁原文][patch-02]

### 03 `ring-buffer-static.patch`

允许把环形缓冲区描述符也声明为文件内的静态符号。
`RING_BUF_DECLARE_COMMON()` 复用长度检查、`__noinit` 缓冲区和初始化器，
原宏沿用原有可见性，新宏 `RING_BUF_DECLARE_STATIC()` 给描述符加 `static`。
第 14 项用它声明 signal 子系统私有的 FIFO，队列算法沿用 ring buffer。

源提交 `9bcfc6acf4` · [补丁原文][patch-03]

### 04 `arm-cortex-m-decouple-exception-from-switch.patch`

缩小 Cortex-M 异常头文件的依赖范围。异常和 IRQ 优先级常量移到 `cpu.h`，
低层内联代码可以直接包含它。启用 `CONFIG_USE_SWITCH` 时的
`z_arm_exc_exit()` 移到 `arm-m-switch.h`，由异常和 IRQ wrapper 文件显式引用。
退出函数仍调用原来的 `arm_m_exc_tail()`，优先级计算也沿用原公式。
这为引入架构异常相关声明留下空间，无需从通用头文件连带引入线程切换实现。

源提交 `82c92feeed` · [补丁原文][patch-04]

### 05 `kernel-futex-wait-expected-atomic-val.patch`

把 `k_futex_wait()` 的 expected 参数从 `int` 改成与 futex 原子值同宽的类型。
syscall 声明使用 `atomic_t`，实现和用户态校验入口使用 `atomic_val_t`，
直接比较 expected 与当前的 `futex->val`。这样 64 位平台上 expected 的高位
能完整参与比较，第 41 项把线程指针编码进 futex 状态时会用到它。固定快照以
4.5 为基线时需要这个补丁，应用到已包含同一修复的基线时应跳过。 [上游变更][futex-pr]

源提交 `f61ddf9d5a` · [补丁原文][patch-05]

### 06 `k-mutex-nonrecursive.patch`

给内核 `k_mutex` 增加普通锁、递归锁和错误检查锁三种语义。新增
`k_mutex_init_ext()` 与 `K_MUTEX_DEFINE_EXT()`，把类型写入选项位。
同一线程持锁时，只有递归类型会再次获得并累加持有次数。错误检查类型
在可阻塞的重复加锁路径返回 `-EDEADLK`，普通类型沿用等待及超时路径。
旧初始化接口保留原有递归默认值。C11 当前走第 42 项的 `sys_mutex`，
两层共用类型定义，启用优先级继承时也会用到内核 `k_mutex`。

源提交 `e053ed780b` · [补丁原文][patch-06]

### 07 `timespec-to-timepoint.patch`

把绝对 `timespec` 截止时间转换成内核能用的时间表示。通用
`timespec_abs_to_timepoint()` 按所选时钟计算剩余时间，再生成 `k_timepoint_t`。
随后可用 `sys_timepoint_timeout()` 在每次等待前计算剩余时长。
`timespec_abs_to_timeout()` 则直接生成绝对 kernel timeout，单调时钟直接换算
为 uptime tick，实时时钟先按当前偏移折算到同一基准。实时时钟后来被调校时，
已有的绝对 timeout 仍使用转换时的偏移。条件变量和 C11 定时互斥锁用到了这里的
转换基础。

源提交 `1916e7b3f5` · [补丁原文][patch-07]

### 08 `k-condvar-clockwait.patch`

让内核条件变量接受绝对 `timespec`。`k_condvar_init_ext()` 设置时钟选项，
`k_condvar_timedwait()` 使用对象的选项，`k_condvar_clockwait()` 允许调用者
明确指定 REALTIME 或 MONOTONIC。实现检查时钟和时间参数，将绝对时间转成
剩余等待时长，再复用 `k_condvar_wait()` 的释放互斥锁、入队等待和重新加锁
流程，并转换超时返回码。放在用户态 syscall 中时，还要验证两个内核对象的权限
和 `timespec` 指针。

按当前源码，`k_condvar_init_ext()` 写入选项后调用的基础初始化会把选项
重置为 REALTIME，导致这条初始化路径丢弃调用者指定的 MONOTONIC。
直接传时钟的 clockwait 路径仍使用传入值。第 09 项修正等待时的相对时长转换。

源提交 `c25b6d54de` · [补丁原文][patch-08]

### 09 `k-condvar-clockwait-absolute-timeout.patch`

让第 08 项从计算相对时长改为直接提交绝对截止 tick。以前算完剩余时长后，
线程可能被抢占，恢复时再睡那段时长就拖过了原截止点。现在
`timespec_abs_to_timeout()` 一次转换后把绝对 timeout 传给内核等待队列，
并让选项依赖 64 位 timeout。无效 `timespec` 统一返回 `-EINVAL`，
超时返回 `-ETIMEDOUT`。等待中的 REALTIME 调校仍有第 07 项所述限制。

源提交 `d2c632ff1e` · [补丁原文][patch-09]

### 10 `sys-timepoint-user-callable.patch`

让使用绝对截止点的代码可以在用户态计算和查询剩余时间。
`sys_timepoint_calc()` 和 `sys_timepoint_timeout()` 的运算移到头文件，
读取当前 tick 时通过新增的 `sys_clock_ticks()` syscall，内核从时钟实现取值。
`K_FOREVER` 和 `K_NO_WAIT` 仍用各自的特殊表示，普通截止点按当前 tick
计算剩余时间。这让同一个超时循环可在 supervisor 和 userspace 使用。

源提交 `5839867b89` · [补丁原文][patch-10]

### 11 `k-obj-map-size.patch`

为 MMU 平台增加通过匿名页映射分配线程栈内核对象的路径。
`k_object_map_size()` 在这个补丁里只接受栈对象，按页对齐并加
`K_MEM_MAP_LOCK`，避免正在使用的栈发生缺页。对象带 `K_OBJ_FLAG_MAP`，
释放时使用 `k_mem_unmap()`。原补丁也让 Arm64 私有页表从实际的物理页映射
线程栈，处理虚拟地址与物理地址不同、物理页不连续的情况。4.5 维护分支的
`private_map()` 已能根据现有内核映射完成这一步，集成保留了维护分支的实现。
第 44 项的 MMU 动态栈分配使用这条路径。

源提交 `506521bb13` · [补丁原文][patch-11]

### 12 `kernel-k-thread-stack-alloc-flags-uint32.patch`

把 `k_thread_stack_alloc()` 及其池内分配、堆分配、syscall 校验和禁用构建
的实现统一成 `uint32_t flags`。线程栈的选项因此与第 44、45 项接入的新池接口
使用同样的无符号位掩码。这个补丁把类型从头到尾统一，分配策略由后续补丁处理。

源提交 `9bf1eea603` · [补丁原文][patch-12]

### 13 `elastipool.patch`

提供带静态保底和动态上限的固定大小对象池。`min_obj` 个槽由静态存储提供，
空闲状态由位图跟踪。池可以继续通过堆分配扩张到 `max_obj`，用哈希表记录动态
块，释放时据来源归还位图槽或释放堆对象。`min_obj = 0` 可用纯动态模式，
两个值相等可用纯静态模式。动态路径仍受堆容量限制。
库支持分配、释放、检查归属及自定义分配器，并带有独立测试。第 42 项用它管理
优先级继承锁的后端对象，第 44 项分别用它管理线程控制块和栈。

源提交 `bb3e4117d6` · [补丁原文][patch-13]

## 第 1 组 · 通用信号机制

这一组提供信号投递、处理函数、被信号打断的等待和恢复能力。只启用静态 C11
线程和同步时，可以关闭 `CONFIG_SIGNAL`。开启 userspace 的信号功能还需要
对应架构的入口和返回代码。

### 14 `k-signal.patch`

引入由 `CONFIG_SIGNAL` 控制的 `k_sig_*` API，包括处理方式注册、信号掩码、
排队、查询和等待。线程保存自己的掩码、待投递计数以及当前处理上下文，
内核用有界队列保存待投递信号和附带信息。第 03 项的静态 ring buffer
保存队列项的索引。投递时，内核判断目标线程是否屏蔽该信号，再由等待入口或
系统调用返回 hook 取得可投递的信号。内核线程可以调用处理函数。
用户线程要通过 trampoline 回到用户态，再调用应用处理函数并恢复被打断的上下文。
这里同时引入通用返回 hook 和相应架构接口，后续信号、取消及 syscall 生成逻辑
会引用它们。

源提交 `82c92feeed` · [补丁原文][patch-14]

### 15 `k-signal-ucontext.patch`

给处理函数的第三个参数传入有明确定义的 `k_sig_ucontext`。trampoline 在
处理函数栈上构造该对象，保存信号投递前的掩码。handler 返回后，
`k_sig_return(&uc)` 使用它恢复掩码，并在用户态路径清除不能屏蔽的信号位。
这个结构当前只公开信号掩码。原始寄存器由架构层另外保存和恢复。
测试覆盖 handler 读写掩码及回到原上下文后的行为。

源提交 `ba75ad17c9` · [补丁原文][patch-15]

### 16 `k-signal-fault.patch`

建立把用户态同步故障交给信号机制的通用入口。架构代码识别故障类型后，
调用 `z_sig_fault()`，提交信号号、原因码和故障地址。内核检查线程和当前
处理状态，将故障标记为可交付给 handler 或必须执行默认终止；架构随后将返回
地址指向 `z_sig_fault_entry()`。故障入口通过 syscall 进入返回 hook。
若 handler 返回，通用故障路径执行终止，避免继续跑故障指令。保留线程或
无法安全投递的情形可返回给架构原有 fatal 路径。依赖 `SIGNAL_FAULT` 和
架构能力位，对应第 22、25、27、31 项。

源提交 `4a564e275a` · [补丁原文][patch-16]

### 17 `k-signal-interruptible-wait.patch`

使显式选择可中断的阻塞等待在收到可投递信号时返回 `EINTR`。
`z_sig_pend_begin()` 标注本次等待可中断、记录已投递计数，并先检查是否已有
信号。发送端在目标未屏蔽该信号时通知调度器，调度器解除正在进行的等待，
或记录刚好发生在挂起之前的中断。`z_sig_pend_end()` 收尾并结合计数判断是否
被打断，覆盖信号早于入队和晚于入队两种情况。接入点包括睡眠、poll、
eventfd 及部分网络等待，测试专门覆盖信号和入队竞争。

源提交 `0f3991e593` · [补丁原文][patch-17]

### 18 `k-signal-restart.patch`

给第 17 项增加 `K_SIG_SA_RESTART`。每个受支持的调用保存原截止点，按
handler 标志和对应 Kconfig 决定 handler 返回后是继续等待还是返回 `EINTR`。
内核调用可以在本次函数中继续等待。用户态调用通过返回 hook 和
`arch_sig_restart()` 重新进入 syscall，继续使用原截止点，防止每次信号都
重新给一整段超时。nanosleep 还可用 `SYS_TIMER_NO_RESTART` 要求被打断时
直接返回。第 23、26、28、32 项实现各架构的重启入口。

源提交 `3780528d22` · [补丁原文][patch-18]

### 19 `sys-sem-take-interruptible.patch`

给系统信号量增加显式可中断的 `sys_sem_take_interruptible()`，也增加
可中断的 futex wait。在内核信号量和 userspace futex 两条实现路径里，复用
第 17 项的等待标记和第 18 项的重启判断。普通 `sys_sem_take()` 保持原接口。
关闭 signal 时，可中断版本退化为普通 take。开启时，无限等待和定时等待的
重启策略由等待类型及 `CONFIG_SYS_SEM_TAKE_RESTART` 决定，重启保留原截止点。

源提交 `95f781dc7d` · [补丁原文][patch-19]

### 20 `libc-signal-restart.patch`

让 ISO C `signal()` 安装的普通处理函数带上 `K_SIG_SA_RESTART`，默认处理和
忽略标志不添加该位。这样，捕获信号之后，允许重启的等待可以按照第 18 项继续。
这个改动实际打在第 47 项新增的 libc 包装函数上，重放时须保证该文件中的
ISO C 实现已经接入。

源提交 `19bd17bc4c` · [补丁原文][patch-20]

## 第 1 组 · 架构接入

每个架构都要解决三件事。把用户线程引向 trampoline，识别可以转换成信号的
用户态异常，以及在允许重启时恢复原 syscall 的参数和入口。

### 21 `user-signals-x86.patch`

为 IA-32 和 x86-64 接入用户态信号处理。`arch_sig_pre()` 保存用户
返回帧和栈上的恢复信息，将 `EIP` 或 `RIP` 改到用户态 trampoline。
处理函数通过 `k_sig_return()` 交回控制权后，`arch_sig_post()` 和返回汇编
一起恢复原 PC、SP、标志及相关寄存器，包括 trampoline 调用链可能覆盖的
callee-saved 寄存器。这里解决异步信号的进出场，异常分类由下一项处理。

源提交 `a20f821e8e` · [补丁原文][patch-21]

### 22 `k-signal-fault-x86.patch`

让 x86 的 fatal 路径先判断异常来自哪一级特权，再按异常向量生成信号。
例如除法和浮点异常映射到 `SIGFPE`，断点映射到 `SIGTRAP`，
页错误按错误码区分地址不存在与权限错误。通用故障入口接收信号号、原因和地址，
成功接管时把异常帧的 `EIP/RIP` 指向 `z_sig_fault_entry()`。补丁也配置
IA-32 的浮点异常条件并增设测试，使实际异常能够走到分类和投递路径。

源提交 `899aa28989` · [补丁原文][patch-22]

### 23 `k-signal-restart-x86.patch`

实现 x86 的 `arch_sig_restart()`。恢复原系统调用入口所需的编号或寄存器，
把保存的 `EIP/RIP` 向前移动两个字节，回到触发系统调用的指令。x86-64 的
异常帧和汇编显式保留 syscall 编号供重启使用。需要第 18 项的重启状态机和
第 21 项的上下文保存路径。

源提交 `97daa87dee` · [补丁原文][patch-23]

### 24 `user-signals-arm.patch`

给支持该功能的 Cortex-M 配置提供用户态信号入口。ARM 的 SVC/用户态
返回汇编和 `arch_sig_pre()` 保存线程的返回状态，把异常帧里的 `PC` 引向
trampoline。处理结束时恢复原 `PC`、栈指针和寄存器，包含需要越过 handler
调用链恢复的寄存器。邮件在这一项也列了 Arm64 关联提交。固定快照中 Arm64
接入是同主题的独立补丁，有自己的异常帧和寄存器保存逻辑，见附录。

源提交 `c99fb4071f`、`6b8f621241` · [补丁原文][patch-24]

### 25 `k-signal-fault-arm.patch`

在 Cortex-M fatal 处理里识别来自非特权线程且可接管的异常。
根据 MemManage、BusFault、UsageFault 等状态生成 `SIGSEGV`、`SIGBUS`、
`SIGILL` 或 `SIGFPE`，也识别升级成 HardFault 的用户态 `BKPT` 并生成
`SIGTRAP`。成功记录故障后，修改异常帧使线程进入第 16 项的故障入口。
对嵌套异常及不满足安全接管条件的帧沿用原有的 fatal 处理。

源提交 `7b9a4ed6e5` · [补丁原文][patch-25]

### 26 `k-signal-restart-arm.patch`

Cortex-M 通过内核 syscall 分发路径重启。入口先保存原来的 `r0–r3`；
`arch_sig_restart()` 给该线程设置重新分发标记。返回汇编看到标记后
清掉它、恢复参数，再次进入原 syscall 分发。这样在 handler 调用和原调用
返回值都可能覆盖参数寄存器的情况下，仍能按原参数继续。依赖第 18、24 项。

源提交 `a836166fa9` · [补丁原文][patch-26]

### 27 `k-signal-fault-arm64.patch`

把 Arm64 的 EL0 同步异常转换成信号。用 `ESR` 的异常类别和原因区分
指令或数据访问故障、对齐错误、非法指令、浮点异常和断点，故障地址从
`FAR` 或保存的 `ELR` 得到。通用层接受后，将 `ELR` 重定向到用户态故障入口，
同时清除保存状态里不适用于这次重定向的分支类型位。依赖附录中的
Arm64 用户态 trampoline 及第 16 项。

源提交 `6702dc7fac` · [补丁原文][patch-27]

### 28 `k-signal-restart-arm64.patch`

Arm64 在 syscall 入口保存可能被返回值覆盖的原 `x0`，信号上下文也保存
syscall 编号相关的 `x8`。重启时还原参数，把 `ELR` 回退四字节，
使用户线程重新执行 `SVC`。和第 27 项共用 Arm64 接入，但解决的是
已进入的 syscall 如何重试。

源提交 `940997cff9` · [补丁原文][patch-28]

### 29 `riscv-user-ebreak-is-a-fault.patch`

区分 RISC-V S-mode 内核的内部异常入口与 U-mode 执行的 `EBREAK`。
两种情况可能有相同的 trap 原因，汇编增加对前一特权级的检查，只让
supervisor 来源进入旧的内核异常入口。用户来源进入 CPU 故障路径。
内存保护测试确认这一边界，第 31 项才能把用户断点进一步翻译成 `SIGTRAP`。

源提交 `797f4e8754` · [补丁原文][patch-29]

### 30 `user-signals-riscv.patch`

把 RISC-V 用户态返回路径接入通用 signal hook。槽位保存被打断线程的
异常返回 PC、SP、状态和寄存器，先把返回 PC 改向 trampoline，再由
`k_sig_return()` 恢复原始 trap frame。汇编同步保存 handler 调用链会覆盖的
callee-saved 寄存器。4.5 上的架构接入还依赖固定快照中 RISC-V 的
MMU、映射切换和 S-mode 配套补丁，见附录。

源提交 `0b3e6205b3` · [补丁原文][patch-30]

### 31 `k-signal-fault-riscv.patch`

在 RISC-V fatal 路径从异常帧检查原特权级与 trap 原因。
对 U-mode 的缺页或访问故障、地址未对齐、非法指令和断点，分别提供相应的
信号和故障信息。通用层接受后修改返回 PC，让线程运行故障入口。
配套用例覆盖非法指令和断点，依赖第 16、29、30 项。

源提交 `073943476d` · [补丁原文][patch-31]

### 32 `k-signal-restart-riscv.patch`

在 trap 入口保存原 `a0`，避免 syscall 返回值覆盖第一个参数。
`arch_sig_restart()` 把它恢复进异常帧，并将保存的 PC 回退四字节，
重新执行 `ECALL`。依赖第 18 项的 restart 决策及第 30 项的
trap frame 保存和恢复。

源提交 `9063f946a0` · [补丁原文][patch-32]

## 第 2 组 · 线程生命周期

### 33 `k-thread-result.patch`

让内核线程能把退出结果交给等待者。启用 `CONFIG_THREAD_RESULT` 后，
线程基类包含一个初始化为 NULL 的原子结果值。当前线程用
`k_thread_result_set()` 写入，等待方用 `k_thread_rejoin()` 在 join 成功后
读取。原来的 `k_thread_join()` 复用同一等待路径并省略结果。
后续 C11 包装层把入口函数的 `int` 结果传进去，取回时再转成 `int`。

源提交 `f09a911bd0` · [补丁原文][patch-33]

### 34 `k-thread-cancel.patch`

加入可协作的线程取消，同时引入正常退出入口 `k_thread_exit()`。
`k_thread_cancel()` 先设置目标线程的 pending 状态。延期取消在目标触及
取消点时执行，异步取消可经返回 hook 转交给目标线程处理，用户线程的退出清理
仍在自己的用户态上下文运行。真正执行取消时才写入 `K_THREAD_CANCELLED`，
然后进入共同的 teardown。正常退出则设置应用返回值并进入同一 teardown。
正常退出由 `THREAD_RESULT` 编译，取消由 `THREAD_CANCEL` 控制。
原补丁也改了 signal 头文件和返回 hook，这就是关掉配置可运行、
直接少拿 signal 补丁却会冲突的一个原因。

源提交 `b6ee6131e7` · [补丁原文][patch-34]

### 35 `k-thread-cleanup.patch`

为取消路径提供显式注册的清理函数。push 把例程、参数和链表节点写进
调用者提供的存储，挂到当前线程的链表。pop 取出最近注册的项，调用者可决定
是否立即执行。启用 `THREAD_CLEANUP` 后，teardown 按后进先出的顺序处理剩余项，
适合释放上锁后登记的资源。该选项依赖 `THREAD_CANCEL`。
这类 push/pop 清理与第 36 项的 key 析构分别维护，C11 的 TSS 不要求开启它。

源提交 `ffec12cb34` · [补丁原文][patch-35]

### 36 `k-tss.patch`

提供内核版 thread-specific storage。创建 key 时登记可选析构函数，
线程用 `k_thread_setspecific()` 给该 key 存自己的值。每条数据同时挂到
线程的条目链表和 key 的引用链表，因此既能在退出时遍历某个线程，
也能在删除 key 时撤销所有线程对它的关联。删除 key 时直接移除关联。
正常退出时，teardown 先取出存值再调用非空值的析构函数，允许析构函数
重新存值。按配置的轮数反复清理，默认四轮，最后丢弃剩余条目。
这是 `tss_*` 的实现基础。编译器为 C++ `thread_local` 生成的析构注册
仍由 C++ ABI 处理，库复用 TSS 时还要满足 C++ 规定的退出顺序。

源提交 `bdc332363b` · [补丁原文][patch-36]

### 37 `k-thread-detach.patch`

在线程选项里加入 `K_DETACHED`。`k_thread_detach()` 在调度锁保护下
设置该位，`k_thread_rejoin()` 检查该位并拒绝等待 detached 线程。
detach 之后线程继续执行，池中资源由第 44 项在退出并离开其运行栈后回收。
对于 joinable 的池内线程，则由成功 join 的路径取得结果并完成回收。
这把 C11 的 detach 语义接到了同一套线程生命周期。

源提交 `5c9f3575aa` · [补丁原文][patch-37]

## 第 3 组 · futex 和同步基础

### 38 `kernel-futex-waited-address-in-swap-data.patch`

在线程进入 futex 等待队列前，把本次等待的 futex 地址存入
`thread->base.swap_data`。多个 futex 地址可能落到同一等待队列，
唤醒时按该地址检查，只处理目标 futex 的等待者。它复用了调度器已有的
等待数据字段，也是第 39 项按 futex 对象统计唤醒的基础。

源提交 `3191836685` · [补丁原文][patch-38]

### 39 `sys-sem-track-blocked-waiters.patch`

记录等在同一个 futex 上的阻塞线程数，并提供 `sys_sem_has_waiters()`。
futex 路径在挂起时增加原子计数，正常唤醒时由唤醒端减计数，超时等未正常
唤醒的路径由等待端减计数。无 userspace 的普通内核信号量实现则检查自身等待队列。
这使调用方能获得当前是否有等待者的快照。第 42、43 项复用带等待计数的
futex 布局，第 43 项用计数判断是否需要唤醒。

源提交 `0c819d9275` · [补丁原文][patch-39]

### 40 `kernel-futex-without-userspace.patch`

让 futex 成为内核态也能构建的同步原语。把 `futex.c` 放进通用多线程构建，
公开声明可用于关闭 `USERSPACE` 的配置，并仅在开启 userspace 时生成用户态验证
和封送入口。可伸缩等待队列所需的临时唤醒链仍按等待队列配置提供。
因此静态 C11 可以使用后面的 futex 锁、条件变量和 once，部署时可以保持 kernel mode。

源提交 `1c5d51d869` · [补丁原文][patch-40]

### 41 `sys-mutex-based-on-k-futex.patch`

为 `sys_mutex` 加入 futex 后端。原先的 `k_mutex` 后端保留为可选项。
futex 后端把持有者线程地址及一个等待标志编码到原子值里，无争用时通过 CAS
直接获取，重复获取由递归计数记录。有争用时才按状态值进入 futex 等待，
解锁看等待标志决定是否唤醒一个线程。第 05 项保证地址编码在 64 位上
不会被截断。新增用例验证等待、超时和唤醒；第 42 项接着调整状态表示并扩展锁类型。

源提交 `f61ddf9d5a` · [补丁原文][patch-41]

### 42 `sys-mutex-options-and-prio-inherit.patch`

将 `sys_mutex` 扩展为普通、递归和错误检查锁，并加入可选优先级继承。
普通 futex 路径用未锁、已锁、有竞争三个原子状态，无争用时直接 CAS。
递归和错误检查需要额外的 owner 信息，递归锁还保留持有计数。
选择 `K_MUTEX_PRIO_INHERIT` 时，按系统锁地址从 elastipool 建立与内核
`k_mutex` 的映射，借用内核的优先级继承，销毁时归还后端对象。
对持锁、解锁和超时的结果，C11 包装层再转换为 `thrd_*` 返回值。

源提交 `f61ddf9d5a` · [补丁原文][patch-42]

### 43 `sys-condvar.patch`

在 futex 上建立可供 C11 使用的条件变量。对象前两个原子字段对应 futex 的
序号和等待者计数。wait 先读序号，再释放关联 mutex，以旧序号作为 expected
等 futex。通知如果发生在释放锁和真正入队之间，序号变化能让这次 wait
察觉并返回，等待方返回前重新持锁。signal 优先唤醒已经入队的一个线程，
在未找到已入队等待者时推进序号。broadcast 推进序号并唤醒所有等待者。
定时接口复用第 07、10 项的时钟换算和 timepoint。C11 的 `cnd_t`
直接使用这一层，第 08、09 项扩展的是另一套内核 `k_condvar` API。

源提交 `f61ddf9d5a` · [补丁原文][patch-43]

## 第 4 组 · 系统线程 API 和 ISO C 接入

### 44 `sys-thread.patch`

把创建、栈分配和安全回收集中到 C11 与 POSIX 可共享的系统层。

- `sys_thread_create()` 能从线程池和栈池补齐调用者未提供的资源，
  最终仍通过 `k_thread_create()` 启动。控制块和栈有各自的保底和上限，
  栈可用固定槽、堆或 MMU 匿名映射。创建失败时归还已经申请的资源。
- 调度器用停止状态和对象所有权标记与系统层配合。已脱离的池内线程由
  退出路径安排回收，joinable 线程保留结果和资源供 join 消费。正在跑的
  栈从调度器视角彻底停用后才能归还，无法当场释放的对象用延迟队列处理，
  并在后续安全路径排空。用户态对象还要处理权限引用与回收的次序。
- `sys_thread_once()` 用原子状态记录未开始、运行中和完成。
  一个线程赢得 CAS 后执行初始化函数，其余线程等 futex，完成后再唤醒。
  启用取消清理时还可重置被取消的初始化。第 46 项把 C11 的 `call_once()`
  接到这里。

这一项同时碰到创建、调度退出、对象权限和池所有权，是合入范围较大的部分。
审阅时应特别核对 create 失败、join/detach 与 SMP 上资源还能被哪个 CPU 访问
的边界。原补丁也修改了 signal 的线程查找路径，重排为独立 C11 底座时要切开
这一处源代码耦合。

源提交 `37bd2e5e31` · [补丁原文][patch-44]

### 45 `kernel-migrate-dynamic-thread-stack-apis-to-sys-thread.patch`

将原来的动态栈 API 接到第 44 项的池。公共函数名保留为内联包装，
`k_thread_stack_alloc()` 改用 `sys_thread_stack_alloc()`，
`k_thread_stack_free()` 改用 `sys_thread_stack_destroy()`。关闭 `SYS_THREAD`
时，包装分别返回 NULL 或 `-ENOTSUP`。旧 `CONFIG_DYNAMIC_THREAD_*`
选项标为废弃，测试转用 `SYS_THREAD_*` 的保底和上限。
因此依赖旧配置开启动态栈的应用需要迁移配置。现有溢出尺寸用例也是这次
集成发现问题的入口，结果见后文。

源提交 `354a83a0ee` · [补丁原文][patch-45]

### 46 `c11-thrd-use-sys-thread-and-k-thread.patch`

让 Zephyr 的 libc common 原生实现 `<threads.h>`。`thrd_create()` 通过
`sys_thread_create()` 创建，入口函数的返回值由 trampoline 转交
`k_thread_exit()`。`thrd_join()` 通过 `k_thread_rejoin()` 取结果，
`thrd_detach()` 调用 `k_thread_detach()`。`mtx_*`、`cnd_*`、`call_once()`
和 `tss_*` 分别用 `sys_mutex`、`sys_condvar`、`sys_thread_once()`
和内核 TSS。开启 `COMMON_LIBC_THRD` 会选择退出结果、detach 与 TSS 支持，
并依赖 `SYS_THREAD`，可在 POSIX 关闭时使用。

`machine/_threads.h` 把 `thrd_t` 定义为线程指针，`mtx_t`、`cnd_t`
和 `once_flag` 使用 Zephyr 的具体类型。为了让预编译 libc++ 访问的是同一
对象布局，编库和编固件时须核对这些类型的尺寸、对齐、初始化方式以及头文件
所依赖的构建配置。`thrd_sleep()` 的实现当前把底层非零结果直接映射为
`thrd_error`，需要与 C11 对中断返回 `-1`、其他错误返回负值的约定核对。
[ISO C11 草案，第 7.26.5.7 节][c11]

源提交 `2d26c17f14` · [补丁原文][patch-46]

### 47 `libc-isoc-signal-handling.patch`

让 libc 的 ISO C `signal()`、`raise()` 和 `abort()` 可以复用内核信号。
`signal()` 用 `k_sig_action()` 注册默认、忽略或用户处理函数；
`raise()` 为当前线程排队信号，通过 syscall wrapper 的返回处理进行投递。
`abort()` 先解除 `SIGABRT` 屏蔽并 raise，若仍继续执行则设为默认处理后再
raise，最后仍有 panic 路径。基础实现允许通过弱符号接入 POSIX 的 handler
包装。`COMMON_LIBC_SIGNAL` 由 libc 在开启 `SIGNAL` 时选择。
第 20 项再给 `signal()` 注册的普通 handler 加重启标志。

源提交 `8cfa5a548d` · [补丁原文][patch-47]

## 4.5 集成范围与验证

固定快照的邮件清单是上述 47 个文件。4.5 集成共导入 61 个补丁文件，
保留了额外的依赖以及 [POSIX 配置和头文件迁移][posix-pr] 的 4 个前置补丁。
这些文件的来源都记录在集成提交里，后续可以按功能拆出更小的合入序列。

| 额外范围 | 为什么留在 4.5 集成树 |
| --- | --- |
| POSIX 前置依赖，共 4 个 | `posix-network-appliance-subprofile.patch`、`posix-remove-zephyr-posix-header-prefix.patch`、`posix-unistd-version-and-symbolic-constants.patch`、`deprecate-config-posix-api.patch`。固定快照用它们让后续补丁落到 4.5 的配置和头文件结构上。 |
| Arm64 用户态信号接入，共 1 个 | `user-signals-arm64.patch` 是邮件第 24 项所指的 Arm64 补充文件。保存 EL0 的 `SP`、`ELR`、`SPSR` 和相关寄存器，将返回地址改向用户态 trampoline，再恢复到被打断的线程。第 27、28 项基于这些帧字段和入口。 [Arm64 补丁原文][arm64-user] |
| RISC-V MMU 与 S-mode，共 5 个 | `riscv-mmu-support.patch`、`riscv-mmu-domain-mappings.patch`、`riscv-mmu-switch-without-flush.patch`、`intc-plic-supervisor-context.patch`、`boards-qemu-riscv64-smode-default.patch`。补齐第 30～32 项所需的 trap 和 4.5 架构上下文。 |
| 信号终止和编号，共 4 个 | `k-signal-kill.patch`、`k-signal-kill-arm64.patch`、`k-signal-kill-arm.patch`、`libc-signal-numbers.patch`。分别补齐通用终止、架构返回路径和 libc 信号编号的上下文。 |

### 关闭 `CONFIG_SIGNAL` 的边界

在集成树上用 `CONFIG_SIGNAL=n`、`CONFIG_USERSPACE=n` 和关闭 POSIX 接口
的配置，C11 线程和同步在 Cortex-M 和 RISC-V 32 SMP 上合计通过 42 项。
libc++ 的线程、同步和基本退出清理在 Cortex-M 上通过 GCC 14.3 和
Clang 19.1 的冒烟测试，另通过 Picolibc module 配置。开启 signal 后，
现有 `kernel.signal` 测试在 Arm、Arm64、RISC-V 和 x86-64 合计通过 44 项。
邮件计划的 ISO C signal 专用测试还没有补丁，这里使用的是已有内核测试。

直接省略 signal、架构接入和 Cortex-M 信号配套头文件补丁再重放是另一项检查。
保留的 30 个补丁中，22 个可应用，8 个仍有冲突。正常退出入口在第 34 项里
和 signal 返回代码一起引入，第 35～37 和第 44 项也跨了这条边界。
因此产品可以关闭 signal，若要让 signal 晚合入，则需要把正常退出、结果、
TSS、detach 和系统池的代码整理成可独立应用的序列，再构建和重跑测试。
`POSIX_SIGNALS` 等消费者会选择内核 signal，核对产品配置时以生成的
`.config` 为准。

### 尚待解决的验证项

- **C++ 退出顺序。** 定向用例暂停在 `thread_local` 析构函数中，
  读到 `promise.set_value_at_thread_exit()` 对应的 future 已就绪。
  4.5 集成树和 Chris 的参考树均复现。C++ 要求线程存储期对象先完成析构，
  future 才能就绪，需要继续检查语言 TLS 和 libc++ 服务回调的执行顺序。
  [C++ future 语义][future]
- **动态栈尺寸。** 栈迁移测试中，分配器接受了应拒绝的溢出尺寸，随后对象池
  泄漏检查失败。Chris 的参考树也复现。4.5 集成树另有一个 Cortex-M
  userspace 栈分配用例触发 MPU 特权栈边界断言。
- **交付形态。** 这里的 C++ 测试使用本地 libc++ 源码构建，内部 UBE
  预编译包的 ABI 和目标板运行仍需独立验证。

[manifest]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches.yml
[west]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/west.yml
[rfc]: https://github.com/zephyrproject-rtos/zephyr/issues/123411
[index-pr]: https://github.com/zephyrproject-rtos/zephyr/pull/118248
[futex-pr]: https://github.com/zephyrproject-rtos/zephyr/pull/108949
[posix-pr]: https://github.com/zephyrproject-rtos/zephyr/pull/120028
[arm64-user]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/user-signals-arm64.patch
[c11]: https://www.open-std.org/jtc1/sc22/wg14/www/docs/n1570.pdf#page=403
[future]: https://eel.is/c++draft/futures.promise

[patch-01]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/gen-syscalls-va-list-by-reference.patch
[patch-02]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/kernel-userspace-dynamic-thread-index-leak.patch
[patch-03]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/ring-buffer-static.patch
[patch-04]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/arm-cortex-m-decouple-exception-from-switch.patch
[patch-05]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/kernel-futex-wait-expected-atomic-val.patch
[patch-06]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-mutex-nonrecursive.patch
[patch-07]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/timespec-to-timepoint.patch
[patch-08]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-condvar-clockwait.patch
[patch-09]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-condvar-clockwait-absolute-timeout.patch
[patch-10]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/sys-timepoint-user-callable.patch
[patch-11]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-obj-map-size.patch
[patch-12]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/kernel-k-thread-stack-alloc-flags-uint32.patch
[patch-13]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/elastipool.patch
[patch-14]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal.patch
[patch-15]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-ucontext.patch
[patch-16]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-fault.patch
[patch-17]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-interruptible-wait.patch
[patch-18]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-restart.patch
[patch-19]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/sys-sem-take-interruptible.patch
[patch-20]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/libc-signal-restart.patch
[patch-21]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/user-signals-x86.patch
[patch-22]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-fault-x86.patch
[patch-23]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-restart-x86.patch
[patch-24]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/user-signals-arm.patch
[patch-25]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-fault-arm.patch
[patch-26]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-restart-arm.patch
[patch-27]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-fault-arm64.patch
[patch-28]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-restart-arm64.patch
[patch-29]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/riscv-user-ebreak-is-a-fault.patch
[patch-30]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/user-signals-riscv.patch
[patch-31]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-fault-riscv.patch
[patch-32]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-signal-restart-riscv.patch
[patch-33]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-thread-result.patch
[patch-34]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-thread-cancel.patch
[patch-35]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-thread-cleanup.patch
[patch-36]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-tss.patch
[patch-37]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/k-thread-detach.patch
[patch-38]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/kernel-futex-waited-address-in-swap-data.patch
[patch-39]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/sys-sem-track-blocked-waiters.patch
[patch-40]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/kernel-futex-without-userspace.patch
[patch-41]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/sys-mutex-based-on-k-futex.patch
[patch-42]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/sys-mutex-options-and-prio-inherit.patch
[patch-43]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/sys-condvar.patch
[patch-44]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/sys-thread.patch
[patch-45]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/kernel-migrate-dynamic-thread-stack-apis-to-sys-thread.patch
[patch-46]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/c11-thrd-use-sys-thread-and-k-thread.patch
[patch-47]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/libc-isoc-signal-handling.patch
