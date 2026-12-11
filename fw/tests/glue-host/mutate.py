import shutil, subprocess, tempfile, os, sys
from pathlib import Path
here = Path(__file__).resolve().parent
src = here.parents[1] / 'component/common/example/gw_prov'
runner = here / 'run.sh'
muts = [
 ('gw_prov_flash_guard.h', 'addr == GW_FLASH_GUARD_SECTOR_A || addr == GW_FLASH_GUARD_SECTOR_B', 'addr == GW_FLASH_GUARD_SECTOR_A && addr == GW_FLASH_GUARD_SECTOR_B'),
 ('gw_prov_flash_guard.h', '#define GW_FLASH_GUARD_SECTOR_B 0x261000u', '#define GW_FLASH_GUARD_SECTOR_B 0x262000u'),
 ('gw_prov_flash_guard.h', 'return len <= GW_FLASH_GUARD_SECTOR_SIZE - (addr - base);', 'return len <= GW_FLASH_GUARD_SECTOR_SIZE;'),
 ('gw_prov_flash_guard.h', 'if (len == 0 || len > GW_FLASH_GUARD_SECTOR_SIZE)', 'if (len > GW_FLASH_GUARD_SECTOR_SIZE)'),
 ('gw_prov_flash_guard.h', 'addr < GW_FLASH_GUARD_SECTOR_B + GW_FLASH_GUARD_SECTOR_SIZE)', 'addr < GW_FLASH_GUARD_SECTOR_B + GW_FLASH_GUARD_SECTOR_SIZE - 1u)'),
 ('gw_prov_flash_guard.h', 'if (addr >= GW_FLASH_GUARD_SECTOR_A &&', 'if (addr + 1 >= GW_FLASH_GUARD_SECTOR_A &&'),
 ('gw_led.c', 'return slow ? LED_RED : LED_BLUE;', 'return LED_RED | LED_BLUE;'),
 ('gw_led.c', 'return since_ms < 750u &&', 'return since_ms < 1000u &&'),
 ('gw_led.c', 'blink(now_ms, 3000u, 100u)', 'blink(now_ms, 3000u, 200u)'),
 ('gw_led.c', 'return blink(now_ms, 250u, 125u) ? LED_RED : 0u;', 'return blink(now_ms, 500u, 250u) ? LED_RED : 0u;'),
 ('gw_led.c', 'return bridge_active || blink', 'return blink'),
 ('gw_led.c', 'return blink(now_ms, 250u, 125u) ? LED_RED : LED_BLUE;', 'return blink(now_ms, 250u, 125u) ? LED_RED : 0u;'),
]
subprocess.run([runner], check=True)
killed = 0
for i, (f, old, new) in enumerate(muts, 1):
    d = tempfile.mkdtemp(dir=os.path.dirname(os.path.abspath(__file__)))
    try:
        for n in os.listdir(src):
            shutil.copy(os.path.join(src, n), d)
        p = os.path.join(d, f); s = open(p).read()
        assert s.count(old) == 1, (i, old)
        open(p, 'w').write(s.replace(old, new))
        r = subprocess.run([runner], env=dict(os.environ, GW_PROV_SRC=d), capture_output=True, text=True)
        status = 'KILLED' if r.returncode != 0 else 'SURVIVED'
        killed += r.returncode != 0
        print(f'M{i:02d} {status} {f}: {new[:60]}')
    finally:
        shutil.rmtree(d)
print(f'{killed}/{len(muts)} mutants killed')
sys.exit(0 if killed == len(muts) else 1)
