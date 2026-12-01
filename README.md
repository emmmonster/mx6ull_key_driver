# i.MX6ULL 按键驱动（短按 / 长按识别）

一个完整的 Linux 字符设备驱动：GPIO 中断 + 内核定时器 + 等待队列 + `poll`，
识别短按与长按，用户态可阻塞读取事件。

## 为什么写这个

网关装在无人值守的配电箱里，**没有屏幕、没有键盘**。设备配网错了、需要恢复出厂时，
现场人员只能操作一颗按键——这就是所有路由器、摄像头、物联网网关都有的 “reset 孔”。

| 操作 | 事件 | 应用层动作 |
|---|---|---|
| 短按（< 5 秒） | `KEY_EVT_SHORT` (1) | 断开 MQTT，立即重连 |
| 长按（≥ 5 秒） | `KEY_EVT_LONG` (2) | 清空缓存目录，进程退出重启（恢复出厂） |

```
按键 KEY0 ──► GPIO1_IO18 ──► GPIO 中断 ──► 定时器/去抖 ──► 事件队列 ──► /dev/mykey
                                                                    ├─ read()  阻塞取事件
                                                                    └─ poll()  可被 select 使用
```

## 硬件与环境

| 项 | 值 |
|---|---|
| 开发板 | 正点原子 i.MX6ULL 阿尔法（Cortex-A7 / 512MB / eMMC 8GB） |
| 内核 | Linux 4.1.15 |
| 按键 | KEY0，接 GPIO1_IO18（全局编号 18），上拉输入，按下为低 |
| 工具链 | `arm-linux-gnueabihf-gcc` 4.9.4（glibc 2.23，与板子一致） |
| 内核源码 | `linux-imx-4.1.15-2.1.0-e48931b1-v2.8` |

## 编译

先准备内核源码树（只需一次）：

```bash
cd <内核源码目录>

# 1. 板级配置
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- imx_alientek_emmc_defconfig

# 2. 模块构建环境
#    HOSTCFLAGS="-fcommon" 给 PC 上跑的工具（dtc）用：
#    GCC 10 起默认 -fno-common，老内核会报 multiple definition of 'yylloc'
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
     HOSTCFLAGS="-fcommon" modules_prepare -j8

# 3. 完整编译一次，生成 Module.symvers
#    板子内核开了 CONFIG_MODVERSIONS，没有这个文件模块会被拒绝：
#    "no symbol version for module_layout"
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
     HOSTCFLAGS="-fcommon" -j8
```

再编译模块和测试程序：

```bash
make -C <内核源码目录> M=$PWD ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules
arm-linux-gnueabihf-gcc -O2 -Wall -o keytest keytest.c
```

产物 `key.ko`、`keytest` 都应是 `ELF 32-bit ... ARM`。

## 加载

出厂内核的 `gpio-keys` 驱动已经绑定了这颗按键，直接 `gpio_request` 会返回 `-EBUSY`。
用 sysfs 把它从驱动上摘下来（重启自动恢复，不改设备树、无变砖风险）：

```bash
echo gpio_keys@0 > /sys/bus/platform/drivers/gpio-keys/unbind
insmod key.ko
dmesg | tail -2
```

期望：

```
mykey: loaded, gpio=18 irq=47 major=247 long=5000ms
```

设备节点 `/dev/mykey` 由 udev/mdev 自动创建；没有的话手动建：

```bash
mknod /dev/mykey c 247 0
```

恢复出厂驱动：

```bash
rmmod key
echo gpio_keys@0 > /sys/bus/platform/drivers/gpio-keys/bind
```

> `rmmod` 前必须先停掉所有持有 `/dev/mykey` 的进程，否则报 `Module key is in use`。

## 使用

```bash
./keytest
```

```
listening on /dev/mykey
  short press (<5s) -> SHORT
  hold 5s           -> LONG

SHORT  (short=1 long=0)
LONG   (short=1 long=1)
```

事件码：`1` = 短按，`2` = 长按。长按在**按住满 5 秒时立即上报**，不必等松手。

## 设计要点

### 中断上下半部

中断里只做三件事：去抖判断、状态更新、唤醒等待队列。不能睡眠
（不能 `kmalloc(GFP_KERNEL)`、`mutex_lock`、`copy_to_user`）。
需要耗时处理或可能阻塞的工作应该丢给工作队列或线程化中断。

### 去抖

机械按键按下瞬间电平会抖动多次。用 `jiffies` 做 20ms 窗口过滤：

```c
if (time_before(now, last_edge_jiffies + msecs_to_jiffies(20)))
    return IRQ_HANDLED;
```

### 长按识别

```c
按下（下降沿） ──► 记下 press_jiffies，mod_timer(5s)
定时器到期     ──► 检查 GPIO 是否仍为低：是 → 投递 LONG
松开（上升沿） ──► timer_pending() 为真 → del_timer，投递 SHORT
                   timer_pending() 为假 → 长按已上报，什么都不做
```

关键在最后两行：**同一次按键不能既算短按又算长按**。用 `timer_pending()` 判断定时器
有没有触发过即可，不需要额外状态变量。

### 事件队列的并发保护

中断上下文和软中断（定时器）上下文都会写队列，它们**不能睡眠**，
所以用自旋锁而不是互斥量：

```c
spin_lock_irqsave(&evt_lock, flags);
...
spin_unlock_irqrestore(&evt_lock, flags);
```

### poll 与 O_NONBLOCK

`poll` 的实现是两半：`poll_wait` 把进程挂到等待队列（不睡眠），返回就绪掩码；
没有就绪位时 VFS 才真正睡眠。中断里的 `wake_up_interruptible` 之后 VFS 会重新调 `poll`。

`read` 必须区分阻塞与非阻塞：

```c
if (filp->f_flags & O_NONBLOCK) {
    if (!pop_event(&evt)) return -EAGAIN;
} else {
    ret = wait_event_interruptible(key_wq, atomic_read(&evt_count) > 0);
    ...
}
```

漏掉这个判断，应用在“以非阻塞方式清空残留事件”时会阻塞住，把后续每个事件都吃掉——
这是本项目最隐蔽的一个 bug，详见下文。

### 释放顺序

必须和注册顺序相反，且 `free_irq` 在最前：

```c
free_irq(key_irq, NULL);      // 先停中断，否则中断可能访问已释放资源
del_timer_sync(&key_timer);   // 等待正在执行的回调结束
...
gpio_free(KEY_GPIO);
```

## 踩过的坑

| 现象 | 根因 | 修复 |
|---|---|---|
| `multiple definition of 'yylloc'` | GCC 10 默认 `-fno-common`，老内核 dtc 有重复定义 | `HOSTCFLAGS="-fcommon"` |
| `no symbol version for module_layout` | 缺 `Module.symvers` | 完整编译一次内核 |
| `'key_init' 类型冲突` | 内核 `linux/key.h` 已有同名声明 | 改名 `mykey_init`（内核是全局符号空间） |
| `TASK_INTERRUPTIBLE 未声明` | `wait.h` 不会自动包含 `sched.h` | `#include <linux/sched.h>` |
| `gpio_request` 返回 `-EBUSY` | 出厂 `gpio-keys` 占着 | sysfs `unbind` 释放 |
| `rmmod: Module key is in use` | 有进程持有 `/dev/mykey` | 先停进程再卸载 |
| **按键有中断但应用收不到** | `read()` 不判断 `O_NONBLOCK`，非阻塞读变成阻塞读，事件被“清空残留”的逻辑吃掉 | 驱动实现非阻塞分支；应用改用 `poll(..., 0)` 探测 |

## 已知限制

- **没有使用 platform driver + 设备树**，GPIO 号硬编码为 18。标准做法是在 `.dts` 里加节点、
  用 `compatible` 匹配、通过 `of_get_named_gpio` 取引脚，换板子只改设备树不改代码。
  补这一块需要修改并重新烧写 dtb。
- 只支持单个按键，没有做多实例。
- 去抖在中断里用 `jiffies` 判断，更严谨的做法是配合定时器做状态机。
- 事件队列满时丢弃新事件（不阻塞中断，这是嵌入式里的常规取舍）。

## 许可

GPL（内核模块必须，`MODULE_LICENSE("GPL")`）。
