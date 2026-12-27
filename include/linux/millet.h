/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_MILLET_H
#define _LINUX_MILLET_H

#include <linux/freezer.h>
#include <linux/cgroup.h>
#include <linux/string.h>
#include <uapi/linux/millet.h>

extern unsigned int frozen_uid_min;
extern unsigned long binder_warn_ahead_space;

int millet_sendmsg(struct millet_data *data);
void millet_query_binder(int uid);
void millet_pkg_command(const struct millet_userconf *conf);
void millet_handshake(void);

static inline bool millet_frozen(struct task_struct *task)
{
	return freezing(task) || frozen(task) || cgroup_task_freeze(task);
}
#endif
