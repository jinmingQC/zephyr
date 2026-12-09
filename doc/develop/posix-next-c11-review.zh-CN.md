<!--
Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
SPDX-License-Identifier: Apache-2.0
-->

# 从一个 C++ 线程读懂 Zephyr 的 47 个补丁

这组补丁的目标，是让 Zephyr 提供 C11 的 `<threads.h>`。选择 C11 后端的
libc++ 就能用它实现 `std::thread`、互斥锁、条件变量和一次性初始化。
Chris 的系列还包含信号、取消和用户态异常接入，因为同一套底层也准备服务 POSIX。
理解每项改动前，先看一个应用调用到了哪一层。

## 一个线程怎样从 C++ 跑到 Zephyr

```cpp
#include <condition_variable>
#include <mutex>
#include <thread>

int main()
{
    std::mutex lock;
    std::condition_variable cv;
    bool ready = false;

    std::thread worker([&] {
        std::unique_lock<std::mutex> guard(lock);
        cv.wait(guard, [&] { return ready; });
    });

    {
        std::lock_guard<std::mutex> guard(lock);
        ready = true;
    }
    cv.notify_one();
    worker.join();
}
```

1. **创建。** libc++ 为线程入口准备参数，再调用 C11 的 `thrd_create()`。
   它没有给 Zephyr 预留控制块和栈。第 44 项的 `sys_thread` 为这次创建
   提供资源，内核才有可以调度的线程。
2. **等待。** 如果 worker 先拿到 mutex 并看见 `ready == false`，它放开锁并
   等待。主线程取得同一把锁，改好 `ready` 后发通知。worker 醒来先重新加锁，
   再检查 `ready`。如果主线程先置位，worker 检查条件时可以直接继续。
3. **退出。** worker 的函数返回后，退出路径先执行当前线程的清理回调。
   `join()` 要等目标完成退出。它返回后，调用者才能按程序约定使用 worker
   写出的结果，或安全结束 worker 所引用的局部对象的生命周期。

```mermaid
flowchart TD
    App["C++ 应用"] --> CXX["libc++ 的 C11 后端"]
    CXX --> API["C11 threads.h"]
    API --> Create["thrd_create → sys_thread 申请控制块和栈"]
    API --> Sync["mtx、cnd、call_once → 原子操作和 futex"]
    Create --> Run["Zephyr 调度线程，执行入口函数"]
    Run --> Exit["函数返回或 thrd_exit → 正常退出与 TSS 析构"]
    Exit --> Reap["线程停稳后，按 join 或 detach 回收资源"]
    Sig["可选的内核 signal"] --> Wait["可中断的等待"]
    Sig --> Return["返回用户态时交付 handler"]
```

### 先认识线程、回调和两种通知

**线程控制块**（TCB）记录调度状态、优先级、等待对象等信息。**栈**保存这个
线程运行时的调用帧。原生 Zephyr 的 `k_thread_create()` 接收调用者提供的 TCB
和栈。C11 更像一次库调用，只要求传入入口函数和参数。两种接口之间缺的那一层
要决定从哪来、由谁持有、什么时候归还。即使线程的函数已经结束，当前 CPU 也可能
还在用这块栈执行退出代码。先等调度器确认它离开，再交给下一次创建。

**TSS**（线程专属数据）通过 key 保存指针。同一个 key 可以表示「每个线程的
工作缓冲区」，A 存 A 的地址，B 存 B 的地址。创建 key 时可以登记析构回调。
线程退出时，回调用这次退出线程的地址释放相应资源。C++ `thread_local`
则是语言功能，由编译器生成访问以及必要的析构注册。库可以用 TSS 支持退出，
还需要确保 C++ 规定的析构和通知顺序。

**条件变量通知**服务于共享条件，例如「队列里已有数据」。应用检查条件，用
mutex 保护它，并通过 `notify_one()` 叫醒等待者。**内核 signal**是发给目标
线程或进程的事件，例如 `SIGTERM`，还涉及处理函数、屏蔽字以及是否打断等待。
示例里的条件变量无需打开 `CONFIG_SIGNAL`。

### 按问题定位补丁

| 想了解的问题 | 建议连读 |
| --- | --- |
| 一次创建、退出和资源归还怎样串起来 | 13 → 33～37 → 44～46 |
| mutex、条件变量和超时怎样实现 | 05～10 → 38～43 |
| signal 为什么会碰到调度器和 CPU 寄存器 | 14～20，然后读目标架构的 21～32 |
| 关闭 signal 后产品还能用什么 | 46、47 和末尾的验证章节 |

本文用 Chris 邮件编号。补丁原文固定在 `cfriedt/posix-next` 的
`6d4155ad169f73c387eb494c0c36020499e9f2b0`，其 manifest 使用 Zephyr `v4.5.0`。
本地集成是在 4.5 维护分支 `703cc753df4e` 上重放，集成提交为 `bfa083d2d62`。
各项末尾保留源提交和原始 diff。邮件中 Arm64 用户态接入与 ARM 合列，具体的
独立文件在附录。 [补丁清单][manifest] · [west manifest][west] · [Chris 的 RFC][rfc]

## 第 0 组 · 读懂后续代码所需的基础

这里有三类独立问题。用户态怎样跨入内核，怎么表示锁和截止时间，以及从哪分配
线程栈。可以逐项读，也可以从上面的表跳到相关条目。

### 01 变长参数怎样穿过系统调用

调用 `printf("%d %s", n, s)` 一类接口时，参数数目可以变化。收到 `va_list` 的
函数拿到的是 ABI 定义的「参数读取状态」。在一些 64 位 ABI 上，它还记录寄存器
传参区和栈传参区的位置，可能是数组或多字段结构体。Zephyr 的 syscall 通道每个
参数槽通常只装一个机器字，直接用这个槽传 `va_list` 会漏掉读取状态的一部分。

补丁改生成代码的两端。用户态 wrapper 用 `va_copy()` 在本线程栈上复制
`va_list`，跨边界只传副本的地址。内核封送代码检查这块用户内存可读，再用
`va_copy()` 创建内核侧副本交给验证入口。两侧用完各自 `va_end()`。
读 diff 时顺着 `scripts/build/gen_syscalls.py` 生成的 wrapper 和 marshaller
对看。这项改动服务于任何通过 syscall 转交 `va_list` 的接口。

`gen-syscalls-va-list-by-reference.patch` · 源提交 `dd5a8d6409` · [补丁原文][patch-01]

### 02 为什么释放了线程，还会说没有索引

userspace 要回答「线程 A 可不可以操作对象 X」。对象权限位图按线程索引标记。
线程 A 用索引 7 时，允许它访问的对象会在对应位置记 1。索引总数有限，一个
动态线程退出后，相关对象回收时还要把这一号交回分配器。

旧代码在显式 `k_object_free()` 路径归还索引。动态对象也可能在最后一个权限
引用被释放时由 `unref_check()` 自动回收。那条路漏了索引，所以堆里已经没有
旧线程对象了，多次创建后仍可能耗尽索引。补丁把归还动作提为
`thread_idx_map_set()`，让已经拿着 `lists_lock` 的路径直接置回空闲位。
下次分配该号时会清掉旧的授权位，避免把旧线程的权限交给新线程。

回归用例反复分配线程对象、释放最后一个引用，再比较索引位图。测试还要区分
堆分配失败与索引耗尽，否则同一个 NULL 会把两个原因混在一起。 [上游修复讨论][index-pr]

`kernel-userspace-dynamic-thread-index-leak.patch` · 源提交 `b8ceb15ce1` · [补丁原文][patch-02]

### 03 为什么信号队列需要 static 声明

环形缓冲区由一片存数据的内存和一个记录读写位置的描述符组成。写到末端后，
索引绕回开头，适合实现有容量限制的 FIFO。内核信号队列只在自己的实现文件
里使用，描述符也应局限于那个文件。

原宏已经让后备数组是静态存储，生成的描述符符号仍可以有外部链接。补丁把尺寸
检查、`__noinit` 数组和描述符初始化合到 `RING_BUF_DECLARE_COMMON()`，
增加 `RING_BUF_DECLARE_STATIC()` 给描述符加 `static`。第 14 项用新宏
定义队列，队列里保存信号槽位的索引。这项改动集中在声明和可见性。

`ring-buffer-static.patch` · 源提交 `9bcfc6acf4` · [补丁原文][patch-03]

### 04 Cortex-M 异常头文件为何牵扯线程切换

CPU 遇到 IRQ、故障或 SVC，会进入异常处理，再从保存的现场返回。Cortex-M
常用 PendSV 做线程切换，异常返回处也可能需要处理切换尾部。之前一些低层内联
指令只想知道默认 IRQ 优先级，包含的异常头却顺带拉进切换代码和线程结构。
后续 signal 需要共享异常现场定义，这种包含关系会把各层进一步绑在一起。

补丁把优先级常量移到 `cpu.h`，让低层内联代码直接引用。开启
`CONFIG_USE_SWITCH` 时的 `z_arm_exc_exit()` 放进 `arm-m-switch.h`，
由真正用异常退出逻辑的文件包含。函数仍调用 `arm_m_exc_tail()`。
看这项时可以先区分「异常现场和常量」与「异常结束时要不要做调度」两类职责。

`arm-cortex-m-decouple-exception-from-switch.patch` · 源提交 `82c92feeed` · [补丁原文][patch-04]

### 05 futex 为什么要比较一个完整的机器字

futex 在一块共享内存上保存原子值。调用者说「值还等于我刚才看到的 expected，
才让我睡」。如果另一个线程先改了值，内核应直接返回，让调用者重新判断。
这样，检查和入队之间即使发生了更新，也不会按过期状态白等。

早期的 `k_futex_wait()` 用 `int` 接 expected，后面的第 41 项曾把 64 位
线程地址放进这个值。高 32 位在过 syscall 参数类型时被截掉，回到内核再强转
也补不回来。补丁把声明与实现改成和 futex 原子值同宽，直接比较完整值。
这是 4.5 重放需要检查的 backport，包含相同改动的基线可省去这一项。 [上游变更][futex-pr]

`kernel-futex-wait-expected-atomic-val.patch` · 源提交 `f61ddf9d5a` · [补丁原文][patch-05]

### 06 同一个线程第二次锁 mutex 会发生什么

mutex 记录锁是否被占用，有些类型还记录持有者。一个持锁函数调用了另一个
也要拿这把锁的函数，递归锁会让它再次进入，并要求两个层次分别解锁。
普通锁没有这项语义。错误检查锁还希望及时报告自己的重复加锁。

原有 `k_mutex` 默认允许递归，直接给所有库接口复用会让不同锁类型的行为
混在一起。补丁为 `k_mutex_init_ext()` 和静态初始化宏增加类型，竞争路径
看类型。递归才增加持有计数，允许等待的错误检查路径可返回 `-EDEADLK`，
普通锁沿用竞争等待。老初始化仍选递归。本系列的 C11 锁直接使用第 42 项的
`sys_mutex`，内核 mutex 的类型及实现也会服务需要优先级继承的后端。

`k-mutex-nonrecursive.patch` · 源提交 `e053ed780b` · [补丁原文][patch-06]

### 07 为什么「等 200 ms」和「最迟到 12:00」要分开

200 ms 是相对时长。12:00 是指定时钟上的截止点。日历时间
REALTIME 可以被校准，MONOTONIC 表示从系统启动起向前走的时间。
Zephyr 的内核等待以 tick 调度，所以要知道应用给的是哪个时钟的截止时间。

`timespec_abs_to_timepoint()` 对照对应时钟算出离截止还剩多久，再转换为
内核的时间点。等待循环每次都可以用 `sys_timepoint_timeout()` 重新计算剩余值。
另一个 helper `timespec_abs_to_timeout()` 直接得到绝对内核 timeout。
MONOTONIC 直接换算 tick，REALTIME 取当前偏移再换算。后续如果校准日历时钟，
这次已算出的 tick 不会随之移动。第 09 项用后一种方式，第 43、46 项也用到
这里的时间换算。

`timespec-to-timepoint.patch` · 源提交 `1916e7b3f5` · [补丁原文][patch-07]

### 08 条件变量为什么要记录使用哪个时钟

假设程序在等「网络数据已到」，最多等到一个 `timespec`。同一个数字用
REALTIME 与 MONOTONIC 解读，可能相差从 1970 年到本次开机的时间。
原本的 `k_condvar_wait()` 收内核 timeout，调用者得自行解释应用给的绝对时间。

补丁加扩展初始化和两个等待入口。`k_condvar_timedwait()` 读对象的时钟选项，
`k_condvar_clockwait()` 由调用方直接给时钟。它们验证输入再转给原来的
`k_condvar_wait()`，沿用释放 mutex、进入队列、醒来重新加锁的步骤。
用户态入口还检查这两个对象的访问权限以及时间参数可读性。

当前源码里，动态 `k_condvar_init_ext()` 写完选项后又调用会设置默认值的
`k_condvar_init()` 实现，选 MONOTONIC 也会被写回 REALTIME。显式传时钟的
clockwait 路径不受该覆盖影响。这是读代码发现的边界，第 09 项处理的是超时转换。

`k-condvar-clockwait.patch` · 源提交 `c25b6d54de` · [补丁原文][patch-08]

### 09 算完剩余时间之后被抢占，截止点还准吗

A 在 900 ms 时要等到 1000 ms，算出剩余 100 ms。此时高优先级线程抢占 A
运行 80 ms。A 在 980 ms 恢复后如果仍把「再等 100 ms」交给内核，真正的
截止点会成 1080 ms。第 08 项的相对换算留下了这个窗口。

补丁把固定的绝对 tick 直接传进内核等待路径。线程即使晚进队，截止点还是
1000 ms，过了就立即到期。该配置依赖 64 位 timeout。无效时间返回
`-EINVAL`，到期返回 `-ETIMEDOUT`。这里修的是 `k_condvar` 的换算，
第 43 项的 `sys_condvar` 有自己的定时实现。

`k-condvar-clockwait-absolute-timeout.patch` · 源提交 `d2c632ff1e` · [补丁原文][patch-09]

### 10 用户态为什么也需要查询内核 tick

锁在竞争时可能醒来好几次，醒来只表示有机会争抢。假定总共只能等 500 ms，
每次重试都等一个新的 500 ms 会超预算。helper 可以固定一个结束 tick，
在每次准备睡时用「结束减去现在」得到剩余量。

原来的 timepoint 运算和读内核时钟绑在一起，用户态库无法直接走这条路径。
补丁把时间点加减放到头文件的内联函数，把必须由内核提供的「现在是第几个 tick」
放在 `sys_clock_ticks()` syscall。用户态和内核态因此能用同一组时间点 helper，
`K_NO_WAIT` 和 `K_FOREVER` 保留专门表示。后面 futex 锁的重试会用到它。

`sys-timepoint-user-callable.patch` · 源提交 `5839867b89` · [补丁原文][patch-10]

### 11 MMU 平台的线程栈为什么不能按地址直接复制映射

线程运行时访问的是虚拟地址。MMU 用页表把它映射到物理页。一个扩出来的线程
栈在虚拟地址上可以连续，后面的物理页则可能来自不同位置。给某用户线程配置
私有页表时，如果把虚拟地址当物理地址，或假设这些页物理连续，可能映射到错误位置。

补丁加入 `k_object_map_size()`，在这版只用于栈对象。使用
`k_mem_map()` 按页分配、锁定运行栈所在页，给对象加 `K_OBJ_FLAG_MAP`。
释放时用 `k_mem_unmap()`，和堆对象采用各自的回收方法。原 Arm64 改动逐页解析
实际物理映射。本地 4.5 的 `private_map()` 已能从内核现有的页表构造私有映射，
集成沿用那条实现。第 44 项在有 MMU 的相应配置才会走这里。

`k-obj-map-size.patch` · 源提交 `506521bb13` · [补丁原文][patch-11]

### 12 分配栈为何专门统一 flags 类型

栈分配的 `flags` 是一组位，例如 `K_USER` 表示要按用户线程使用的条件分配。
它要从公共声明经过 syscall 验证、内部分配函数，还有功能未启用时的替代实现。
如果各层对位宽和有无符号的约定不同，传到下一层后再做位检查就不容易保证一致。

补丁把这些入口统一为 `uint32_t`，让同一组标志在调用链上保持同一表示。
第 44、45 项替换分配后端时可以复用这个约定。读这个 diff 时重点检查声明、
实现和禁用构建是否一起改，实际从哪里取栈由后续补丁决定。

`kernel-k-thread-stack-alloc-flags-uint32.patch` · 源提交 `9bf1eea603` · [补丁原文][patch-12]

### 13 为什么既准备固定槽位又允许临时多开线程

假定系统常驻 4 个 worker，偶尔需要第 5～8 个。全静态做法要提前留出八份资源，
全堆分配又会让前四次创建受堆是否有空闲块影响。elastipool 把保底槽数和硬上限
分开，调用者可以配置自己的内存预算。

设 `min_obj=4`、`max_obj=8`。先从四个固定大小的槽位取，位图追踪占用；
需要扩容时让回调从堆或指定分配器申请，用哈希表记录动态块归属。归还时，
静态槽恢复为空闲，动态块交还对应分配器。到上限或堆申请失败都会返回失败。
两个值相等就是固定池，最小值为零可以使用纯动态池。

第 44 项的控制块池和栈池分别配置，某一类先耗尽时创建就可能失败。
第 42 项也借这个库管理优先级继承所需的后端 mutex，因此它有独立测试和复用价值。

`elastipool.patch` · 源提交 `bb3e4117d6` · [补丁原文][patch-13]

## 第 1 组 · 信号怎样送到线程

以线程 A 正在读 socket 为例。B 想向 A 发送一个信号。B 的调用可以登记待投递
事件，但处理函数应该由 A 运行。这样 handler 才能看到 A 的线程状态，返回后
程序也知道哪次等待被打断。发送、选中待处理信号、切换到 handler、恢复原工作
分别由信号队列、调度器、返回 hook 和架构代码配合。

**掩码**表示线程目前屏蔽哪些信号。**处理方式**决定收到某种信号时怎样做，
例如执行 handler、忽略或采取默认动作。**待投递状态**记录信号已经到达且尚未
被处理。这三份状态可以同时存在。一个被暂时屏蔽的信号先留在待处理状态，
解除屏蔽后才有机会交付。

### 14 用什么保存和分发信号

只加一个「调用 handler」的函数，会遇到两个问题。B 发出时 A 可能正被换下 CPU，
也可能正在屏蔽这个信号。内核需要能先把事件接下来，并在目标线程可运行 handler
时再找回来。如果 A 是用户线程，handler 还必须在用户权限下执行。

`k_sig_*` 这组接口把安装处理方式、改掩码、排队和等待分开。发送端把信号和
附带信息写进内核的有界槽位，第 03 项的 ring buffer 保存槽位索引。目标线程的
掩码决定哪些项现在可交付。等待入口和系统调用返回 hook 会从待处理项中选择
能交付的信号。内核线程可在自己的上下文调用 handler。用户线程的返回路径
先引向一段短入口，再以用户权限调用 handler。这段入口就是 trampoline。

读补丁可先看 `k_sig_queue()` 的发送路径，再到 `return_hook.c` 看消费路径。
其中建立的通用 hook 也被取消补丁复用，这会影响以后分拆补丁的顺序。

`k-signal.patch` · 源提交 `82c92feeed` · [补丁原文][patch-14]

### 15 为什么 handler 返回时还要交回一份上下文

进入 handler 前，内核可能临时屏蔽当前信号，避免同一种信号立刻重复进入。
例如 A 原本屏蔽 X，收到 Y 后执行 handler。退出 handler 时，A 应恢复之前
的掩码，也可能根据 handler 修改后的掩码继续运行。旧的第三个参数缺少这样的表示。

trampoline 在 handler 栈上创建 `k_sig_ucontext`，里面放投递前的掩码副本，
把地址作为第三个参数。handler 返回后，`k_sig_return(&uc)` 验证并恢复这个
掩码，用户态路径会清掉不能屏蔽的位。被打断时的 PC、SP 和寄存器由各架构
单独保存。这一项交给应用的是掩码上下文。可以对照测试看改变掩码如何影响恢复。

`k-signal-ucontext.patch` · 源提交 `ba75ad17c9` · [补丁原文][patch-15]

### 16 用户态坏指令如何变成一个信号

`kill` 一类投递由另一段代码主动发出。非法指令或地址访问故障是在当前线程执行
某条指令时同步发生的。只把它放进普通队列然后返回原 PC，往往会再次执行同一条
坏指令，一直重复异常。内核需要从故障现场进入专门的处理路径。

架构先把异常译为信号号、原因码和地址，交给 `z_sig_fault()`。通用层判断这个
用户线程是否可以交付 handler，或需要走默认终止。架构接受后修改它保存的
返回 PC，令线程用户态恢复时先跑 `z_sig_fault_entry()`。入口发起一个 syscall
让返回 hook 执行 handler。当前实现里 handler 返回后走终止路径。无法安全接管
的故障可沿用原 fatal 处理。第 22、25、27、31 项决定各自 CPU 怎样提供故障信息。

`k-signal-fault.patch` · 源提交 `4a564e275a` · [补丁原文][patch-16]

### 17 收到信号时，正在休眠的线程如何被叫醒

假定 A 发现 socket 没数据，马上要进等待队列。B 恰在 A 完成检查、尚未入队时
发出信号。如果投递逻辑只会从队列里摘 A，这时找不到 A。A 接着睡下去，就可能
错过本应结束这次等待的信号。

可中断的等待先通过 `z_sig_pend_begin()` 登记「这次可以中断」，并记下当前的
投递计数。已有可投递信号时直接少做一次阻塞。信号晚到时，调度器能唤醒已入队的
线程，或在尚未入队时记录中断，挂起入口再检查这个状态。`z_sig_pend_end()`
收尾并用计数和待投递信息判断这次等待是否被打断。睡眠、poll、eventfd 和部分
网络等待显式接入，返回 `EINTR` 的能力来自这次登记。

`k-signal-interruptible-wait.patch` · 源提交 `0f3991e593` · [补丁原文][patch-17]

### 18 handler 执行完以后，为什么有的等待继续

A 给读操作设了 500 ms 超时，100 ms 后收到信号。应用可能想在 handler 返回后
继续读，也可能想立刻让读返回 `EINTR`。继续读时还要扣除已用掉的时间，否则
连续送信号会把一次有上限的等待不断延长。

补丁加入 `K_SIG_SA_RESTART` 和按接口设置的选项。接入的等待先保存原截止点。
内核调用可以在原函数里重试。用户线程已经把控制权交给了返回路径和 handler，
通用 hook 需要通知架构重新进入原 syscall，并使用原截止点。架构未提供重启能力
或该接口选择直接中断时仍可返回 `EINTR`。例如 sleep 可带
`SYS_TIMER_NO_RESTART`。第 23、26、28、32 项分别告诉 CPU 怎样重新发起调用。

`k-signal-restart.patch` · 源提交 `3780528d22` · [补丁原文][patch-18]

### 19 普通信号量为何另加一个可中断入口

信号量的计数代表可使用的资源。计数为零时，take 会等待别人 give。
一些调用方还希望「有 signal 时提前回去处理」，而已经依赖普通
`sys_sem_take()` 的调用方需要自己决定是否采用这类行为。

补丁新增 `sys_sem_take_interruptible()`。内核信号量的阻塞路径和基于 futex
的路径都接入第 17 项的中断机制。futex 仍要按计数值判断资源是否变化，
额外通过 signal 判定是否提前返回 `-EINTR`。若符合第 18 项条件，可以
沿原截止点继续等待。有时限的 take 受 `CONFIG_SYS_SEM_TAKE_RESTART` 控制。
关闭内核信号时，新接口退化为普通 take。

`sys-sem-take-interruptible.patch` · 源提交 `95f781dc7d` · [补丁原文][patch-19]

### 20 为什么用 signal() 装 handler 会影响读操作

调用 `signal(SIGINT, handler)` 的程序没有地方直接填写
`SA_RESTART` 一类选项。内核恢复某个被打断的调用时，看的是已登记处理动作的
标志。因此 libc 的包装函数必须确定用这个接口登记的 handler 默认采用什么策略。

补丁在普通用户 handler 的动作上加 `K_SIG_SA_RESTART`。默认动作与忽略仍按
各自已有表示登记。于是一次读等待是否继续，取决于这个动作标志和该等待是否
允许重启。这里改的是第 47 项新增的 libc 实现，即使邮件把它列在较早的位置，
实际应用还要先具备第 47 项的文件内容。

`libc-signal-restart.patch` · 源提交 `19bd17bc4c` · [补丁原文][patch-20]

## 第 1 组 · CPU 架构为什么要各自实现一遍

进入内核时，CPU 或入口汇编会保留一份现场。**PC** 决定回去从哪条指令继续执行，
**SP** 指向线程栈，其他寄存器可能保存 syscall 参数、返回值及执行状态。
四种架构做相同的两次转向，第一次先跑 handler，第二次回被打断的位置。
它们用的寄存器、异常帧布局和系统调用指令各有不同。

接下来每个架构都可以按三种场景读。**主动发送的 signal**改返回路径。
**用户态 CPU 故障**先把硬件原因译成信号。**重启 syscall**恢复原请求所需信息，
再重新发起调用。

### 21 x86 用户线程怎样先去执行 handler

比如 A 从系统调用返回，本来应直接走到用户代码的下一条指令。内核要在这个时刻
交付信号，就要先把返回目标替换成 trampoline。只改 PC 会丢掉 A 原来的位置，
而 handler 本身和后面的 syscall 还会覆盖一部分寄存器。

`arch_sig_pre()` 保存原现场和用户栈恢复所需信息，32 位改 `EIP`，64 位改
`RIP`。trampoline 在用户态运行处理函数，再调用 `k_sig_return()`。
`arch_sig_post()` 和相应汇编恢复 PC、SP、状态及需要跨 handler 保留的寄存器。
因此中途运行了一段用户代码，原调用仍能按保存的现场继续。

`user-signals-x86.patch` · 源提交 `a20f821e8e` · [补丁原文][patch-21]

### 22 x86 的硬件异常怎样得到正确的信号号

x86 给内核的是异常向量及错误码。应用 handler 想知道的是除零、非法指令，
还是某次访问没有权限。比如两个页错误都叫 page fault，错误码里的信息能区分
页不存在与权限错误。故障信号还需要附上相应原因和地址。

补丁在 fatal 路径辨别用户来源，按向量和错误码生成 `SIGFPE`、`SIGILL`、
`SIGTRAP`、`SIGSEGV` 等信息，再交给第 16 项。通用层接受后，把保存的
`EIP/RIP` 改向故障入口。这项还调整 IA-32 的浮点异常配置并补相应测试，
确保测试制造的用户浮点故障实际经过这条路径。

`k-signal-fault-x86.patch` · 源提交 `899aa28989` · [补丁原文][patch-22]

### 23 x86 怎样把系统调用再执行一次

信号 handler 返回时，原 syscall 已经走到了返回路径。正常返回位置在 syscall
指令之后，返回值也可能覆盖原来的编号。只把 handler 运行完，不能自动得到
和上次相同的系统调用。

x86 实现给返回现场重新放入调用所需的编号或寄存器，把 `EIP/RIP` 减 2，
指回那条进入内核的指令。64 位异常帧和入口汇编增加所需的 syscall 编号保存。
CPU 回到用户态后会重新发起原调用。是否允许重试仍由第 18 项的通用代码判定。

`k-signal-restart-x86.patch` · 源提交 `97daa87dee` · [补丁原文][patch-23]

### 24 Cortex-M 怎样从 SVC 返回进入用户 handler

Cortex-M 使用异常帧保存现场，系统调用也走 SVC。若当前用户线程返回前有信号，
SVC 相关返回路径要把这个线程先送去运行 handler，还要保证异步打断前的调用
能在 handler 结束后继续。

补丁在 ARM 的用户态返回汇编和 `arch_sig_pre()` 保存现场，将异常帧的
`PC` 改成 trampoline。回到原工作时，汇编和 `arch_sig_post()` 恢复原 PC、
栈指针和需要跨调用保留的寄存器。邮件把 Arm64 的接入合列在这里。Arm64 使用
独立的异常帧与补丁，见附录。

`user-signals-arm.patch` · 源提交 `c99fb4071f`、`6b8f621241` · [补丁原文][patch-24]

### 25 Cortex-M 怎样识别非特权线程里的故障

A 在用户态做了一次被 MPU 拒绝的访存，或者执行了非法指令。硬件会把原因写到
不同的 fault 状态。内核要先知道坏的是哪一级执行上下文。IRQ 或内核内部的
故障沿用相应处理，合适的用户态现场才有机会交给应用的 handler。

补丁在 Cortex-M 的 fault 入口分析异常返回信息和 MemManage、BusFault、
UsageFault 等状态，将相应情形映射成 `SIGSEGV`、`SIGBUS`、`SIGILL`、
`SIGFPE`。还识别一类因调试条件而升级成 HardFault 的用户 `BKPT`，
令其对应 `SIGTRAP`。接受转换后修改保存的 PC，接入第 16 项的故障路径。

`k-signal-fault-arm.patch` · 源提交 `7b9a4ed6e5` · [补丁原文][patch-25]

### 26 Cortex-M 为什么要在分发器里重放 syscall

Cortex-M 的 syscall 参数和正在运行的分发器现场已经在特权栈和寄存器里。
handler 交还控制后，原 syscall 的返回值可能写过 `r0`。如果只重新跳到分发
入口而不恢复原参数，重试调用就可能被改成另一个请求。

入口把会被覆盖的 `r0–r3` 保存下来。`arch_sig_restart()` 给当前线程置
重新分发标记。返回汇编看到标记后清掉它、恢复参数、返回原 syscall 分发点。
本实现通过内核分发器重试，x86 的第 23 项则用架构返回 PC 重新执行调用指令。

`k-signal-restart-arm.patch` · 源提交 `a836166fa9` · [补丁原文][patch-26]

### 27 Arm64 怎样由异常现场找出故障类别

Arm64 把异常类别和一部分细节写到 `ESR`，还可能在 `FAR` 给出故障地址。
内核要把诸如「EL0 访问了不可用的地址」转成应用能识别的信号，并保留访问或
指令地址供诊断。

接入只针对符合条件的 EL0 同步异常。从 ESR 区分访存、非法指令、浮点、对齐
和断点等情况，地址按类别取 FAR 或保存的 `ELR`。第 16 项接受后，把
ELR 改为故障入口，并清除这次重定向不适用的保存分支状态。需要附录中的 Arm64
上下文接入来完成返回过程。

`k-signal-fault-arm64.patch` · 源提交 `6702dc7fac` · [补丁原文][patch-27]

### 28 Arm64 重试 SVC 要还原哪些信息

Arm64 用 `x0` 传第一个参数，也用它接返回值。打断后若只回到旧调用位置，
x0 可能已经变成失败码。相应的系统调用编号也要从上下文保留。

补丁在入口记录原 x0，并在信号上下文保留编号相关的 `x8`。被要求重启时，
还原输入并把 `ELR` 减 4，回到原 `SVC` 指令。这样下次入内核时看到的是
同一请求。原截止点仍由上层等待机制维护。

`k-signal-restart-arm64.patch` · 源提交 `940997cff9` · [补丁原文][patch-28]

### 29 RISC-V 为什么先要区分两种 EBREAK

在该 S-mode 实现中，内核也用 `EBREAK` 进入自己的软件异常路径。
用户程序执行同一条指令同样会产生 breakpoint trap。只看 trap 的理由，
无法知道是 supervisor 主动进入内核异常，还是用户程序触发了普通断点。

补丁在分流之前读异常现场里的前一特权级。supervisor 来源保留内部路径，
U-mode 断点进入 CPU 故障处理。内存保护测试覆盖这一分流。完成这一步后，
第 31 项才有机会在正确的用户态分支将断点转换为 `SIGTRAP`。

`riscv-user-ebreak-is-a-fault.patch` · 源提交 `797f4e8754` · [补丁原文][patch-29]

### 30 RISC-V 怎样把目标线程引向 trampoline

目标线程将从 trap 恢复时，保存的 PC 决定下一条用户指令。如果在这里插入
handler，就要留住旧 trap 现场，包括栈位置、相关寄存器和执行状态，避免
handler 运行后这些值被覆盖。

补丁把 RISC-V 返回汇编接到通用 signal hook。`arch_sig_pre()` 把保存的
异常返回 PC 改为 trampoline，先备份会用到的原字段。`k_sig_return()`
从 handler 交回后，由架构代码和汇编恢复现场。在 4.5 的参考树上，
这一路径还需要附录列出的 MMU 和 S-mode 配套改动。

`user-signals-riscv.patch` · 源提交 `0b3e6205b3` · [补丁原文][patch-30]

### 31 RISC-V 怎样把硬件 trap 交给应用

假设 U-mode A 执行了非法指令或访问了坏地址，RISC-V 一侧得到的是 trap
原因和异常帧。内核要先识别 U-mode 来源，再区分 CPU 给出的故障类型，
标准库里的 handler 才能知道发生了什么。

实现按访存、未对齐、非法指令和 breakpoint 等原因选择信号和附带的故障地址。
通用层接收后，把原返回 PC 替换为故障入口。补丁包含非法指令与断点用例。
其中断点用例依赖第 29 项先把用户 `EBREAK` 送到正确的异常路径。

`k-signal-fault-riscv.patch` · 源提交 `073943476d` · [补丁原文][patch-31]

### 32 RISC-V 怎样重发被打断的 ECALL

RISC-V 的 syscall 入口使用 `a0` 传第一个参数，也会用它交还结果。
若 read 请求原本的 a0 是文件描述符，handler 返回后直接重用返回寄存器，
就可能在重试时把错误码当文件描述符。

补丁在 trap 入口保存原 `a0`。`arch_sig_restart()` 把它写回异常帧，并将
保存的 PC 减 4，回到原 `ECALL`。和第 30 项的现场恢复配合后，下次用户态
执行这条指令时可以按原请求进入内核。

`k-signal-restart-riscv.patch` · 源提交 `9063f946a0` · [补丁原文][patch-32]

## 第 2 组 · 函数返回以后，线程还要做什么

先追踪一个 C11 worker 返回整数 42 的情况。内核要保存 42，仍在退出者的
上下文中调用已注册的析构，最后停掉线程。另一个线程可能来 join 并取走 42，
也可能已经 detach，交给系统在安全时机归还栈。还要区分正常退出、目标自己
响应取消，以及别的线程直接强制 abort。它们能否运行清理的条件不同。

### 33 join 除了等结束，怎样取到返回值

Zephyr 原生线程入口通常返回 `void`，`k_thread_join()` 只表示「目标结束了」。
C11 线程入口返回 `int`，例如返回 42 代表处理了 42 条任务。join 有参数可以
把这个数交给等待者，所以要有一块位置从退出方保存到 join 方读取。

`CONFIG_THREAD_RESULT` 给线程控制块增加原子的结果槽，创建时初始化为
NULL。退出方通过 `k_thread_result_set()` 写它。新的
`k_thread_rejoin()` 等目标线程结束，在成功路径通过输出参数交还结果。
旧的 `k_thread_join()` 继续用同一等待流程，只省略结果参数。第 46 项的
C11 包装传入并取回按指针宽度表示的整数。

`k-thread-result.patch` · 源提交 `f09a911bd0` · [补丁原文][patch-33]

### 34 为什么需要请求目标线程自己退出

如果一个线程正持有锁或正在使用属于它的 C++ 运行库数据，外部直接叫停它，
目标就没有机会运行清理函数。取消接口要把「有人请求停止」交给目标，并在
适当执行点由目标处理。正常 `thrd_exit()` 也需要一个能运行清理的入口。

`k_thread_cancel()` 先置目标的 pending 位。延期取消在目标到达取消点时
处理，异步取消可以借返回 hook 在目标上下文执行。直到真的执行取消时，
才设置 `K_THREAD_CANCELLED` 作为结果，并走 teardown。正常退出则经
`k_thread_exit(result)` 保存应用结果、走同一 teardown。此后第 35、36 项
加入实际清理内容。用户线程的应用回调须在它的用户态上下文运行。

这里的两个开关很重要。正常退出由 `THREAD_RESULT` 构建，取消由
`THREAD_CANCEL` 控制。原 diff 同时改了 signal 头文件和返回 hook。完整树
里可通过 Kconfig 关闭取消，提取可单独合入的正常退出代码时仍要切开这些改动。

`k-thread-cancel.patch` · 源提交 `b6ee6131e7` · [补丁原文][patch-34]

### 35 为什么显式清理要按后进先出

设应用先打开资源 A，再用 A 建立资源 B。中途响应取消时，应先销毁 B，
再关闭 A。程序也可能在拿锁后登记一个 unlock 函数，确保走取消路径时最终解锁。
这类动作需要保存函数和参数，以及它们的先后顺序。

push 使用调用者提供的节点存储，把「函数、参数」挂到当前线程链表头。
pop 取链表头，可以立即执行，也可只撤销登记。启用 `THREAD_CLEANUP` 时，
teardown 从头挨个 pop，得到和注册相反的顺序。该选项依赖取消功能。
TSS 的析构由第 36 项维护，C11 线程正常退出可以带 TSS，配置上无需选这组
push/pop 清理。

`k-thread-cleanup.patch` · 源提交 `ffec12cb34` · [补丁原文][patch-35]

### 36 同一个 TSS key 如何找到正确线程的数据

例如库创建一个叫 buffer 的 key，登记回调 `free`。A 和 B 都用这个 key，
存进去的指针却不同。A 退出需要释放 A 的值。删除整个 key 又要能找到所有
线程对这个 key 的引用，避免保留已不存在的 key 所对应的关联。

内核把每个「线程与 key」的条目同时挂在线程链表和 key 的引用链表上。
`setspecific()` 查当前线程的那个槽，更新值。退出时从自己的链表摘掉条目，
再用摘出的非空值调用析构。先摘掉再调用，回调才可以重新登记该 key。
这时按轮继续清理，默认最多四轮。删除 key 会从两条链移除关联，按 C11 的
删除语义丢弃这些值的登记。

TSS 的注册来自运行库或应用调用。C++ 的 `thread_local` 析构由编译器与
ABI 注册。若 libc++ 用 TSS 做线程退出通知，两套机制的先后需要符合同一个
C++ 退出时刻的要求，末尾有一个能看见这个差异的实测例子。

`k-tss.patch` · 源提交 `bdc332363b` · [补丁原文][patch-36]

### 37 detach 谁来接手线程控制块和栈

joinable 线程可以让另一个线程通过 join 等待，并拿结果。如果创建方从来不打算
join，一个仍然工作的线程可以 detach。接手资源的是系统回收路径。创建方不能
在调用 detach 的这一刻把内存收回，因为目标可能还在其中运行。

`k_thread_detach()` 在调度锁保护下给线程设置 `K_DETACHED`。
`k_thread_rejoin()` 看见它就拒绝等待。第 37 项提供这个状态，第 44 项的
系统池把它纳入回收决策。仍在运行的 detached 线程先正常执行、退出，再由
系统在安全点归还池资源。对于 joinable 的池内线程，join 路径消费保留的结果
并协调归还。

`k-thread-detach.patch` · 源提交 `5c9f3575aa` · [补丁原文][patch-37]

## 第 3 组 · 为什么在原子操作之外还要有 futex

一个原子变量能明确地告诉别的线程「锁空闲」或「锁已占」。两个线程同时想把值
从 0 改成 1 时，原子的比较并交换（CAS）只会让一个线程成功。失败者如果一直
循环重试会耗 CPU。futex 提供进入内核睡眠的入口，并最后再检查一次值。
例如 B 看见锁是 1，A 在 B 真睡着前把它改成 0，futex 会让 B 重新尝试。
写值和唤醒一侧与带 expected 的等待一侧共同保证这个交接。

### 38 为什么同一个等待队列里还要记 futex 地址

给每个应用锁都永久分配一条等待队列成本很高。实现会把不同 futex 地址分到
有限的队列，因此锁 X 和锁 Y 有可能落在同一个队列。唤醒 X 时仍要从这样的
共用队列中找到只等 X 的线程。

旧代码在控制块有专用 `futex_pointer`。补丁让线程挂起前把地址写进调度器
已有的 `base.swap_data`，wake-one 和 wake-all 扫描队列时按地址筛选。
这个字段用在「线程正等这个 futex」期间。为第 40 项把 futex 扩到纯内核配置时，
可以复用已有的调度数据。

`kernel-futex-waited-address-in-swap-data.patch` · 源提交 `3191836685` · [补丁原文][patch-38]

### 39 为什么需要知道有没有真的睡着的等待者

锁或条件变量经常在没有等待者时通知。若每次都进入内核扫描队列，常用操作也要
付这笔成本。同时如果只记「有人尝试看锁」，超时或已经被唤醒的线程会让计数
一直偏大。应统计的是实际付诸阻塞的等待者。

futex 挂起时加原子计数，唤醒匹配的等待者时减。超时等没有由正常 wake 完成的
路径在等待方收尾。上层 `sys_sem_has_waiters()` 能读取这类信息，普通内核
信号量实现查自身等待队列。结果是当前快照。第 42、43 项使用含等待计数的 futex
布局，条件变量用它判断是否有必要走唤醒路径。

`sys-sem-track-blocked-waiters.patch` · 源提交 `0c819d9275` · [补丁原文][patch-39]

### 40 为什么关闭 userspace 也要能用 futex

futex 早期的使用场景是「用户内存里有锁状态，有竞争才找内核阻塞」。
静态 C++ 固件也可以把锁状态放在应用对象里，然后用一样的竞争等待策略。
如果 futex 源码只随 userspace 编译，内核态的 C11 库就无法链接这些实现。

补丁把 `futex.c` 纳入通用多线程构建，公开声明不再依赖 `CONFIG_USERSPACE`。
开启用户态时仍保留校验地址和封送用户参数的接口。关闭时，内核线程直接走内核实现。
第 41～43 项的同步原语和第 44 项的 once 因此能在 supervisor 配置中使用。

`kernel-futex-without-userspace.patch` · 源提交 `1c5d51d869` · [补丁原文][patch-40]

### 41 为什么 sys_mutex 可以在对象里直接存锁状态

以前的 `sys_mutex` 可以用配套的内核 `k_mutex`。对库来说，锁可能嵌在一个
动态创建的 C++ 对象里。让锁的状态随对象一起存放，无竞争时只改自己的原子字，
有竞争时再进入内核等待，适合这种用法。

补丁保留原后端并加 futex 后端。第一版把线程地址和一个「可能有等待者」位
编码进原子值，递归次数另存。取锁先 CAS，见到其他线程持有就登记等待位并在
对应 futex 睡。解锁清状态，必要时叫醒一个等待者。线程地址可能占 64 位，
所以依赖第 05 项的宽度修正。第 42 项采用不同的状态表示继续扩展。

`sys-mutex-based-on-k-futex.patch` · 源提交 `f61ddf9d5a` · [补丁原文][patch-41]

### 42 为什么还要分别处理锁类型和优先级继承

普通锁的快路径只需区分是否空闲。递归或错误检查要知道是谁持有。
还有一种实时场景，低优先级 A 持锁，高优先级 B 因同一把锁等 A。中优先级
C 如果一直运行，A 得不到 CPU 就不能放锁，B 也一直等。优先级继承会在条件
满足时临时提高持锁者的优先级，让释放锁的线程尽快运行。

更新后的 futex 路径用「未锁、已锁、有竞争」三种原子状态。需要识别持有者
的类型额外记录 owner，递归类型还记录持有次数。请求
`K_MUTEX_PRIO_INHERIT` 的锁用它自身的地址去关联从 elastipool 拿到的
`k_mutex`，复用内核的优先级继承，销毁时归还后端对象。这样普通锁可走
原子快路径，实时配置可显式申请另一种后端行为。

`sys-mutex-options-and-prio-inherit.patch` · 源提交 `f61ddf9d5a` · [补丁原文][patch-42]

### 43 条件变量怎样补上解锁和睡眠之间的空隙

回到开头的例子。A 持锁检查 `ready` 为 false，接下来要让出 mutex，B 才能
把 `ready` 改成 true。假如 B 发通知时 A 已经解锁，却还没加入等待队列，
单纯的「唤醒队列第一人」就可能什么也没做。A 随后睡下，虽然条件已经成立。

`sys_condvar` 在对象中保存一个序号和 futex 等待计数。A 持锁时读下序号，
释放 mutex 后以这个旧值调用 futex wait。B 通知时优先叫醒已经睡着的一人。
没有找到已入队者时推进序号，A 如果还没入队，futex 会发现期望值已经变化而
返回。broadcast 推进序号并唤醒所有当前等待者。A 醒来重新拿锁后仍要检查
`ready`，因为通知只表示应该重试条件。timedwait 另用第 07、10 项确定截止。

这一层服务 `cnd_t`。第 08、09 项针对的是已有内核 `k_condvar`，
分别沿各自的 API 阅读会更容易看出 C11 实际走的路径。

`sys-condvar.patch` · 源提交 `f61ddf9d5a` · [补丁原文][patch-43]

## 第 4 组 · 把前面的部件交给 C11 和 libc

### 44 谁替 C11 申请线程资源并负责善后

原生调用 `k_thread_create()` 时，应用通常能明确给内核一个 TCB 和一块栈。
`thrd_create()` 只收到函数与参数。它还需要处理「控制块拿到了、栈申请失败」
这种半途失败，以及「当前 CPU 还在退出，用旧栈跑最后几行」这种回收时机。
若每种线程接口自己管理，会分别面对一样的资源和调度问题。

`sys_thread_create()` 先取得线程控制块。在没有传入栈时，从系统栈池分配，
再调用 `k_thread_create()`。栈申请失败会归还刚取得的资源。两个池有各自的
保底数量和上限，栈后端按配置使用固定槽、堆或匿名映射。调度和对象代码识别
池的所有权以及当前停止状态。一个退出线程自己的栈不能当场复用。不能立即回收
时记录到延后处理列表，在后续安全路径中收尾。用户态还要照顾对象授权、最后一个
权限引用与线程停止的次序。

同一补丁提供 `sys_thread_once()` 供 `call_once()` 使用。例如三个线程
同时第一次使用一张查找表，一个线程用 CAS 把状态改成「初始化中」并填表，
另两个等 futex。发布「已完成」后才能唤醒。启用相关取消清理时还会处理
初始化中途被取消的状态。本项在调度器、对象管理和 signal 线程查找上都有
改动，拆独立 PR 时尤其应关注这些交界。

`sys-thread.patch` · 源提交 `37bd2e5e31` · [补丁原文][patch-44]

### 45 旧的动态栈 API 迁移以后，应用怎么受影响

设某个驱动仍调用 `k_thread_stack_alloc()`，另一个应用经 C11 创建线程。
若两者背后留着两套栈分配器，就得同时运维两份池配置和资源回收。迁移把旧调用
也引到系统池，旧源码还能用熟悉的函数名。

补丁把两个旧函数改成薄包装，分配进 `sys_thread_stack_alloc()`，
释放进 `sys_thread_stack_destroy()`。未启用 `SYS_THREAD` 时，包装分别
返回 NULL 或 `-ENOTSUP`。旧 `DYNAMIC_THREAD_*` 配置标为废弃，
预算改由 `SYS_THREAD_*` 的保底、上限和栈大小决定。需要留意包装用的
`size_t` 与池接口的尺寸表示，以及按架构扩大栈尺寸后的边界。
后文的溢出尺寸失败就由旧入口的迁移测试观察到。

`kernel-migrate-dynamic-thread-stack-apis-to-sys-thread.patch` · 源提交 `354a83a0ee` · [补丁原文][patch-45]

### 46 C11 前端怎样把标准接口映射到底座

libc++ 选了 C11 后端以后，编译出来的代码会用 `thrd_create()`、`mtx_lock()`
等符号。原先在 Zephyr 中，C11 实现借 POSIX 线程提供行为。这个补丁让这些
符号在 libc common 直接接到系统线程 API 和内核 API。

线程创建用 `sys_thread_create()`。C11 trampoline 接下函数和参数，运行后把
整数结果送到 `k_thread_exit()`，join 用 `k_thread_rejoin()` 取回结果。
detach 设置内核的 detach 状态。mutex、条件变量、一次性初始化和 TSS 分别到
`sys_mutex`、`sys_condvar`、`sys_thread_once()` 与内核 TSS 层。
包装还把内核的 errno 风格返回码变成 C11 的 `thrd_success`、
`thrd_busy`、`thrd_timedout` 等。

为了让库能直接操作这些对象，`machine/_threads.h` 把 `thrd_t` 定成线程
指针，让 `mtx_t`、`cnd_t` 和 `once_flag` 采用 Zephyr 的具体底层类型。
比如预编译库为 mutex 分配了一块固定大小的空间，固件端就必须用同样的尺寸、
对齐、初始化和布局读它。因此产品验收要核对库和固件所用头文件与配置。
`thrd_sleep()` 当前把底层非零结果统一转为正的 `thrd_error`，
与 C11 要求的中断返回 `-1`、其他失败返回负值有差异。这是源码审阅项。 [ISO C11 草案，第 7.26.5.7 节][c11]

`c11-thrd-use-sys-thread-and-k-thread.patch` · 源提交 `2d26c17f14` · [补丁原文][patch-46]

### 47 为什么启用 C11 线程仍可以关掉 libc 信号接入

`<threads.h>` 用于线程和同步，`<signal.h>` 服务处理函数、主动发信号和
`SIGABRT` 一类行为。应用调用 `raise(SIGINT)` 时，信号需要送到调用线程，
并在适用的场景运行 handler。要让它和 Zephyr 的信号投递配合，需要把 C
接口映射到同一套动作和 pending 队列。

`signal()` 转成 `k_sig_action()`，记录默认、忽略或实际 handler。
`raise()` 用 `k_sig_queue()` 给当前线程登记，并走返回路径投递。
`abort()` 解除 `SIGABRT` 屏蔽后发送它。如果应用 handler 返回或忽略，再
设为默认处理并发送，最终保有 panic 路径。接入 POSIX 时可用兼容 wrapper 共用
动作。启用 `CONFIG_SIGNAL` 时 libc 选择 `COMMON_LIBC_SIGNAL`；
第 46 项的 `COMMON_LIBC_THRD` 有自己的依赖，静态线程配置可以单独启用。

`libc-isoc-signal-handling.patch` · 源提交 `8cfa5a548d` · [补丁原文][patch-47]

## 用这份分析判断能不能先关 signal

**烧进去之后会怎样。** `CONFIG_SIGNAL=n` 时，创建、正常退出、TSS、join、
detach 和锁等待仍可由各自配置启用。打开 `COMMON_LIBC_THRD` 需要
`SYS_THREAD`，同时选择线程结果、detach 和 TSS。关掉 signal 后，sleep
依然可以等指定的时长，少了被信号打断和 handler 返回后的重启逻辑。
如果配置又打开会选择 `SIGNAL` 的功能，例如 `posix-next` 的
`POSIX_SIGNALS`，最后要看生成的 `.config`。

**代码能不能分开合。** 可以想象一份关闭某个功能的源文件，编译时大部分在
`#ifdef` 里被略过。但如果其余补丁用到这个文件里新增的声明或修改了那个文件的
上下文，Git 应用补丁时仍然要碰到它。先前从序列剔除 signal、架构接入及配套
的 Cortex-M 头文件补丁后，保留的 30 个中有 8 个应用冲突。第 34 项把
`k_thread_exit()` 与信号返回路径一同引入，第 44 项同时改系统池和 signal
线程查找，都能看出这种跨组依赖。要把 PR 次序分开，需要先形成能独立构建和
重跑 C11 测试的正常退出、TSS、资源池和同步序列。

| 已有验证 | 看到了什么 |
| --- | --- |
| 关闭 signal、userspace 和 POSIX 接口 | Cortex-M 和 RISC-V 32 SMP 的 C11 线程及同步合计通过 42 项 |
| 静态 libc++ 加 C11 | Cortex-M 的 GCC 14.3、Clang 19.1 冒烟通过，另通过 Picolibc module 配置 |
| 开启 signal 的现有内核测试 | Arm、Arm64、RISC-V、x86-64 的 `kernel.signal` 合计通过 44 项 |

### 从两个失败结果看清产品验收边界

在退出测试中，worker 调用 `promise.set_value_at_thread_exit()`，随后进入
一个故意暂停的 `thread_local` 析构函数。主线程趁它还没析构完查询 future，
已经看到结果就绪。C++ 要求先完成该线程的线程存储期对象析构，再让这个 future
就绪。集成树和参考树都复现了问题。因此「TSS 能运行析构函数」和「各种 C++
退出动作的顺序正确」要分别验证。 [C++ future 语义][future]

动态栈的测试传入应被拒绝的溢出尺寸。分配仍成功，随后对象池泄漏检查失败。
这在参考树也能复现。4.5 集成树另有一个 Cortex-M userspace 栈申请用例触发
MPU 的特权栈边界断言。量产前要验证尺寸检查、实际分配长度和用户栈边界。
这些结果来自此前本地构建，内部 UBE 预编译库与目标板仍需独立验证。
邮件中单独计划的 ISO C signal 套件还没有对应补丁。

## 附录 · 邮件之外为什么还有 14 个文件

邮件中的 47 个文件均列在上面。4.5 集成还纳入四个配置与头文件迁移补丁，
以及十个该快照的补充文件，共 61 个。这里的额外文件来自按固定版本重放时的
依赖，原始出处全部记在集成提交中。 [POSIX 配置和头文件迁移][posix-pr]

| 额外范围 | 和正文的关系 |
| --- | --- |
| POSIX 前置 4 个 | `posix-network-appliance-subprofile.patch`、`posix-remove-zephyr-posix-header-prefix.patch`、`posix-unistd-version-and-symbolic-constants.patch`、`deprecate-config-posix-api.patch`。先调整 4.5 的配置和头文件路径，后续补丁才能按该快照引用。 |
| Arm64 用户态信号 1 个 | `user-signals-arm64.patch` 对应邮件第 24 项的 Arm64 关联项。它保存 EL0 的 `SP`、`ELR`、`SPSR` 和有关寄存器，改向用户态 trampoline，再恢复原现场。第 27、28 项依赖这些字段和入口。 [Arm64 补丁原文][arm64-user] |
| RISC-V MMU 与 S-mode 5 个 | `riscv-mmu-support.patch`、`riscv-mmu-domain-mappings.patch`、`riscv-mmu-switch-without-flush.patch`、`intc-plic-supervisor-context.patch`、`boards-qemu-riscv64-smode-default.patch`。补充第 30～32 项在 4.5 的 trap、页表和平台配置上下文。 |
| 信号终止和编号 4 个 | `k-signal-kill.patch`、`k-signal-kill-arm64.patch`、`k-signal-kill-arm.patch`、`libc-signal-numbers.patch`。补齐通用终止、架构返回路径和 libc 信号编号。 |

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
