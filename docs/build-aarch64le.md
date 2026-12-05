# aarch64le build (Raspberry Pi 5 / ARM targets)

The same sources build unmodified for 64-bit ARM with the QNX SDP 8.0 toolchain - all six programs, linked against `libsecpol` like the x86_64 build. This log is from a clean build (`rm -rf build/aarch64le` first) of the current Makefile on 2026-12-05. The binaries have **not** yet been run on ARM hardware; all measurements in this repository come from the x86_64 QEMU target.

```
$ source ~/qnx800/qnxsdp-env.sh
$ qcc -V 2>&1 | head -3
cc: targets available in ~/qnx800/host/linux/x86_64/etc/qcc:
	12.2.0,gcc_ntox86_64	(default)
	12.2.0,gcc_ntox86_64_cxx
$ make ARCH=aarch64le
mkdir -p build/aarch64le
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -c -o build/aarch64le/common.o src/common/common.c
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/tidal-plant src/plant/tidal-plant.c build/aarch64le/common.o -lm -lsecpol
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/lungsim src/lungsim/lungsim.c build/aarch64le/common.o -lm -lsecpol
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/ventd src/ventd/ventd.c build/aarch64le/common.o -lm -lsecpol -lslog2
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/tidal-guard src/guard/tidal-guard.c build/aarch64le/common.o -lm -lsecpol -lslog2
cd web && aarch64-unknown-nto-qnx8.0.0-ld -r -b binary -o ../build/aarch64le/index.o index.html
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/tidal-web src/web/tidal-web.c build/aarch64le/common.o build/aarch64le/index.o -lm -lsecpol -lsocket
qcc -Vgcc_ntoaarch64le -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE -o build/aarch64le/tidal-stat src/tools/tidal-stat.c build/aarch64le/common.o -lm -lsecpol
$ (cd build/aarch64le && file tidal-plant lungsim ventd tidal-guard tidal-web tidal-stat)
tidal-plant: ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=0ab65103c1cdff126934a97f9bebbc6b, with debug_info, not stripped
lungsim:     ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=1f3ab318276d2d3e158e259e47e9a78e, with debug_info, not stripped
ventd:       ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=ec8094dd0401e43ecc5329b0e1323fb6, with debug_info, not stripped
tidal-guard: ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=d937dc3ed3a9735e400b84778381124a, with debug_info, not stripped
tidal-web:   ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=e15895d3b38f9201fff3b952b45f1790, with debug_info, not stripped
tidal-stat:  ELF 64-bit LSB pie executable, ARM aarch64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2, BuildID[md5/uuid]=b937c8c10a84b326e246df43c7fa9f23, with debug_info, not stripped
```
