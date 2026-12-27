// SPDX-License-Identifier: GPL-2.0
#include <linux/millet.h>

void millet_handshake(void)
{
	struct millet_data data;

	memset(&data, 0, sizeof(data));
	data.owner = HANDSHK_TYPE;

	millet_sendmsg(&data);
}
