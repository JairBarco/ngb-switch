/* SPDX-License-Identifier: GPL-3.0-or-later
 * Synthetic dispatch and hook tables in the shape the pipeline writes (generated dispatch: VA-sorted lookup;
 * apply-annotations: ngb_hook_table / ngb_hook_count). Hand-written, no game data. */
#include "fixture_types.h"

typedef struct {
    uint32_t va;
    recomp_func_t fn;
} fx_entry;

static const fx_entry fx_table[] = {
    {FX_VA_ADD, fx_add},
    {FX_VA_CALL_ADD, fx_call_add},
    {FX_VA_KERNEL_CALL, fx_kernel_call},
    {FX_VA_TOUCH, fx_touch_services},
    {FX_VA_BOOT, fx_boot_entry},
    {FX_VA_SWITCH_TO_FIBER, fx_switch_to_fiber},
    {FX_VA_FIBER_START, fx_fiber_start},
};

recomp_func_t recomp_lookup(uint32_t va)
{
    size_t lo = 0, hi = sizeof fx_table / sizeof fx_table[0];
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (fx_table[mid].va == va) return fx_table[mid].fn;
        if (fx_table[mid].va < va) lo = mid + 1; else hi = mid;
    }
    return 0;
}

typedef struct { uint32_t va; const char *symbol; void (*fn)(void); } ngb_hook_entry;
const ngb_hook_entry ngb_hook_table[] = {
    {FX_VA_HOOKED, "fx_hooked", fx_hooked},
    {FX_VA_SWITCH_TO_FIBER, "SwitchToFiber", fx_switch_to_fiber},
};
const unsigned ngb_hook_count = 2u;
