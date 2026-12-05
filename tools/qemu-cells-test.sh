#!/bin/bash
set -euo pipefail
command -v qemu-system-x86_64 >/dev/null || {
apt-get update -qq
apt-get install -y -qq build-essential gcc-multilib qemu-system-x86 ovmf dosfstools mtools fdisk netpbm socat python3 >/dev/null 2>&1
}
mkdir -p /b /out/base
rm -f /out/MT86P_* /out/autosave.TXT
cd /fork
tar cf - --exclude=.git --exclude=build/x86_64 . | tar xf - -C /b
mkdir -p /b/build/x86_64
cp -a /fork/build/x86_64/. /b/build/x86_64/
cd /b/build/x86_64
make clean >/dev/null
make -j4 CC="gcc -DDRAMDIAG_INJECT_ERRORS" > /out/inject-build.log 2>&1
cp mt86plus /out/BOOTX64-inject.efi
cd /tmp
dd if=/dev/zero of=disk.img bs=1M count=64 status=none
echo 'start=2048, type=c' | sfdisk -q disk.img
mkfs.fat -F 32 -s 1 --offset 2048 disk.img >/dev/null
export MTOOLS_SKIP_CHECK=1
mmd -i disk.img@@1M ::/EFI ::/EFI/BOOT
mcopy -i disk.img@@1M /b/build/x86_64/mt86plus ::/EFI/BOOT/BOOTX64.EFI
cp /usr/share/OVMF/OVMF_VARS.fd vars.fd
qemu-system-x86_64 -machine q35 -m 256M -smp 2 \
 -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE.fd \
 -drive if=pflash,format=raw,file=vars.fd \
 -device qemu-xhci -drive if=none,id=stick,format=raw,file=disk.img \
 -device usb-storage,drive=stick,bootindex=0 \
 -display none -vga std -monitor unix:/tmp/mon,server,nowait &
QPID=$!
trap 'kill $QPID 2>/dev/null || true' EXIT
mon() { echo "$1" | socat - UNIX-CONNECT:/tmp/mon >/dev/null; }
# Stop the virtual CPU while examining a consistent view of the stick.
for i in $(seq 1 80); do
 sleep 5
 mon stop
 mcopy -o -i disk.img@@1M ::/MT86P_01.TXT /out/autosave.TXT 2>/dev/null || true
 if grep -Eq 'Passes completed: ([2-9]|[1-9][0-9]+)' /out/autosave.TXT 2>/dev/null; then break; fi
 mon cont
done
grep -Eq 'Passes completed: ([2-9]|[1-9][0-9]+)' /out/autosave.TXT
grep -Fq 'Save: automatic' /out/autosave.TXT
mon 'screendump /tmp/autosaved.ppm'
mon cont
mon 'sendkey spc'
sleep 1
mon 'sendkey f1'
sleep 3
mon 'sendkey 6'
sleep 15
mon stop
mon 'screendump /tmp/manual.ppm'
pnmtopng /tmp/autosaved.ppm > /out/qemu-autosaved.png
pnmtopng /tmp/manual.ppm > /out/qemu-manual.png
mdir -i disk.img@@1M ::/ | tee /out/directory.txt
mcopy -o -i disk.img@@1M '::/MT86P_*.*' /out/
grep -Fq 'Save: manual' /out/MT86P_01.TXT
test "$(find /out -maxdepth 1 -name 'MT86P_*' | wc -l)" -eq 4
! mdir -i disk.img@@1M '::/MT86P_02.*' 2>/dev/null
mon quit
wait $QPID
trap - EXIT
pnmtopng /tmp/autosaved.ppm > /out/qemu-autosaved.png
pnmtopng /tmp/manual.ppm > /out/qemu-manual.png
dd if=disk.img of=/out/fat32.img bs=1M skip=1 status=none
fsck.fat -n /out/fat32.img | tee /out/fsck.txt
cd /b/build/x86_64
make clean >/dev/null
make -j4 > /out/production-build.log 2>&1
cp mt86plus /out/BOOTX64.EFI
sha256sum mt86plus | tee /out/sha256.txt
stat -c '%s' mt86plus | tee /out/production-size.txt
size memtest_shared > /out/production-sections.txt
nm -n memtest_shared | grep -E ' (_start|_stacks|_end)$' > /out/production-symbols.txt
if [ -f /fork/tools/base.tar ]; then
mkdir -p /base
tar xf /fork/tools/base.tar -C /base
cd /base/build/x86_64
make -j4 > /out/base/build.log 2>&1
stat -c '%s' mt86plus > /out/base/size.txt
size memtest_shared > /out/base/sections.txt
nm -n memtest_shared | grep -E ' (_start|_stacks|_end)$' > /out/base/symbols.txt
fi
python3 - <<'PY'
import csv
from pathlib import Path
cells = list(csv.DictReader(open('/out/MT86P_01.CEL')))
assert len(cells) == 64
assert {row['expected'] for row in cells} == {'0', '1'}
assert all(int(row['last_pass']) >= 1 for row in cells)
assert all(int(row['hits']) >= 2 for row in cells)
assert any(int(row['test_mask'], 16) == 0x60 for row in cells)
print('CEL verified: 64 cells, both polarities, recurring passes and test masks')
PY
