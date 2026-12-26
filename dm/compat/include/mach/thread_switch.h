#pragma once
#include <sched.h>
#ifndef SWITCH_OPTION_NONE
#define SWITCH_OPTION_NONE 0
#endif
#ifndef SWITCH_OPTION_DEPRESS
#define SWITCH_OPTION_DEPRESS 1
#endif
static inline int thread_switch(int target, int option, int option_time) {
    (void)target; (void)option; (void)option_time;
    return sched_yield();
}
