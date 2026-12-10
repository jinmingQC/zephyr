<!--
Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
SPDX-License-Identifier: Apache-2.0
-->

# Zephyr 原生 C11 线程与信号是怎样工作的

对我们的 C++ 移植，这组改动解决的是 **静态链接的 libc++ 怎样在关闭 POSIX
接口的 Zephyr 固件上使用 C11 线程与同步**。Zephyr 4.5 已经提供 C11 入口，
创建、join、mutex 和条件变量等操作会转给 pthread。Chris 把这些接口共同需要的
线程资源管理、退出和同步下沉到 Zephyr，C11 可以直接使用。Signal 是同一系列中
另一项可选能力，用于把事件送给目标线程并处理被打断的调用。

## 应用需要什么，Zephyr 4.5 原来怎样提供

设主线程 A 创建工作线程 B。B 等队列里有任务，A 放入任务后叫醒它。B 做完退出，
A 等它结束。这对应 C++ 的 `std::thread`、`std::mutex`、条件变量和 `join()`。
如果 libc++ 编成 C11 后端，它会调用 `thrd_create()`、`mtx_lock()`、
`cnd_wait()` 等函数。这些是 C 标准通过 `<threads.h>` 提供的接口。
`pthread_*` 属于 POSIX。应用仍写 C++，固件要提供 libc++ 选用的那套接口。

**4.5 原先的路径**是 C11 调用 pthread，再由 pthread 使用 Zephyr。比如
`thrd_create()` 转给 `pthread_create()`，`thrd_join()` 转给
`pthread_join()`，`cnd_wait()` 转给 `pthread_cond_wait()`。
线程专属数据也用 pthread 的 key。于是只想用 `std::thread` 的应用仍要
启用 `POSIX_API` 和动态线程。原生 `k_thread_create()` 本身可以创建线程，
但调用方得提供控制块和栈。C11 只传入口、参数并取回句柄，还约定了线程返回值、
detach 和线程退出清理。这些行为原先由 pthread 层串起来。 [4.5 的 C11 配置][old-kconfig] · [4.5 的线程包装][old-thrd]

**新路径**把原先由 pthread 补上的行为放进共享底座。C11 从
`sys_thread` 取得资源，用内核的正常退出、结果和 TSS 接口，用系统 mutex、
条件变量和 futex 做同步。最底下仍由 Zephyr 的 `k_thread_create()` 和
调度器运行线程。POSIX 可以逐步复用同一底座。当前 4.5 集成验证的是图里的原生
C11 路径。 [C11 入口][new-thrd] · [Chris 的 RFC][rfc]

```text
Zephyr 4.5   应用 → libc++（C11 后端）→ threads.h → pthread → Zephyr 内核
本系列       应用 → libc++（C11 后端）→ threads.h
  创建与回收 → sys_thread → Zephyr 调度器
  同步       → 系统 mutex / 条件变量 → futex
  正常退出   → 内核退出 / 结果 / TSS
```

## 创建 B 和回收 B 为什么要由同一层管理

### A 调用创建时，谁提供控制块和栈

线程控制块记录优先级、当前状态、等的对象等信息。栈是 B 正在执行的函数存放
局部变量和调用记录的地方。A 调用 `thrd_create()` 时没有拿着这两块内存。
新实现让 `sys_thread_create()` 先取控制块，再分配栈，然后调用
`k_thread_create()`。栈申请失败会退回已取得的控制块。

控制块池和栈池各有自己的保底和上限。比如预留四份栈，最多允许八份。
前四份可以使用静态槽，再多才按配置从堆或 MMU 匿名映射扩张。上限规定最多
能占用多少，动态部分还会受可用内存限制。这就是 elastipool 要提供的能力。
原有动态栈 API 也接到这套系统池。遇到 MMU 用户栈时，虚拟地址虽然连续，
后面的物理页可以不连续，分配和释放按映射管理。 [线程池实现][pool] · [弹性对象池][elastipool]

### B 的函数返回后，为什么还不能立即把栈给别的线程

B 的入口函数返回时，C11 的入口包装接住整数返回值，然后调用
`k_thread_exit()`。**此时 B 仍然在自己的栈上运行。** 它先保存结果，
执行需要在本线程运行的退出清理，然后才停止执行。调度器确认这块栈已脱离运行后，
池才有机会安全复用它。

以 TSS（线程专属数据）为例，库注册一个代表「工作缓冲区」的 key，并给这个
key 登记释放函数。A 和 B 可以给同一 key 分别存不同的地址。
B 退出时，内核从 B 的条目中取出 B 的地址并调用析构函数。
如果析构又登记了值，退出逻辑允许有限轮次的重试。C++ 的 `thread_local`
析构则由编译器和 C++ ABI 注册。库可借 TSS 在退出时安排回调，仍需保证
C++ 规定的析构与通知顺序。 [正常退出实现][exit] · [内核 TSS][tss]

A 对 joinable 的 B 调用 join 时会等 B 结束。C11 的 join 可以把保存的整数
交给 A，随后系统按所有权归还池内资源。若 A 提前 detach，B 可以继续运行，
退出后的回收交给系统，A 不能再 join。**「执行退出回调」与「归还控制块和栈」发生在不同阶段。**
前者要用 B 的上下文，后者要等该上下文停稳。这两步接错就会产生
回调丢失、结果被覆盖或过早复用栈的问题。 [线程退出与回收][retire] · [系统线程资源管理][pool]

## B 在等任务时，为什么条件变量要用 futex

在队列例子里，B 持 mutex 检查队列为空，然后让出 mutex。A 此时才能取得锁、
放入任务，最后通知 B。问题出在 B 解锁到真正睡着之间。如果 A 在这段空隙通知，
只扫描现有等待队列会找不到 B。B 随后睡着，队列里明明已有任务。

4.5 的 C11 包装把这个问题交给 pthread 条件变量解决。抽出来的公共同步层要自己
守住同样的等待协议。**futex 的作用是根据一个内存值决定要不要睡。**
调用者告诉内核「这个原子值还等于我刚才看到的数，才让我睡」。内核在等待的路径上
核对值并安排入队。值已经变了就返回，让调用者重新判断。
这样锁没争用时可在对象自己的原子字段上完成加锁，有争用才走内核等待。futex
也被移进通用多线程构建，所以 supervisor 固件能使用。 [futex 等待实现][futex] · [系统 mutex][sys-mutex]

用实际的条件变量序号走一遍。假定序号是 7，当前没有别的等待者。

1. B 在锁内看见队列为空，记下序号 7，释放 mutex，准备按 7 等待。
2. A 拿锁放入任务，然后通知。B 若已入队，A 可直接唤醒它。B 若还没入队，
   这次通知会把序号推进到 8。
3. B 稍后进 futex wait 时，如果带的是 7 而当前是 8，就直接返回。
   B 重新拿 mutex、再检查队列。这时便能看到 A 放进去的任务。

普通锁、递归锁和错误检查锁需要的状态不同。无争用的普通锁只需用原子操作
认领空闲状态。递归和错误检查还要知道持有者。对实时任务，有竞争时还可以选择
优先级继承，临时提高持锁线程的优先级，避免它被中优先级工作一直压住，导致高
优先级等待者迟迟拿不到锁。一次性初始化 `call_once()` 也采用类似安排，一个
线程完成初始化，其他线程等状态从「进行中」变成「完成」。 [条件变量实现][sys-condvar] · [系统 mutex][sys-mutex] · [一次性初始化][pool]

定时等待还有一个共用问题。A 在第 100 ms 开始最多等 500 ms，原截止点就是
第 600 ms。中途醒来第 250 ms 又要继续等，下一次只能用剩下的 350 ms。
时间点 helper 保存截止点，再计算每一次等待的剩余时间。绝对 `timespec`
还要区分使用日历时间还是 uptime。部分内核接口进一步直接使用绝对 tick，
避免算完相对时长以后被抢占，又把那段相对时长完整等一遍。 [时间换算][time]

## 为什么还要加 signal

队列里的「有任务」是 A 和 B 事先约定好的共享条件。B 等在对应的条件变量上，
A 改了条件后发通知。如果 B 此时在另一个调用里睡眠，比如长时间休眠或等待 I/O，
普通的条件变量通知就缺少一个共同的入口。移植过来的软件可能希望用
`SIGINT`、`SIGTERM` 或自定义信号把某种事件告知目标，并让目标在 handler
里响应。它需要知道目标是谁、是否暂时屏蔽该信号、什么时候能执行 handler、
之前阻塞的调用应该提前返回还是继续。

在固定的 4.5 基线上，POSIX 已有 `sigset_t` 等接口，不过 `kill()`、
`sigaction()` 等入口还会返回 `ENOSYS`。因此，给现有接口起好名字还不够，
内核必须知道某个线程有待处理的信号，并和调度、阻塞与 syscall 返回配合。
Chris 加的是这个内核机制，再由 libc 接出 `signal()` 和 `raise()` 等入口。
ISO C 也规定了信号中断 `thrd_sleep()` 时应有的返回语义。
产品只启用正常的 C11 线程与同步时，这组信号功能可以关掉。 [4.5 的信号接口][old-signal] · [ISO C11 草案，第 7.26.5.7 节][c11]

### A 给 B 发一次信号，内核里具体发生什么

假定固件已经打开信号支持，配置的信号范围包含 `K_SIG_USR1`。B 为它注册一个
只记录事件的 handler，并保持该信号未被屏蔽。B 再调用
`sys_clock_nanosleep()` 等 500 ms，指定 `SYS_TIMER_NO_RESTART`。到第
100 ms，A 用内核的 `k_sig_queue()` 把信号发给 B。这里使用的是当前集成树
中指向线程的目标句柄。

```mermaid
sequenceDiagram
    participant A as 线程 A
    participant K as 内核与调度器
    participant B as 线程 B
    B->>K: 注册 handler，进入可中断的 500 ms 睡眠
    A->>K: 第 100 ms 向 B 排队 K_SIG_USR1
    Note over K: 保存给 B 的信号，检查 B 的掩码和等待状态
    K-->>B: 结束睡眠，B 重新成为可运行线程
    Note over B: B 获得 CPU 后，在自己的上下文执行 handler
    B->>K: handler 返回，恢复信号掩码
    K-->>B: sleep 返回 -EINTR，可取剩余时长
```

1. **B 登记本次等待可以被信号打断。** 睡眠入口先记录这一状态并检查有无已经
   可交付的信号，再进入实际睡眠。这样，信号早于这次等待到达时，B 不会再按
   一个空队列的假设睡下去。
2. **A 发送时，内核先保存事件。** `k_sig_queue()` 检查信号号和目标，
   需要时核对权限。它从有界槽位取出一项，写进目标 B、信号号和附带值，
   把槽位索引放入环形队列，并增加 B 的待处理计数。A 成功排队后，B 的
   handler 可能还没运行。B 若屏蔽了这个信号，它可以留在待处理状态，稍后
   解除屏蔽并到达交付点才处理。
3. **调度器让可中断的等候提前结束。** B 已在可中断的等待里，内核会取消
   对应的等待或睡眠超时，使 B 可以重新被调度。还有一个容易漏掉的时机。
   如果 A 在 B 登记「可中断」之后、真正入队之前送来信号，调度器会记下
   中断状态，B 的挂起入口看到这个状态就不再入队。普通等待能否被信号结束，
   取决于具体接口有没有加入这套协议。
4. **B 自己执行处理函数。** B 重新获得 CPU 后，内核从待处理事件中取得 B
   没有屏蔽的那一项，查找该信号的处理方式，切换到 handler 使用的掩码。
   在这个例子里运行的是 B 注册的函数。对于 supervisor 线程，可以在相应
   等待和系统调用处理点从 B 的上下文调用它。对于用户线程，需要先改造返回
   用户态的现场，再由 B 在用户态运行同一个处理步骤。
5. **B 从原来的 sleep 返回。** 例子明确选择不重启，handler 结束后
   `sys_clock_nanosleep()` 返回 `-EINTR`。如果调用者提供剩余时间指针，
   内核根据原截止点计算剩余量。若该调用允许重启、handler 也带有
   `K_SIG_SA_RESTART`，就可以继续等到原来的第 500 ms。内核线程可以在
   原函数中继续等待，用户线程按下面的返回机制重新进入原 syscall。

这里的 **待处理、可运行、handler 已执行** 是三个不同的时刻。队列负责记住事件，
调度器负责给 B 运行机会，交付逻辑负责选择何时让 B 执行 handler。
例如 B 正在运行普通计算时，信号可先留在待处理队列，等到支持的交付点再处理。
[发送与待处理队列][sig-queue] · [调度器中断等待][sig-wake] · [可中断睡眠][sig-sleep]

### 为什么用户态 signal 会改到架构代码

系统调用返回时，CPU 需要知道回到用户代码的哪条指令。这个地址是 PC。
保存的现场还有栈指针、寄存器和标志。若目标 B 要先执行 handler，内核须保存原
现场，把返回地址暂时改成一段用户态入口，称为 **trampoline**。这样 handler
在 B 的用户权限下执行。处理函数完成后，trampoline 通过 `k_sig_return()` 交回控制，内核恢复
原现场和信号掩码。handler 收到的公开 `k_sig_ucontext` 在这里主要提供
原掩码，寄存器现场由架构层另存。 [信号返回与上下文恢复][sig-return]

同样的机制每个架构要接一次，因为寄存器、异常帧和 syscall 入口各不相同。
重启调用时还要找到原始参数，因为原调用的返回值可能已覆盖第一个参数。例如
RISC-V 保存原 `a0`，重启前恢复并让 PC 指回 `ECALL`。Cortex-M 则恢复
入口参数后重新进入 syscall 分发。共同目标是让这个调用按原参数和截止时间继续。
[RISC-V 重启][arch-sig] · [Cortex-M syscall 返回][arm-restart]

有了这条返回路径，另一类事件也可复用它。若启用了用户态故障转信号，CPU
在 B 执行非法指令等操作时先把控制权交给现有异常处理。架构把硬件原因译为
`SIGILL` 等信号，再交给通用 fault 路径。该路径决定执行 handler 或采用默认终止，
并处理 handler 返回后的终止，避免让线程继续执行同一条故障指令。这个功能依赖
userspace 和架构支持。关掉内核信号时，CPU 故障仍走 Zephyr 原有的故障处理。
[通用 fault 处理][sig-fault]

### 取消和正常退出为什么也碰到同一文件

如果某个接口允许取消 B，它需要把请求留给目标，而 B 需要在取消点或支持的
返回路径里执行自己的清理。这个「在目标线程的正确上下文运行」的需求和
signal handler 类似，所以当前实现共用返回 hook。原生取消本身通过
`k_thread_cancel()` 设置目标的 pending 状态。它执行时写入取消结果，并进入
teardown。普通的 `thrd_exit()` 保存应用结果，通过同一个 teardown 执行启用
的清理，再结束线程。TSS 的正常退出析构有自己的配置。这样能理解为何关掉
signal 时普通退出仍可用，源码上的取消补丁却会引用 signal 定义和返回文件。
[取消与正常退出配置][cancel-kconfig] · [正常退出实现][exit]

## 为什么改动会从 libc 扩展到内核和架构

直接改 `thrd_create()` 的一行调用只能改变入口。新的入口需要系统资源池，
退出需要内核提供结果和 TSS，条件变量需要有可靠的 futex 等待。把 signal
也纳入时，还要覆盖等待被打断和切回用户态。按功能看，改动大致落在这些位置。

| 改到的位置 | 在整条路径里解决的问题 |
| --- | --- |
| libc 和头文件 | 把 `<threads.h>` 从 pthread 接到公共底座。启用信号时，再把 ISO C 的 `signal()`、`raise()` 与 `abort()` 行为接到内核投递。 |
| 线程和资源池 | 创建时同时取得控制块与栈，处理中途失败。在退出线程上下文执行清理，最终按 join 或 detach 安全归还。 |
| 调度、同步和时钟 | 让 futex 在纯内核态也可用，给 mutex、条件变量和 once 共用。等待者能被正确唤醒，定时重试共用原截止点。 |
| 信号与架构 | 保存待处理事件，处理掩码、可中断等待和返回 hook。用户态投递、故障转换及重启需要 CPU 现场适配。 |
| 4.5 兼容和通用前置 | 补用户线程权限索引回收、MMU 栈映射、syscall 参数传递和原子类型宽度等基础问题。例如 64 位 futex 的 expected 值需要用完整机器字。 |

文中的「原先」指 Zephyr 4.5 维护分支的 `703cc753df4e`。「本系列」指
Chris 的 `posix-next` 快照 `6d4155ad16` 在该维护分支上的集成。
Chris 邮件列出的 47 个补丁文件已经纳入。集成提交另外记录了 4 个 POSIX
配置与头文件前置文件，以及 10 个补齐 Arm64、RISC-V 和信号上下文的文件。
例如邮件合列在 ARM 下的 Arm64 trampoline，在固定快照中有独立文件。
上述数字用于核对集成范围，具体改动可顺着集成提交里的来源清单查看。
[固定 manifest][manifest] · [完整来源清单][integration] · [Arm64 补充文件][arm64]

## 对我们目前的静态 C++ 意味着什么

**固件配置上，线程和同步可以先开，signal 可以先关。**
集成树的 `COMMON_LIBC_THRD` 依赖 `SYS_THREAD`，并选择线程结果、
detach 和 TSS。它没有选择 `SIGNAL`。只要没有另外开启会选中 signal 的
功能，例如 `posix-next` 的 `POSIX_SIGNALS`，即可关闭内核信号。
最后以生成的 `.config` 为准。 [C11 配置依赖][new-kconfig] · [posix-next 的信号配置][posix-signal-config]

**补丁合入顺序上，功能关掉和文件从源码树里省去是两件事。**
这份树已包含 signal 声明和返回 hook，所以 Kconfig 可以关闭对应功能。
直接从这批补丁剔除 signal、架构接入及相关前置后，保留下来重放的
30 个补丁里有 8 个冲突。比如正常 `k_thread_exit()` 与取消和信号返回
在同一个补丁引入，系统线程池的补丁也改到了 signal 的线程查找。
若要把 signal 留到后面的 PR，应先让正常退出、TSS、资源池和同步成为不引用
这些信号改动的一条可独立构建的序列。此前的配置测试验证的是完整集成树。

| 此前在 4.5 集成树运行的验证 | 结果 |
| --- | --- |
| 关闭 signal、POSIX 和 userspace 的 C11 线程与同步 | Cortex-M 和 RISC-V 32 SMP 合计 42 项通过 |
| 同一配置下的静态 libc++ 冒烟 | Cortex-M 上 GCC 14.3 和 Clang 19.1 通过，另验证了 Picolibc module 配置 |
| 开启信号的现有内核测试 | Arm、Arm64、RISC-V、x86-64 合计 44 项通过 |

这些结果验证了正常路径。下面几个边界仍影响交付判断。

- **C++ 退出顺序。** 定向测试让 B 调用 `promise.set_value_at_thread_exit()`，
  然后故意把 B 暂停在一个 `thread_local` 对象的析构里。A 此时查询 future，
  已看到结果就绪。C++ 要求这些对象先析构完成。4.5 集成树和 Chris 的原始
参考树均复现了提前就绪。
  因此，退出回调能执行之后，还要核对语言析构和 libc++ 通知的先后。
  [C++ future 语义][future]
- **动态栈与 userspace。** 溢出尺寸被栈分配器接受并触发池泄漏检查，
  参考树也复现。4.5 集成树另外在 Cortex-M 的 userspace 栈用例触发
  MPU 特权栈边界断言。后续需要校验分配长度与用户、特权栈的边界。
- **定时接口语义。** 源码上，`k_condvar_init_ext()` 的时钟选项会被基础
  初始化写回 REALTIME。这条是内核 `k_condvar` 路径。C11 前端另有
  `thrd_sleep()` 把底层非零结果映射成 `thrd_error`，须核对标准要求的
  中断返回 `-1` 和其他失败的负值。两点是代码审阅项。
  [内核条件变量][k-condvar] · [C11 sleep 实现][new-thrd] · [ISO C11 草案][c11]
- **预编译库的边界。** libc++ 编译时会用 `mtx_t`、`cnd_t` 和
  `once_flag` 的尺寸与对齐。它们在这版直接采用 Zephyr 的对象类型，
  所以 UBE 发布库和固件构建需要核对头文件、配置和布局。此前的冒烟用的是
  本地源码构建，UBE 预编译包与目标硬件仍待验证。 [线程类型定义][types]

对第一阶段，优先验收 A 创建 B、B 可正确等待与退出、A 能 join 或由系统回收
detached 线程。Signal 有独立的验收路径，从 A 能登记事件开始，到 B
能在正确权限下执行 handler，并按原调用的语义返回。开启 userspace 的产品
还需要在目标架构验证返回现场和栈保护。

[old-kconfig]: https://github.com/zephyrproject-rtos/zephyr/blob/703cc753df4e4e1a6a7c000a38f7443a7454229c/lib/libc/common/Kconfig
[old-thrd]: https://github.com/zephyrproject-rtos/zephyr/blob/703cc753df4e4e1a6a7c000a38f7443a7454229c/lib/libc/common/source/thrd/thrd.c
[new-thrd]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/lib/libc/common/source/thrd/thrd.c
[rfc]: https://github.com/zephyrproject-rtos/zephyr/issues/123411
[pool]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/lib/os/thread.c
[elastipool]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/include/zephyr/sys/elastipool.h
[exit]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/thread_exit.c
[tss]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/tss.c
[retire]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/thread.c#L1713
[futex]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/userspace/futex.c#L192-L225
[sys-mutex]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/sys/mutex.c
[sys-condvar]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/sys/condvar.c#L65-L145
[time]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/lib/utils/timeutil.c
[old-signal]: https://github.com/zephyrproject-rtos/zephyr/blob/703cc753df4e4e1a6a7c000a38f7443a7454229c/subsys/portability/posix/options/signal.c#L168-L191
[c11]: https://www.open-std.org/jtc1/sc22/wg14/www/docs/n1570.pdf#page=403
[sig-queue]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/signal.c#L453-L569
[sig-wake]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/sched.c#L477-L553
[sig-sleep]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/lib/os/clock.c#L158-L231
[sig-return]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/return_hook.c
[arch-sig]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/arch/riscv/core/signal.c
[arm-restart]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/arch/arm/core/userspace.S
[sig-fault]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/signal.c#L1105-L1191
[cancel-kconfig]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/Kconfig#L252-L309
[manifest]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/west.yml
[integration]: https://github.com/jinmingQC/zephyr/commit/bfa083d2d62322db2d70f730fb94739998cac18c
[arm64]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/zephyr/patches/zephyr/user-signals-arm64.patch
[new-kconfig]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/lib/libc/common/Kconfig#L115-L123
[posix-signal-config]: https://github.com/cfriedt/posix-next/blob/6d4155ad169f73c387eb494c0c36020499e9f2b0/lib/posix/signals/Kconfig
[future]: https://eel.is/c++draft/futures.promise
[k-condvar]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/kernel/condvar.c
[types]: https://github.com/jinmingQC/zephyr/blob/94be262f23aa2753a1690102bb459e0e787913d3/lib/libc/common/include/machine/_threads.h
