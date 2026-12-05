#!/bin/sh
# Builds payload/npbridge.so with clang + lld (no musl sysroot needed).
set -e
cd "$(dirname "$0")"
T="--target=armv7a-unknown-linux-musleabihf -march=armv7-a -mfpu=neon -mfloat-abi=hard"
mkdir -p stub
printf 'void memcpy(void){} void memset(void){} void memcmp(void){} void vsnprintf(void){} void snprintf(void){}\nvoid open(void){} void write(void){} void read(void){} void close(void){} void lseek(void){}\nvoid rename(void){} void access(void){} void pipe(void){} void getpid(void){} void dlsym(void){}\nvoid pthread_mutex_lock(void){} void pthread_mutex_unlock(void){}\n' > stub/libc.c
clang $T -fPIC -shared -nostdlib -fuse-ld=lld -fno-builtin -Wno-incompatible-library-redeclaration -Wl,-soname,libc.so stub/libc.c -o stub/libc.so
clang $T -O2 -fPIC -ffreestanding -nostdlibinc -fvisibility=hidden -fno-stack-protector \
  -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Wno-unused-parameter \
  -Wno-incompatible-library-redeclaration -shared -nostdlib -fuse-ld=lld -Wl,-soname,npbridge.so \
  -Wl,-z,now -Wl,-z,noexecstack -Wl,--hash-style=both -Wl,-Bsymbolic -Lstub -lc npbridge.c -o ../payload/npbridge.so
llvm-strip --strip-unneeded ../payload/npbridge.so
# host tests: gcc (also with test_by960.c instead of test_npbridge.c) -DNPB_TEST -DNPB_DIR='"/tmp"' -Wno-builtin-declaration-mismatch npbridge.c test_npbridge.c -o t && ./t
