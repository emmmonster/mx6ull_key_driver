/*
 * mykey —— i.MX6ULL 按键字符设备驱动
 *
 * 功能：
 *   /dev/mykey        字符设备
 *   read()            阻塞等待一次按键，返回按键次数
 *   poll()            支持 select/poll，可被中断唤醒
 *
 * 涉及的内核知识点：
 *   1. 字符设备注册（alloc_chrdev_region + cdev + class_create）
 *   2. GPIO 申请与方向设置
 *   3. 中断申请：gpio_to_irq + request_irq
 *   4. 中断上下半部：这里中断里只做最小工作，唤醒等待队列
 *   5. 等待队列：wait_event_interruptible / wake_up_interruptible
 *   6. 并发保护：中断和进程上下文共享计数器，用原子变量
 *   7. 软件去抖：机械按键会抖动，20ms 内的重复中断直接丢弃
 *
 * 编译：见同目录 Kbuild
 * 加载：insmod key.ko
 * 卸载：rmmod key
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/sched.h>    /* TASK_INTERRUPTIBLE、schedule() */
#include <linux/poll.h>
#include <linux/jiffies.h>
#include <linux/atomic.h>

#define DEV_NAME    "mykey"

/*
 * 按键接在 GPIO1_IO18，也就是全局编号 18。
 * 这个值来自板子上的 /sys/kernel/debug/gpio，用之前先确认：
 *     cat /sys/kernel/debug/gpio | grep gpio-18
 * 如果那个 GPIO 被出厂驱动占着，先解绑：
 *     echo gpio_keys@0 > /sys/bus/platform/drivers/gpio-keys/unbind
 */
#define KEY_GPIO    18

#define DEBOUNCE_MS 20

static dev_t            key_devno;
static struct cdev      key_cdev;
static struct class    *key_class;
static int              key_irq;

/* 中断里累加，read() 里取走并清零 */
static atomic_t         key_events = ATOMIC_INIT(0);

/* 等待队列：read/poll 阻塞在这里，中断负责唤醒 */
static wait_queue_head_t key_wq;

/* 去抖用，记录上一次中断的时间 */
static unsigned long     last_jiffies;

/* ---------------- 中断处理 ---------------- */
/*
 * 上半部只做最紧急的事：去抖、计数、唤醒。
 * 不能在这里睡眠（不能 kmalloc(GFP_KERNEL)、不能 mutex_lock、不能 copy_to_user）。
 */
static irqreturn_t key_isr(int irq, void *dev_id)
{
    unsigned long now = jiffies;

    (void)irq;
    (void)dev_id;

    /* 软件去抖：机械按键按下瞬间电平会抖动几次，20ms 内的忽略 */
    if (time_before(now, last_jiffies + msecs_to_jiffies(DEBOUNCE_MS))) {
        return IRQ_HANDLED;
    }
    last_jiffies = now;

    atomic_inc(&key_events);

    /* 唤醒所有阻塞在 read/poll 上的进程 */
    wake_up_interruptible(&key_wq);

    pr_info("mykey: irq, level=%d, events=%d\n",
            gpio_get_value(KEY_GPIO), atomic_read(&key_events));
    return IRQ_HANDLED;
}

/* ---------------- 文件操作 ---------------- */

static ssize_t key_read(struct file *filp, char __user *buf,
                        size_t len, loff_t *off)
{
    int val;
    int ret;

    (void)filp;
    (void)off;

    if (len < sizeof(int)) {
        return -EINVAL;
    }

    /*
     * 没有事件就睡在这里，直到被中断唤醒。
     * wait_event_interruptible 返回非 0 表示被信号打断（比如 Ctrl-C）。
     */
    ret = wait_event_interruptible(key_wq, atomic_read(&key_events) > 0);
    if (ret) {
        return -ERESTARTSYS;
    }

    /* 取走计数并清零，避免重复上报 */
    val = atomic_xchg(&key_events, 0);

    if (copy_to_user(buf, &val, sizeof(val))) {
        return -EFAULT;
    }
    return sizeof(val);
}

/*
 * poll 的实现分两半：
 *   poll_wait 把当前进程挂到等待队列上（此时不睡眠）
 *   返回就绪掩码，VFS 看到没有就绪位才会真正睡眠
 * 中断里 wake_up_interruptible 之后，VFS 会再次调用 poll。
 */
static unsigned int key_poll(struct file *filp, poll_table *wait)
{
    unsigned int mask = 0;

    poll_wait(filp, &key_wq, wait);

    if (atomic_read(&key_events) > 0) {
        mask |= POLLIN | POLLRDNORM;
    }
    return mask;
}

static int key_open(struct inode *inode, struct file *filp)
{
    (void)inode;
    (void)filp;
    pr_info("mykey: opened\n");
    return 0;
}

static int key_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    (void)filp;
    pr_info("mykey: released\n");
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

    /* 1. 申请 GPIO */
    ret = gpio_request(KEY_GPIO, DEV_NAME);
    if (ret) {
        pr_err("mykey: gpio_request(%d) 失败 %d\n", KEY_GPIO, ret);
        pr_err("mykey: 多半是被占用，先执行：\n");
        pr_err("mykey:   echo gpio_keys@0 > /sys/bus/platform/drivers/gpio-keys/unbind\n");
        return ret;
    }

    ret = gpio_direction_input(KEY_GPIO);
    if (ret) {
        pr_err("mykey: gpio_direction_input 失败 %d\n", ret);
        goto err_gpio;
    }

    /* 2. 把 GPIO 转成中断号 */
    key_irq = gpio_to_irq(KEY_GPIO);
    if (key_irq < 0) {
        pr_err("mykey: gpio_to_irq 失败 %d\n", key_irq);
        ret = key_irq;
        goto err_gpio;
    }

    /*
     * 3. 申请中断。上升沿和下降沿都触发，这样按下和松开都能看到。
     *    如果只想检测按下，用 IRQF_TRIGGER_FALLING 即可。
     */
    ret = request_irq(key_irq, key_isr,
                      IRQF_TRIGGER_FALLING | IRQF_TRIGGER_RISING,
                      DEV_NAME, NULL);
    if (ret) {
        pr_err("mykey: request_irq(%d) 失败 %d\n", key_irq, ret);
        goto err_gpio;
    }

    /* 4. 注册字符设备 */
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

    /* 5. 创建设备节点 /dev/mykey（udev/mdev 会自动建） */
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

    pr_info("mykey: loaded, gpio=%d irq=%d major=%d\n",
            KEY_GPIO, key_irq, MAJOR(key_devno));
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
     * 释放顺序必须和注册顺序相反：
     * 先释放中断，否则中断还可能进来访问已经释放的资源。
     */
    free_irq(key_irq, NULL);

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
MODULE_DESCRIPTION("i.MX6ULL key driver with irq + poll");
