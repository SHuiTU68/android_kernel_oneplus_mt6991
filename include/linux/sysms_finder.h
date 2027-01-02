/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_GAME_PID_H
#define _LINUX_GAME_PID_H
#include <linux/types.h>

enum {
	SYMBOL_GAME_PID,
	SYMBOL_GET_CONNECTING_STATE,
	NR_SYMBOLS,
};

struct symbol_entry {
	const char *name;
	unsigned long addr;
	unsigned long last_check;
	bool found;
};

extern struct symbol_entry symbols_status[NR_SYMBOLS];

unsigned long lookup_symbol(int symbol_index);
bool check_game_pid(void);
bool check_charging_state(void);

#endif /* _LINUX_GAME_PID_H */
