#!/bin/sh
# Build wow64x86.dll and the 32-bit test EXEs with llvm-mingw.
# LLVM_MINGW is the unpacked toolchain root (the directory that contains bin/).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
LLVM_MINGW=${LLVM_MINGW:-}
if [ -z "$LLVM_MINGW" ]; then
    echo "Set LLVM_MINGW to an unpacked llvm-mingw toolchain (the directory with bin/)." >&2
    exit 1
fi
BIN=$LLVM_MINGW/bin
if [ ! -x "$BIN/x86_64-w64-mingw32-clang" ]; then
    echo "No $BIN/x86_64-w64-mingw32-clang. LLVM_MINGW should be the toolchain root." >&2
    exit 1
fi

CC64=$BIN/x86_64-w64-mingw32-clang
CC32=$BIN/i686-w64-mingw32-clang
I386_FLAGS="-march=i686 -msse2 -mfpmath=sse -O2"
I386_NOSSE="-march=i686 -mno-sse -mno-sse2 -mfpmath=387 -O2"

# Integer files stay off the host SSE unit so a guest MXCSR can stay
# installed across a run of SSE ops. sse.c is the only file that uses it.
"$CC64" -O2 -Wall -Wextra -mgeneral-regs-only -c -o "$ROOT/wow64x86.o" "$ROOT/src/wow64x86.c"
"$CC64" -O2 -Wall -Wextra -mgeneral-regs-only -c -o "$ROOT/x86_interp.o" "$ROOT/src/x86_interp.c"
"$CC64" -O2 -Wall -Wextra -mgeneral-regs-only -c -o "$ROOT/x86_fast.o" "$ROOT/src/x86_fast.c"
"$CC64" -O2 -Wall -Wextra -msse2 -c -o "$ROOT/sse.o" "$ROOT/src/sse.c"
"$CC64" -O2 -Wall -Wextra -shared -nostartfiles \
    -Wl,--image-base,0x6f000000 \
    -Wl,--nxcompat \
    -Wl,--disable-dynamicbase \
    -Wl,-entry,DllMainCRTStartup \
    -o "$ROOT/wow64x86.dll" \
    "$ROOT/wow64x86.o" "$ROOT/x86_interp.o" "$ROOT/x86_fast.o" "$ROOT/sse.o" \
    -lntdll

# lld's mingw driver has no --disable-large-address-aware. Clear the PE bit
# so Wine keeps this DLL in the low 4GB (the BOP address is a 32-bit pointer).
python3 - "$ROOT/wow64x86.dll" <<'PY'
import struct, sys
p = sys.argv[1]
data = bytearray(open(p, "rb").read())
pe = struct.unpack_from("<I", data, 0x3C)[0]
# COFF Characteristics is 18 bytes into the COFF header, which follows the PE signature.
off = pe + 4 + 18
chars = struct.unpack_from("<H", data, off)[0]
chars &= ~0x0020  # IMAGE_FILE_LARGE_ADDRESS_AWARE
struct.pack_into("<H", data, off, chars)
# Optional header DLL characteristics: drop high-entropy VA so the image
# stays at its low preferred base.
dllch = pe + 24 + 70
dc = struct.unpack_from("<H", data, dllch)[0]
dc &= ~0x0060  # HIGH_ENTROPY_VA | DYNAMIC_BASE
struct.pack_into("<H", data, dllch, dc)
open(p, "wb").write(data)
print("file characteristics %#x, dll characteristics %#x" % (chars, dc))
PY

"$CC32" $I386_NOSSE -nostartfiles -Wl,-entry,_mainCRTStartup -mconsole \
    -o "$ROOT/tests/hello.exe" "$ROOT/tests/hello.c" -lkernel32
"$CC32" $I386_NOSSE -nostartfiles -Wl,-entry,_mainCRTStartup -mconsole \
    -o "$ROOT/tests/bench.exe" "$ROOT/tests/bench.c" -lkernel32
"$CC32" $I386_FLAGS -nostartfiles -Wl,-entry,_mainCRTStartup -mconsole \
    -o "$ROOT/tests/sse_suite.exe" "$ROOT/tests/sse_suite.c" -lkernel32
"$CC32" $I386_FLAGS -nostartfiles -Wl,-entry,_mainCRTStartup -mconsole \
    -o "$ROOT/tests/sse_bench.exe" "$ROOT/tests/sse_bench.c" -lkernel32
"$CC32" $I386_FLAGS -nostartfiles -Wl,-entry,_mainCRTStartup -mconsole \
    -o "$ROOT/tests/sha256_bench.exe" "$ROOT/tests/sha256_bench.c" -lkernel32
"$CC32" $I386_NOSSE -nostartfiles -Wl,-entry,_mainCRTStartup -mconsole \
    -o "$ROOT/tests/branch_bench.exe" "$ROOT/tests/branch_bench.c" -lkernel32
"$CC32" $I386_FLAGS -nostartfiles -Wl,-entry,_mainCRTStartup -mconsole \
    -o "$ROOT/tests/lz_bench.exe" "$ROOT/tests/lz_bench.c" -lkernel32
"$CC32" $I386_FLAGS -nostartfiles -Wl,-entry,_mainCRTStartup -mwindows \
    -o "$ROOT/tests/msgbox.exe" "$ROOT/tests/msgbox.c" -lkernel32 -luser32

echo "built $ROOT/wow64x86.dll"
"$BIN/llvm-readobj" --file-headers "$ROOT/wow64x86.dll" | awk '/ImageBase|Characteristics|DLL/'
