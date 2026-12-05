# aarch64le build (Raspberry Pi 5 / ARM targets)

The same sources build unmodified for 64-bit ARM with the QNX SDP 8.0 toolchain. This log is from a clean build on 2026-12-05. The binaries have **not** yet been run on ARM hardware; all measurements in this repository come from the x86_64 QEMU target.

```
$ source ~/qnx800/qnxsdp-env.sh
$ qcc -V 2>&1 | head -3
cc: targets available in ~/qnx800/host/linux/x86_64/etc/qcc:
	12.2.0,gcc_ntox86_64	(default)
	12.2.0,gcc_ntox86_64_cxx
$ make ARCH=aarch64le
mkdir -p build/aarch64le
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -c -o build/aarch64le/common.o src/common/common.c
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/lungsim src/lungsim/lungsim.c build/aarch64le/common.o -lm
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/ventd src/ventd/ventd.c build/aarch64le/common.o -lm -lslog2
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/tidal-guard src/guard/tidal-guard.c build/aarch64le/common.o -lm -lslog2
cd web && aarch64-unknown-nto-qnx8.0.0-ld -r -b binary -o ../build/aarch64le/index.o index.html
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/tidal-web src/web/tidal-web.c build/aarch64le/common.o build/aarch64le/index.o -lm -lsocket
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/tidal-stat src/tools/tidal-stat.c build/aarch64le/common.o -lm
$ file build/aarch64le/*
lungsim:     ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=825d6e0c701eb78a96e5dfe3a7741bd4, with debug_info, not stripped
ventd:       ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=b97553864b4a59f4a0b3a37fef38244e, with debug_info, not stripped
tidal-guard: ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=3cbfb2123aa0e3c0c7345a4c2c3ee047, with debug_info, not stripped
tidal-web:   ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=3204d9e85c7ab650dd73f7df20a049bb, with debug_info, not stripped
tidal-stat:  ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=961a103e4fc0d32f8d47161f60082abe, with debug_info, not stripped
```
