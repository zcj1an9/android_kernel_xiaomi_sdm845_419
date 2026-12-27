// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/inet_sock.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include <linux/millet.h>

#define MAX_REC_UID 64
static DEFINE_SPINLOCK(pkg_lock);
static int watched[MAX_REC_UID];
static unsigned int count;

void millet_pkg_command(const struct millet_userconf *conf)
{
	int uid = conf->mod.u_priv.pkg.uid;
	unsigned int i;

	spin_lock_bh(&pkg_lock);
	for (i = 0; i < count; i++)
		if (watched[i] == uid)
			break;
	switch (conf->mod.u_priv.pkg.cmd) {
	case ADD_UID:
		if (uid >= UID_MIN_VALUE && i == count && count < MAX_REC_UID)
			watched[count++] = uid;
		break;
	case DEL_UID:
		if (i < count)
			watched[i] = watched[--count];
		break;
	case CLEAR_ALL_UID:
		count = 0;
		break;
	default:
		break;
	}
	spin_unlock_bh(&pkg_lock);
}

static unsigned int pkg_in(void *priv, struct sk_buff *skb,
			   const struct nf_hook_state *state)
{
	struct millet_data data;
	struct sock *sk;
	unsigned int offset = 0, i;
	uid_t uid;

	if (!READ_ONCE(count))
		return NF_ACCEPT;
	if (state->pf == NFPROTO_IPV4) {
		if (ip_hdr(skb)->protocol != IPPROTO_TCP)
			return NF_ACCEPT;
	} else if (ipv6_find_hdr(skb, &offset, -1, NULL, NULL) != IPPROTO_TCP) {
		return NF_ACCEPT;
	}
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk))
		return NF_ACCEPT;
	uid = sk->sk_uid.val;
	if (uid < UID_MIN_VALUE)
		return NF_ACCEPT;

	spin_lock_bh(&pkg_lock);
	for (i = 0; i < count; i++) {
		if (watched[i] != uid)
			continue;
		watched[i] = watched[--count];
		spin_unlock_bh(&pkg_lock);
		memset(&data, 0, sizeof(data));
		data.owner = PKG_TYPE;
		data.uid = uid;
		data.mod.k_priv.pkg.pkg_owner = uid;
		millet_sendmsg(&data);
		return NF_ACCEPT;
	}
	spin_unlock_bh(&pkg_lock);
	return NF_ACCEPT;
}

static struct nf_hook_ops pkg_nf_ops[] = {
	{
		.hook = pkg_in,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_SELINUX_LAST + 1,
	}, {
		.hook = pkg_in,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP6_PRI_SELINUX_LAST + 1,
	},
};

static int __init millet_pkg_init(void)
{
	return nf_register_net_hooks(&init_net, pkg_nf_ops, ARRAY_SIZE(pkg_nf_ops));
}
device_initcall(millet_pkg_init);
