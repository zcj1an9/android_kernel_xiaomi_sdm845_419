/*
 * Copyright (c) Xiaomi Technologies Co., Ltd. 2019. All rights reserved.
 * Copyright (C) 2021 XiaoMi, Inc.
 *
 * File name: millet.c
 * Description: smart frozen control
 * Author: guchao1@xiaomi.com
 * Version: 1.0
 * Date:  2019/11/27
 */

#define pr_fmt(fmt) "millet: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/freezer.h>
#include <net/sock.h>
#include <linux/ktime.h>
#include <linux/hrtimer.h>
#include <linux/proc_fs.h>
#include <linux/millet.h>

#include <net/netlink.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

unsigned int frozen_uid_min = UID_MIN_VALUE;
unsigned long binder_warn_ahead_space = 128 * 1024;
static unsigned int millet_debug;
module_param(millet_debug, uint, 0644);
module_param(frozen_uid_min, uint, 0644);
module_param(binder_warn_ahead_space, ulong, 0644);

static struct sock *millet_sock;
static const char * const names[] = {
	"NULL", "SIG", "BINDER", "BINDER_STAT", "MEM", "PKG", "HANDSHK",
};

static struct millet_channel {
	atomic_t port;
	spinlock_t lock;
	struct {
		u64 send_suc;
		u64 send_fail;
		u64 runtime;
	} stat;
} channels[MILLET_TYPES_NUM];

int millet_sendmsg(struct millet_data *data)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	struct timespec64 ts;
	struct millet_channel *ch;
	unsigned long flags;
	u64 start;
	u32 port;
	int ret;
	enum MILLET_TYPE monitor = data->owner;

	if (!TYPE_VALID(monitor))
		return -EINVAL;
	ch = &channels[monitor];
	if (monitor == BINDER_ST_TYPE)
		monitor = BINDER_TYPE;
	else if (monitor == HANDSHK_TYPE)
		monitor = SIG_TYPE;

	port = atomic_read(&channels[monitor].port);
	if (!port || !READ_ONCE(millet_sock))
		return -ENOTCONN;

	start = ktime_to_us(ktime_get());
	skb = nlmsg_new(sizeof(*data), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	nlh = nlmsg_put(skb, 0, 0, 0, sizeof(*data), 0);
	if (!nlh) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	data->monitor = monitor;
	if (data->msg_type != LOOPBACK_MSG)
		data->msg_type = MSG_TO_USER;
	data->src_port = MILLET_KERNEL_ID;
	data->dst_port = MILLET_USER_ID;
	ktime_get_ts64(&ts);
	data->tm.sec = ts.tv_sec;
	data->tm.nsec = ts.tv_nsec;
	memcpy(nlmsg_data(nlh), data, sizeof(*data));
	ret = netlink_unicast(millet_sock, skb, port, MSG_DONTWAIT);
	spin_lock_irqsave(&ch->lock, flags);
	if (ret < 0)
		ch->stat.send_fail++;
	else
		ch->stat.send_suc++;
	ch->stat.runtime += ktime_to_us(ktime_get()) - start;
	spin_unlock_irqrestore(&ch->lock, flags);
	return ret < 0 ? ret : 0;
}

static void recv_handler(struct sk_buff *skb)
{
	struct millet_userconf conf;
	struct millet_data data;
	struct nlmsghdr *nlh = nlmsg_hdr(skb);
	u32 port = NETLINK_CB(skb).portid;
	uid_t uid = NETLINK_CREDS(skb)->uid.val;

	if ((uid && uid != 1000) || !port || !nlmsg_ok(nlh, skb->len) ||
	    nlmsg_len(nlh) < sizeof(conf))
		return;
	memcpy(&conf, nlmsg_data(nlh), sizeof(conf));
	if (conf.src_port != MILLET_USER_ID || conf.dst_port != MILLET_KERNEL_ID ||
	    !TYPE_VALID(conf.owner))
		return;

	if (millet_debug)
		pr_info_ratelimited("owner %d type %d port %u\n",
				    conf.owner, conf.msg_type, port);
	if (conf.msg_type == LOOPBACK_MSG) {
		atomic_set(&channels[conf.owner].port, port);
		memset(&data, 0, sizeof(data));
		data.owner = conf.owner;
		data.msg_type = LOOPBACK_MSG;
		millet_sendmsg(&data);
		return;
	}
	if (conf.msg_type != MSG_TO_KERN)
		return;
	switch (conf.owner) {
	case BINDER_ST_TYPE:
		millet_query_binder(conf.mod.u_priv.binder_st.uid);
		break;
	case PKG_TYPE:
		millet_pkg_command(&conf);
		break;
	case HANDSHK_TYPE:
		millet_handshake();
		break;
	default:
		break;
	}
}

static int millet_release(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct netlink_notify *n = ptr;
	int i;

	if (event == NETLINK_URELEASE && n->protocol == NETLINK_MILLET &&
	    net_eq(n->net, &init_net))
		for (i = 1; i < MILLET_TYPES_NUM; i++)
			atomic_cmpxchg(&channels[i].port, n->portid, 0);
	return NOTIFY_DONE;
}

static struct notifier_block millet_notifier = {
	.notifier_call = millet_release,
};

static int millet_sock_show(struct seq_file *m, void *v)
{
	int i;
	unsigned long flags;
	u64 send_suc[MILLET_TYPES_NUM];
	u64 send_fail[MILLET_TYPES_NUM];
	u64 runtime[MILLET_TYPES_NUM];
	u64 total_send_suc, total_send_fail, total_runtime;

	memset(send_suc, 0, sizeof(u64) * MILLET_TYPES_NUM);
	memset(send_fail, 0, sizeof(u64) * MILLET_TYPES_NUM);
	memset(runtime, 0, sizeof(u64) * MILLET_TYPES_NUM);

	for (i = O_TYPE + 1; i < MILLET_TYPES_NUM; i++) {
		spin_lock_irqsave(&channels[i].lock, flags);
		send_suc[i] = channels[i].stat.send_suc;
		send_fail[i] = channels[i].stat.send_fail;
		runtime[i] = channels[i].stat.runtime;
		spin_unlock_irqrestore(&channels[i].lock, flags);
	}

	total_send_suc = total_send_fail = total_runtime = 0;
	seq_printf(m, "-----------------------------\n\n");
	for (i = O_TYPE + 1; i < MILLET_TYPES_NUM; i++) {
		if (!send_suc[i] && !send_fail[i])
			continue;

		total_send_suc += send_suc[i];
		total_send_fail += send_fail[i];
		total_runtime += runtime[i];

		seq_printf(m, "name: %s mod id %d:\n",
		           names[i], i);
		seq_printf(m, "send suc: %llu\n", send_suc[i]);
		seq_printf(m, "send fail: %llu\n", send_fail[i]);
		seq_printf(m, "runtime: %llu us\n\n", runtime[i]);

	}

	seq_printf(m, "---------total info--------------------\n");
	seq_printf(m, "send_suc: %llu\n", total_send_suc);
	seq_printf(m, "send_fail: %llu\n", total_send_fail);
	seq_printf(m, "runtime: %llu us\n", total_runtime);
	return 0;
}

static int millet_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, millet_sock_show, NULL);
}

static void stat_reset(void)
{
	int i;
	unsigned long flags;

	for (i = O_TYPE + 1; i < MILLET_TYPES_NUM; i++) {
		spin_lock_irqsave(&channels[i].lock, flags);
		channels[i].stat.send_suc = 0;
		channels[i].stat.send_fail = 0;
		channels[i].stat.runtime = 0;
		spin_unlock_irqrestore(&channels[i].lock, flags);
	}
}

static ssize_t millet_stat_write(struct file *filp,
		const char __user *buf, size_t count, loff_t *f_ops)
{
	int value;
	int ret = kstrtoint_from_user(buf, count, 10, &value);

	if (ret)
		return ret;
	if (value == 1)
		stat_reset();
	return count;
}

static const struct file_operations millet_proc_fops = {
	.open   = millet_stat_open,
	.read   = seq_read,
	.write   = millet_stat_write,
	.llseek   = seq_lseek,
	.release   = single_release,
	.owner   = THIS_MODULE,
};

static int millet_version_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", VERSION_1_0);
	return 0;
}

static int millet_version_open(struct inode *inode, struct file *file)
{
	return single_open(file, millet_version_show, NULL);
}

static const struct file_operations millet_version_fops = {
	.open   = millet_version_open,
	.read   = seq_read,
	.llseek   = seq_lseek,
	.release   = single_release,
	.owner   = THIS_MODULE,
};

static int __init millet_init(void)
{
	struct netlink_kernel_cfg cfg = { .input = recv_handler };
	struct proc_dir_entry *dir;
	int i, ret;

	for (i = 1; i < MILLET_TYPES_NUM; i++)
		spin_lock_init(&channels[i].lock);
	ret = netlink_register_notifier(&millet_notifier);
	if (ret)
		return ret;
	millet_sock = netlink_kernel_create(&init_net, NETLINK_MILLET, &cfg);
	if (!millet_sock) {
		netlink_unregister_notifier(&millet_notifier);
		pr_err("cannot create netlink socket %d\n", NETLINK_MILLET);
		return -ENODEV;
	}
	dir = proc_mkdir("millet", NULL);
	if (dir) {
		proc_create("millet_stat", 0644, dir, &millet_proc_fops);
		proc_create("version", 0444, dir, &millet_version_fops);
	}
	pr_info("netlink %d ready\n", NETLINK_MILLET);
	return 0;
}
late_initcall(millet_init);

MODULE_LICENSE("GPL");
