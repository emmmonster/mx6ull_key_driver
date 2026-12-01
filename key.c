/*
 * mykey —— i.MX6ULL 按键驱动（短按 / 长按识别）
 *
 * 场景：无屏物联网网关的现场维护入口
 *   短按            重新连接 broker
 *   长按 5 秒        清空配置与缓存，恢复出厂并重启
 *
 * 用户态通过 /dev/mykey 读取事件码：
 *   KEY_EVT_SHORT (1)  短按
 *   KEY_EVT_LONG  (2)  长按（按住超过 5 秒，按住瞬间就上报，不必等松手）
 *
 * 内核技术点：
 *   - 字符设备注册（alloc_chrdev_region + cdev + class_create）
 *   - GPIO 申请与中断（gpio_to_irq + request_irq，双边沿）
 *   - 中断去抖：20ms 窗口内重复边沿直接丢弃
 *   - 内核定时器：按下时启动 5 秒定时器，到期仍按着就是长按
 *   - 工作队列：本驱动没用到（定时器已够），但注释里说明了何时需要
 *   - 事件环形队列 + 自旋锁：中断/定时器上下文与进程上下文共享
 *   - 等待队列 + poll：read 阻塞，poll 可被 select 使用
 *   - 释放顺序：free_irq / del_timer_sync 必须在最前面
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/poll.h>
#include <linux/jiffies.h>
#include <linux/atomic.h>
#include <linux/spinlock.h>

#define DEV_NAME        "mykey"

/* 按键 GPIO 全局编号，来自 /sys/kernel/debug/gpio */
#define KEY_GPIO        18

#define DEBOUNCE_MS     20      /* 机械抖动的过滤窗口 */
#define LONG_PRESS_MS   5000    /* 超过这个时长算长按 */

/* 事件码，和用户态约定 */
#define KEY_EVT_SHORT   1
#define KEY_EVT_LONG    2

#define EVT_QUEUE_LEN   16

static dev_t            key_devno;
static struct cdev      key_cdev;
static struct class    *key_class;
static int              key_irq;

/* 事件环形队列：中断/定时器写，read 读 */
static u8               evt_buf[EVT_QUEUE_LEN];
static int              evt_head;
static int              evt_tail;
static spinlock_t       evt_lock;
static atomic_t         evt_count = ATOMIC_INIT(0);

static wait_queue_head_t key_wq;

/* 定时器：按下时启动，到期检查是否还按着 */
static struct timer_list key_timer;

/* 去抖与按下时刻 */
static unsigned long    last_edge_jiffies;
static unsigned long    press_jiffies;

/* ---------------- 事件队列 ---------------- */

/*
 * 为什么这里必须用自旋锁而不是互斥量？
 *   调用者可能是中断上下文或软中断（定时器）上下文，它们不能睡眠，
 *   而 mutex_lock 会睡眠。自旋锁只忙等，不睡眠，所以中断里能用。
 */
static void push_event(u8 evt)
{
    unsigned long flags;
    int next;

    spin_lock_irqsave(&evt_lock, flags);

    next = (evt_head + 1) % EVT_QUEUE_LEN;
    if (next != evt_tail) {         /* 队列满就丢弃新事件 */
        evt_buf[evt_head] = evt;
        evt_head = next;
        atomic_inc(&evt_count);
    }

    spin_unlock_irqrestore(&evt_lock, flags);

    /* 唤醒所有阻塞在 read/poll 上的进程 */
    wake_up_interruptible(&key_wq);
}

static int pop_event(u8 *out)
{
    unsigned long flags;
    int ok = 0;

    spin_lock_irqsave(&evt_lock, flags);
    if (evt_tail != evt_head) {
        *out = evt_buf[evt_tail];
        evt_tail = (evt_tail + 1) % EVT_QUEUE_LEN;
        atomic_dec(&evt_count);
        ok = 1;
    }
    spin_unlock_irqrestore(&evt_lock, flags);

    return ok;
}

/* ---------------- 定时器：长按判定 ---------------- */

/*
 * 定时器回调运行在软中断上下文，同样不能睡眠。
 * 这里只做两件事：确认当前还按着、投递长按事件。
 */
static void key_timer_fn(unsigned long data)
{
    (void)data;

    if (gpio_get_value(KEY_GPIO) == 0) {     /* 0 = 按下 */
        pr_info("mykey: long press\n");
        push_event(KEY_EVT_LONG);
    }
}

/* ---------------- 中断处理 ---------------- */

static irqreturn_t key_isr(int irq, void *dev_id)
{
    unsigned long now = jiffies;
    int level;

    (void)irq;
    (void)dev_id;

    level = gpio_get_value(KEY_GPIO);

    /* 去抖：机械按键按下瞬间电平会抖几下，20ms 内的后续边沿全部忽略 */
    if (time_before(now, last_edge_jiffies + msecs_to_jiffies(DEBOUNCE_MS))) {
        return IRQ_HANDLED;
    }
    last_edge_jiffies = now;

    if (level == 0) {
        /* 按下：记下时刻，启动长按定时器 */
        press_jiffies = now;
        mod_timer(&key_timer, now + msecs_to_jiffies(LONG_PRESS_MS));
    } else {
        /*
         * 松开：如果定时器还在（说明没按够 5 秒），就是短按。
         * 如果定时器已经触发过（timer_pending 为假），长按事件已经上报，
         * 这里什么都不做，避免同一次按键上报两个事件。
         */
        if (timer_pending(&key_timer)) {
            del_timer(&key_timer);
            if (time_before(press_jiffies + msecs_to_jiffies(DEBOUNCE_MS), now)) {
                pr_info("mykey: short press\n");
                push_event(KEY_EVT_SHORT);
            }
        }
    }

    return IRQ_HANDLED;
}

/* ---------------- 文件操作 ---------------- */

static ssize_t key_read(struct file *filp, char __user *buf,
                        size_t len, loff_t *off)
{
    u8 evt;
    int ret;

    (void)off;

    if (len < sizeof(u8)) {
        return -EINVAL;
    }

    /*
     * 必须区分阻塞和非阻塞两种模式。
     *
     * 应用层做"清空残留事件"时会用 O_NONBLOCK 打开，
     * 如果不判断这个标志就调用 wait_event_interruptible，
     * read 会一直阻塞在那里，把后续每一个事件都吃掉 ——
     * 表现就是"驱动能识别按键，但应用永远收不到"。
     */
    if (filp->f_flags & O_NONBLOCK) {
        if (!pop_event(&evt)) {
            return -EAGAIN;
        }
    } else {
        /* 阻塞模式：没有事件就睡在这里，直到中断或定时器唤醒 */
        ret = wait_event_interruptible(key_wq, atomic_read(&evt_count) > 0);
        if (ret) {
            return -ERESTARTSYS;
        }

        if (!pop_event(&evt)) {
            return -EAGAIN;
        }
    }

    if (copy_to_user(buf, &evt, sizeof(evt))) {
        return -EFAULT;
    }
    return sizeof(evt);
}

static unsigned int key_poll(struct file *filp, poll_table *wait)
{
    unsigned int mask = 0;

    poll_wait(filp, &key_wq, wait);

    if (atomic_read(&evt_count) > 0) {
        mask |= POLLIN | POLLRDNORM;
    }
    return mask;
}

static int key_open(struct inode *inode, struct file *filp)
{
    (void)inode;
    (void)filp;
    return 0;
}

static int key_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    (void)filp;
    return 0;
}

static const struct file_operations key_fops = {
    .owner   = THIS_MODULE,
    .open    = key_open,
    .release = key_release,
    .read    = key_read,
    .poll    = key_poll,
};

/* ---------------- 模块加载 / 卸载 ---------------- */

static int __init mykey_init(void)
{
    int ret;

    init_waitqueue_head(&key_wq);
    spin_lock_init(&evt_lock);
    setup_timer(&key_timer, key_timer_fn, 0);

    ret = gpio_request(KEY_GPIO, DEV_NAME);
    if (ret) {
        pr_err("mykey: gpio_request(%d) 失败 %d\n", KEY_GPIO, ret);
        pr_err("mykey: 若被出厂驱动占用，先执行：\n");
        pr_err("mykey:   echo gpio_keys@0 > /sys/bus/platform/drivers/gpio-keys/unbind\n");
        return ret;
    }

    ret = gpio_direction_input(KEY_GPIO);
    if (ret) {
        pr_err("mykey: gpio_direction_input 失败 %d\n", ret);
        goto err_gpio;
    }

    key_irq = gpio_to_irq(KEY_GPIO);
    if (key_irq < 0) {
        pr_err("mykey: gpio_to_irq 失败 %d\n", key_irq);
        ret = key_irq;
        goto err_gpio;
    }

    ret = request_irq(key_irq, key_isr,
                      IRQF_TRIGGER_FALLING | IRQF_TRIGGER_RISING,
                      DEV_NAME, NULL);
    if (ret) {
        pr_err("mykey: request_irq(%d) 失败 %d\n", key_irq, ret);
        goto err_gpio;
    }

    ret = alloc_chrdev_region(&key_devno, 0, 1, DEV_NAME);
    if (ret) {
        pr_err("mykey: alloc_chrdev_region 失败 %d\n", ret);
        goto err_irq;
    }

    cdev_init(&key_cdev, &key_fops);
    key_cdev.owner = THIS_MODULE;
    ret = cdev_add(&key_cdev, key_devno, 1);
    if (ret) {
        pr_err("mykey: cdev_add 失败 %d\n", ret);
        goto err_region;
    }

    key_class = class_create(THIS_MODULE, DEV_NAME);
    if (IS_ERR(key_class)) {
        ret = PTR_ERR(key_class);
        pr_err("mykey: class_create 失败 %d\n", ret);
        goto err_cdev;
    }

    if (IS_ERR(device_create(key_class, NULL, key_devno, NULL, DEV_NAME))) {
        pr_err("mykey: device_create 失败\n");
        ret = -ENODEV;
        goto err_class;
    }

    pr_info("mykey: loaded, gpio=%d irq=%d major=%d long=%dms\n",
            KEY_GPIO, key_irq, MAJOR(key_devno), LONG_PRESS_MS);
    return 0;

err_class:
    class_destroy(key_class);
err_cdev:
    cdev_del(&key_cdev);
err_region:
    unregister_chrdev_region(key_devno, 1);
err_irq:
    free_irq(key_irq, NULL);
err_gpio:
    gpio_free(KEY_GPIO);
    return ret;
}

static void __exit mykey_exit(void)
{
    /*
     * 顺序很关键：
     *   1. 先停中断 —— 否则中断还可能进来往队列里写
     *   2. 再删定时器 —— del_timer_sync 会等待正在执行的回调结束
     *   3. 最后释放设备号、GPIO
     */
    free_irq(key_irq, NULL);
    del_timer_sync(&key_timer);

    device_destroy(key_class, key_devno);
    class_destroy(key_class);
    cdev_del(&key_cdev);
    unregister_chrdev_region(key_devno, 1);

    gpio_free(KEY_GPIO);

    pr_info("mykey: unloaded\n");
}

module_init(mykey_init);
module_exit(mykey_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("hcm");
MODULE_DESCRIPTION("i.MX6ULL key driver: short/long press with irq + timer + poll");
