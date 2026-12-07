#ifndef __MEIZU_CHARGER_H
#define __MEIZU_CHARGER_H

#ifdef CONFIG_MEIZU_SWITCH_CHARGER
void mz_charger_wakeup_notify(void);
#else
static inline void mz_charger_wakeup_notify(void)
{
}
#endif

#endif
