"""Run the clock test's hooks (src/rtc_m4.c) from the patched image under Unicorn, with the RCC/RTC registers
simulated: a board with a crystal, one without, and a reboot with the backup domain kept (battery)."""
import struct, sys
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE, UC_HOOK_MEM_WRITE
from unicorn.arm_const import *

IMG = sys.argv[1] if len(sys.argv) > 1 else "out/cpu+hall+delay+master+usb+sfx+rtc/BLUEEURO.BIN"
PNG = sys.argv[2] if len(sys.argv) > 2 else None
data = open(IMG, "rb").read()
RET = 0x0807FFF0
sys.path.insert(0, "patches")
from thumb import symbols
r4, s4 = symbols("out/rtc4.elf"), symbols("out/cm4.elf")
BDCR, ISR, TICKS = 0x58024470, 0x5800400C, 0x30017B08

def u32(uc, a): return struct.unpack("<I", uc.mem_read(a, 4))[0]
def w32(uc, a, v): uc.mem_write(a, struct.pack("<I", v))

def machine(crystal, bkp=None, bd=None):
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    uc.mem_map(0x08000000, 0x200000); uc.mem_write(0x08040000, data[:0xA0000]); uc.mem_write(0x08100000, data[0xC0000:])
    for base, size in [(0x24000000, 0x80000), (0x30000000, 0x48000), (0x38800000, 0x1000), (0x58024000, 0x1000),
                       (0x58004000, 0x1000), (0xE000E000, 0x1000), (0xC0000000, 0x40000)]:
        uc.mem_map(base, size)
    if bkp: uc.mem_write(0x38800000, bkp)
    if bd: uc.mem_write(0x58004000, bd[0]); w32(uc, BDCR, bd[1])
    uc.reg_write(UC_ARM_REG_SP, 0x2407F000)
    def wr(uc, access, addr, size, value, _):
        if addr == BDCR:
            v = value | (2 if crystal and value & 1 else 0)
            uc.hook_ctx = v
        if addr == ISR:
            v = value & 0xff
            v = (v | 0x40) if v & 0x80 else (v & ~0x40) | (0x10 if u32(uc, 0x58004004) else 0)
            uc.isr_ctx = v
    uc.hook_add(UC_HOOK_MEM_WRITE, wr, begin=0x58004000, end=0x58024FFF)
    return uc

def fix(uc):   # apply the simulated hardware bits after the write landed
    for name, a in (("hook_ctx", BDCR), ("isr_ctx", ISR)):
        if hasattr(uc, name):
            w32(uc, a, getattr(uc, name)); delattr(uc, name)

def stub(uc, addr, fn):
    def h(uc, a, size, _):
        fn(uc); uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))
    uc.hook_add(UC_HOOK_CODE, h, begin=addr, end=addr)

def call(uc, fn, *args):
    for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3), args): uc.reg_write(r, v)
    uc.reg_write(UC_ARM_REG_LR, RET | 1)
    # step so the simulated register bits appear right after each write (INITF polling, LSERDY)
    uc.hook_add(UC_HOOK_CODE, lambda uc, a, s, _: fix(uc))
    uc.emu_start(fn | 1, RET, count=3000000)

def check(cond, msg):
    print(("ok   " if cond else "FAIL ") + msg)
    if not cond: sys.exit(1)

DESC, FB, DISP = 0x24030000, 0xC0000000, 0x24040000
def frame(uc, tick):
    w32(uc, TICKS, tick)
    uc.mem_write(DESC, struct.pack("<IHHBBH", FB, 320, 240, 4, 0, 2))
    seen = {}
    stub_ok = getattr(uc, "stubbed", False)
    if not stub_ok:
        stub(uc, 0x081013D2, lambda uc: uc.reg_write(UC_ARM_REG_R0, DESC))
        stub(uc, s4["cpu_present"] & ~1, lambda uc: seen.__setitem__("cpu", 1))
        stub(uc, s4["comp_tick"] & ~1, lambda uc: None)
        uc.stubbed = True
    call(uc, r4["rtc_present"], DISP, 1, 0, 0)
    return seen

def text_px(uc):
    return sum(1 for y in range(196, 238) for x in range(2, 158)
               if struct.unpack("<H", uc.mem_read(FB + (y * 320 + x) * 2, 2))[0] not in (0,))

# board with a crystal
uc = machine(crystal=True)
frame(uc, 1000); frame(uc, 1020)
bd = u32(uc, BDCR)
check(bd & 1 and bd & 2, "crystal turned on and ready")
check((bd >> 8) & 3 == 1 and bd & (1 << 15), "RTC clocked from the crystal and enabled")
check(not bd & (1 << 16), "backup domain never reset")
check(u32(uc, 0x58004010) == 0x7F00FF, "prescalers 127/255 (1 Hz)")
check(u32(uc, 0x58004004) == 0x268101, "calendar set to 01-01-26")
check(u32(uc, ISR) & 0x10 and not u32(uc, ISR) & 0x80, "calendar initialised, init mode left")
check(text_px(uc) > 200, "readout drawn")
w32(uc, 0x58004000, 0x123456)
frame(uc, 2000)
if PNG:
    from PIL import Image
    img = Image.new("RGB", (320, 240))
    for y in range(240):
        for x in range(320):
            v = struct.unpack("<H", uc.mem_read(FB + (y * 320 + x) * 2, 2))[0]
            img.putpixel((x, y), ((v >> 11) << 3, ((v >> 5) & 63) << 2, (v & 31) << 3))
    img.crop((0, 190, 170, 240)).resize((680, 200), Image.NEAREST).save(PNG)

# same board, reboot with the backup domain kept (battery): boot flags all 1, calendar left alone
bkp = bytes(uc.mem_read(0x38800000, 0x1000)); rtcregs = bytes(uc.mem_read(0x58004000, 0x100))
uc2 = machine(crystal=True, bkp=bkp, bd=(rtcregs, bd))
frame(uc2, 900)
st = uc2.mem_read(0x38800EC0, 16)
check(tuple(st[9:12]) == (1, 1, 1), "reboot seen; L1 R1 C1 reported")
check(u32(uc2, 0x58004000) == 0x123456, "running calendar not reset")

# board without a crystal
uc = machine(crystal=False)
frame(uc, 1000); frame(uc, 3000)
check(u32(uc, BDCR) & 1 and not u32(uc, BDCR) & (1 << 15), "no crystal: still waiting, RTC not enabled")
frame(uc, 7000)
st = uc.mem_read(0x38800EC0, 16)
check(st[8] == 3, "no crystal: gives up after 5 s (XTAL NONE)")
check(not u32(uc, BDCR) & 0x300, "no crystal: RTC clock source left unset")
print("all passed")
