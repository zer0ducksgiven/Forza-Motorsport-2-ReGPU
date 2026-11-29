// The title's millisecond counter, exact when it is read.
//
// The main loop (TU 82229188) takes each frame's dt from KeTimeStampBundle.TickCount in whole milliseconds,
// read through TU 82425908 (also behind the timer object it calls, 824C9EF8). The bundle is refreshed by a host
// thread that sleeps 1 ms (kernel/runtime.cpp), so a read could be 1-2 ms stale: at a 60 cap the game counted
// frames as 15 to 18 ms while the screen showed a steady 16.67, and cars moved unevenly from frame to frame
// (report #88). Reads now return the count as it is at that moment, from the same zero as the bundle, so it never
// goes back. FM2_STALE_TICKCOUNT (a live switch): the bundle's value, as before.
#include "kernel/imports.h"
#include "live_switch.h"

uint32_t TitleTickCount(); // kernel/runtime.cpp

#if FM2_TITLE_UPDATE
#define TU_SUB(address) sub_##address
#define TU_IMP(address) __imp__sub_##address

PPC_FUNC_IMPL(TU_IMP(82425908));
PPC_FUNC(TU_SUB(82425908))
{
    static LiveSwitch stale("FM2_STALE_TICKCOUNT");
    if (stale)
    {
        TU_IMP(82425908)(ctx, base);
        return;
    }
    ctx.r3.u64 = TitleTickCount();
}
#endif
