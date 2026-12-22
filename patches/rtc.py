"""Clock test (test build only): starts the 32.768 kHz crystal and the RTC, and shows at the bottom left whether
they run and what survived the power-off (src/rtc_m4.c). Needs the cpu and master patchsets (chains their hooks)."""
import os
from thumb import ROOT, bl, symbols, cave

s4 = symbols(os.path.join(ROOT, "out", "cm4.elf"))
r4 = symbols(os.path.join(ROOT, "out", "rtc4.elf"))

PATCHES = [
    (0x080AC000, bytes(len(cave("rtc4"))), cave("rtc4")),
    # M4: frame presenter's flip call, already cpu_present (patches/cpu.py) -> rtc_present, which then calls it
    (0x0813861A, bl(0x0813861A, s4["cpu_present"]), bl(0x0813861A, r4["rtc_present"])),
    # M4: UI loop's redraw check, already comp_tick (patches/master.py) -> rtc_tick, which then calls it
    (0x081351A6, bl(0x081351A6, s4["comp_tick"]), bl(0x081351A6, r4["rtc_tick"])),
]
