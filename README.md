# i.MX6ULL 按键中断驱动

一个完整的 Linux 字符设备驱动示例：GPIO 中断 + 等待队列 + `poll`，用户态可以阻塞等待按键事件。

```
按键 KEY0 ──► GPIO1_IO18 ──► GPIO 中断 ──► 计数 + 唤醒 ──► /dev/mykey ──► read()/poll()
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

先准备内核源码树（只需要做一次）：

```bash
cd <内核源码目录>

# 1. 用板级配置生成 .config
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
     imx_alientek_emmc_defconfig

# 2. 生成模块构建环境
#    HOSTCFLAGS="-fcommon" 是给 PC 上跑的工具（dtc）用的，
#    GCC 10 起默认 -fno-common，老内核会报 multiple definition
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
     HOSTCFLAGS="-fcommon" modules_prepare -j8

# 3. 完整编译一次，生成 Module.symvers
#    板子内核开了 CONFIG_MODVERSIONS，没有这个文件模块会被拒绝加载：
#    "no symbol version for module_layout"
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
     HOSTCFLAGS="-fcommon" -j8
```

再编译模块和测试程序：

```bash
cd key

make -C <内核源码目录> M=$PWD ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules

arm-linux-gnueabihf-gcc -O2 -Wall -o keytest keytest.c
```

产物：`key.ko`、`keytest`，两个都应该是 `ELF 32-bit ... ARM`。

## 加载

**出厂内核里的 `gpio-keys` 驱动已经绑定了这颗按键**，直接 `gpio_request` 会返回 `-EBUSY`。
先把它从驱动上摘下来（重启后自动恢复）：

```bash
echo gpio_keys@0 > /sys/bus/platform/drivers/gpio-keys/unbind
insmod key.ko
dmesg | tail -3
```

期望：

```
mykey: loaded, gpio=18 irq=47 major=247
```

设备节点会自动创建（依赖 udev/mdev）。没有的话手动建：

```bash
mknod /dev/mykey c 247 0
```

恢复出厂驱动：

```bash
rmmod key
echo gpio_keys@0 > /sys/bus/platform/drivers/gpio-keys/bind
```

## 验证

```bash
./keytest
```

按一次 KEY0，输出：

```
waiting for key on /dev/mykey (Ctrl-C to quit)
key event: +1 (total 1)
key event: +1 (total 2)
```

同时内核日志：

```
mykey: irq, level=0, events=1     ← 按下
mykey: irq, level=1, events=1     ← 松开
```

按一次产生两个中断，因为申请的是双边沿触发（`IRQF_TRIGGER_FALLING | IRQF_TRIGGER_RISING`），
这样可以同时观察按下和松开。只统计按下的话改成 `IRQF_TRIGGER_FALLING` 即可。

## 设计要点

**中断上下半部**

中断处理里只做三件事：去抖判断、计数、唤醒等待队列。不能睡眠
（不能 `kmalloc(GFP_KERNEL)`、`mutex_lock`、`copy_to_user`），
所以耗时或可能阻塞的工作必须丢给工作队列/线程化中断。

**等待队列与 poll**

- `read()` 用 `wait_event_interruptible` 阻塞，无事件时进程睡眠、不占 CPU
- `poll()` 先 `poll_wait` 把自己挂到队列上，再返回就绪掩码；没有就绪位时 VFS 才真正睡眠
- 中断里的 `wake_up_interruptible` 唤醒后，VFS 会重新调 `poll()`

**软件去抖**

机械按键按下瞬间电平会抖动多次，用 `jiffies` 做 20ms 窗口过滤：

```c
if (time_before(now, last_jiffies + msecs_to_jiffies(20)))
    return IRQ_HANDLED;
```

**并发保护**

中断上下文和进程上下文共享事件计数，用 `atomic_t`：

```c
atomic_inc(&key_events);              // 中断里
val = atomic_xchg(&key_events, 0);    // read 里取走并清零
```

**释放顺序**

必须和注册顺序相反，`free_irq` 放在最前面——否则中断还可能进来访问已经释放的资源。

## 踩过的坑

| 现象 | 原因 | 解决 |
|---|---|---|
| `multiple definition of 'yylloc'` | GCC 10 默认 `-fno-common`，老内核 dtc 有重复定义 | `HOSTCFLAGS="-fcommon"` |
| `no symbol version for module_layout` | 缺 `Module.symvers` | 完整编译一次内核 |
| `'key_init' 类型冲突` | 内核 `linux/key.h` 已有同名声明 | 改名 `mykey_init`，内核是全局符号空间 |
| `TASK_INTERRUPTIBLE 未声明` | `wait.h` 不会自动包含 `sched.h` | `#include <linux/sched.h>` |
| `gpio_request` 返回 `-EBUSY` | 出厂 `gpio-keys` 占着 | sysfs `unbind` 释放 |
| 按了按键但没反应 | 板子边缘 RESET 和 KEY0 相邻 | 认丝印，别按 RESET |

## 已知限制

- **没有使用 platform driver + 设备树**，GPIO 号是硬编码的 18。
  标准做法是在 `.dts` 里加节点、用 `compatible` 匹配、通过 `of_get_named_gpio` 取引脚，
  这样换板子只改设备树不改代码。补这一块需要修改并重新烧写 dtb。
- 只支持一个按键，没有做多设备实例。
- 去抖在中断里用 `jiffies` 判断，更严谨的做法是配合定时器做状态机。

## 许可

GPL（内核模块必须，`MODULE_LICENSE("GPL")`）。
