# Cell report verification

Run from the worktree with Docker Desktop. Create the optional baseline archive with `git archive f2a50a0 -o tools/base.tar`. Mount this worktree at `/fork` read-only and the evidence directory at `/out`, then run `bash /fork/tools/qemu-cells-test.sh` in `debian:bookworm`.

The script installs build-essential, gcc-multilib, QEMU, OVMF, FAT tools, and Python. The injection build selects test 4 over 16 MiB and injects failures before each real pass ends. Production builds omit this flag.

The recorded run saved automatically at pass 3, then manually at pass 4 after dismissing the FAIL banner and pressing F1 then 6. Exactly MT86P_01.TXT, CSV, PGS, and CEL existed. The manual TXT says `Save: manual`. CEL contains 64 retained rows, expected values 0 and 1, recurring hits across passes, and test masks including 0x60. The TXT records that the signature limit was reached.

`fsck.fat -n` exited 0 with `7 files, 1145/127006 clusters` and no repairs. The evidence directory contains both screenshots, the exports, automatic report snapshot, FAT image, build logs, baseline sizes, and production BOOTX64.EFI.

Production and f2a50a0 EFI sizes are both 209408 bytes. ELF sections changed from text/data/BSS 173252/27200/2064576 to 175525/27208/2065056 bytes. The loaded `_end` changed from 0x229b00 to 0x229d00, below the 4 MiB low-load limit even with the maximum reserved stacks. QEMU completed real passes through relocation. Physical-board relocation remains unverified.

Production SHA-256 is db8bae9eee1f18d7cb9168b11980a3a428186f6041e1b97dd06633329615e50d.

On x86_64 the signature rule records single-bit data errors with `use_for_badram=true`. Tests 1, 2, 4, 6, 7, 9, and 10 feed it, as do the uniform-background rounds of test 5. Tests 0, 3, 8, and 11 do not. Walking-address test 0 uses `addr_error`; own-address tests 1 and 2 use `data_error` and are included. No eligibility rule changed.
