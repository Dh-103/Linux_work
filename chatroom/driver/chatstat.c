/*
 * chatstat.c —— 聊天室统计字符设备驱动
 *
 * 作用：把服务器运行时的“在线人数 / 消息总数 / 运行时长”暴露给用户态。
 *   用户态：write() 写入统计字符串（服务器每隔几秒写一次）
 *           read()  读取最近一次写入的内容，cat /dev/chatstat 即可查看
 *
 * 这是一个典型的 misc 字符设备：
 *   - misc_register() 注册后自动分配次设备号，并（在 devtmpfs/udev 下）自动创建 /dev/chatstat
 *   - file_operations 只实现 read / write
 *   - 用互斥锁保护共享缓冲区，避免读写并发时读到半截数据
 *
 * 编译：make driver    加载：insmod driver/chatstat.ko    查看：cat /dev/chatstat
 */

#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define DEV_NAME "chatstat"
#define CHATSTAT_BUF_SIZE 256

static char g_buf[CHATSTAT_BUF_SIZE]; /* 最近一次上报的统计文本 */
static size_t g_len;                  /* 文本长度 */
static DEFINE_MUTEX(g_lock);          /* 保护 g_buf / g_len */

static ssize_t chatstat_read(struct file *file, char __user *ubuf,
                             size_t count, loff_t *ppos)
{
    ssize_t ret;

    (void)file;

    mutex_lock(&g_lock);
    ret = simple_read_from_buffer(ubuf, count, ppos, g_buf, g_len);
    mutex_unlock(&g_lock);
    return ret;
}

static ssize_t chatstat_write(struct file *file, const char __user *ubuf,
                              size_t count, loff_t *ppos)
{
    size_t n = count;

    (void)file;
    (void)ppos;

    if (n >= CHATSTAT_BUF_SIZE)
        n = CHATSTAT_BUF_SIZE - 1;

    mutex_lock(&g_lock);
    if (copy_from_user(g_buf, ubuf, n)) {
        mutex_unlock(&g_lock);
        return -EFAULT;
    }
    g_buf[n] = '\0';
    g_len = n;
    mutex_unlock(&g_lock);

    /* 必须返回 count，否则用户态 write 会认为没有写完整 */
    return (ssize_t)count;
}

static const struct file_operations chatstat_fops = {
    .owner = THIS_MODULE,
    .read = chatstat_read,
    .write = chatstat_write,
    .llseek = no_llseek,
};

static struct miscdevice chatstat_dev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = DEV_NAME,
    .fops = &chatstat_fops,
    .mode = 0666, /* 允许普通用户 cat /dev/chatstat */
};

static int __init chatstat_init(void)
{
    int ret = misc_register(&chatstat_dev);

    if (ret) {
        pr_err("chatstat: 注册 misc 设备失败: %d\n", ret);
        return ret;
    }
    pr_info("chatstat: 已加载，设备节点 /dev/chatstat\n");
    return 0;
}

static void __exit chatstat_exit(void)
{
    misc_deregister(&chatstat_dev);
    pr_info("chatstat: 已卸载\n");
}

module_init(chatstat_init);
module_exit(chatstat_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Linux_work group");
MODULE_DESCRIPTION("Chatroom statistics character device");
