// SPDX-License-Identifier: GPL-2.0

#include <linux/kernel.h>
#include <linux/kallsyms.h>
#include <linux/jiffies.h>
#include <linux/power_supply.h>
#include <linux/printk.h>
#include <linux/types.h>

#include <linux/sysms_finder.h>

/*
 * Vendor symbols may be provided by loadable modules that show up after this
 * driver initialized.  Cache successful lookups, and rate-limit failed
 * lookups to one retry per interval instead of scanning kallsyms on every
 * caller (the ZMS GC path calls check_charging_state() periodically).
 */
#define SYMS_FINDER_RETRY_INTERVAL	(60 * HZ)

struct symbol_entry symbols_status[NR_SYMBOLS] = {
	[SYMBOL_GAME_PID] = {
		.name = "game_pid",
	},
	[SYMBOL_GET_CONNECTING_STATE] = {
		.name = "get_connecting_state",
	},
};

unsigned long lookup_symbol(int symbol_index)
{
	struct symbol_entry *entry;
	unsigned long addr;

	if (symbol_index < 0 || symbol_index >= NR_SYMBOLS)
		return 0;

	entry = &symbols_status[symbol_index];
	if (entry->found)
		return entry->addr;

	if (entry->last_check &&
	    time_before(jiffies, entry->last_check + SYMS_FINDER_RETRY_INTERVAL))
		return 0;

	entry->last_check = jiffies;
	addr = kallsyms_lookup_name(entry->name);
	if (addr) {
		entry->addr = addr;
		entry->found = true;
		pr_info("sysms_finder: %s found\n", entry->name);
		return addr;
	}

	pr_info_ratelimited("sysms_finder: %s not available, using fallback\n",
			    entry->name);
	return 0;
}

bool check_game_pid(void)
{
	bool result = true;
	pid_t *var_ptr;
	pid_t game_pid;
	unsigned long addr;

	addr = lookup_symbol(SYMBOL_GAME_PID);
	if (!addr)
		return result;

	var_ptr = (pid_t *)addr;
	game_pid = *var_ptr;

	if (game_pid != -1) {
		pr_info("sysms_finder: game_pid is not -1, returning false\n");
		result = false;
	}

	return result;
}

/*
 * Crystal's ZMS GC is only allowed while externally powered.  The OPlus
 * vendor symbol get_connecting_state is not present in every tree (it is
 * missing from the current mt6991 GKI build), so fall back to the standard
 * power_supply class instead of silently disabling GC forever.  When even
 * the power_supply state is unknown, allow GC rather than leaving ZMS
 * unreclaimable.
 */
bool check_charging_state(void)
{
	bool (*connecting_state_fn)(void);
	unsigned long addr;

	addr = lookup_symbol(SYMBOL_GET_CONNECTING_STATE);
	if (addr) {
		connecting_state_fn = (bool (*)(void))addr;
		return connecting_state_fn();
	}

#if IS_ENABLED(CONFIG_POWER_SUPPLY)
	{
		int supplied = power_supply_is_system_supplied();

		if (supplied < 0)
			return true;
		return supplied > 0;
	}
#else
	return true;
#endif
}
