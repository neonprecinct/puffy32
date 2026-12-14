# Test plan

Linux x86_64 stands in for OpenBSD. The backend never enters 32-bit
hardware mode, so a Linux host with a 32-bit code segment does not make
the test weaker. Nothing here was run on OpenBSD.

## Build

1. Unpack llvm-mingw (a UCRT Linux tarball from the llvm-mingw releases).
2. `LLVM_MINGW=/path/to/llvm-mingw ./build.sh`
3. Build upstream Wine 11.23 with `--enable-archs=i386,x86_64` and
   `i386_CFLAGS` including `-march=i686 -msse2 -mfpmath=sse`. The i386
   PE DLLs may contain SSE2. CPUID advertises SSE and SSE2 and not SSE3.

## Host checks, before Wine

```
cc -O2 -Wall -Wextra -Werror -c -o /tmp/xi.o src/x86_interp.c
cc -O2 -Wall -Wextra -Werror -c -o /tmp/xf.o src/x86_fast.c
cc -O2 -Wall -Wextra -Werror -c -o /tmp/ss.o src/sse.c
cc -O2 -Wall -Wextra -Werror -o /tmp/host_test tests/host_test.c /tmp/xi.o /tmp/xf.o /tmp/ss.o
/tmp/host_test
cc -O2 -Wall -Wextra -o /tmp/sse_host tests/sse_host.c /tmp/xi.o /tmp/xf.o /tmp/ss.o -lm
/tmp/sse_host
```

Covers add/cmp/jcc, call/ret, memory operands, shifts, `rep movsb`,
`fs:` loads, and `lock cmpxchg`.

## Wine

```
export PATH=/path/to/wine/bin:$PATH
export WINEPREFIX=$HOME/wine-wow64x86
export WINEDEBUG=-all
cp wow64x86.dll "$WINEPREFIX/drive_c/windows/system32/"
wine reg add 'HKLM\Software\Microsoft\Wow64\x86' /ve /d wow64x86.dll /f
wine tests/hello.exe
```

Wine ignores a non-builtin DLL that only sits in `lib/wine/x86_64-windows`
(`found in WINEDLLPATH but not a builtin, ignoring`). The copy that runs
is the one in the prefix's `drive_c/windows/system32`.

Pass:

- `tests/hello.exe` prints `hello from i386` and exits 0.
- `tests/bench.exe` prints the same `bench <hex>` value as under
  `wow64cpu.dll`.
- `tests/sse_suite.exe` output is byte-identical under `wow64x86.dll` and
  `wow64cpu.dll` (NaN, inf, denormal, DAZ/FTZ, four rounding modes, and
  the LCG section, rsqrt/rcp, and an `fxsave` of MXCSR and `xmm0`).
  The current run is 6303 lines, 0 mismatches.
- `tests/sse_bench.exe` prints the same `ssebench <hex>` checksum
  (`94013791` on this host).
- `tests/sha256_bench.exe` prints the same `crypt` line, and the second
  field is SHA-256(`"abc"`) =
  `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`.
- `tests/branch_bench.exe` and `tests/lz_bench.exe` print the same line
  as under `wow64cpu.dll`.
- DLL load address is below 4GB (`0x6f000000` unless that base is taken).
- `llvm-readobj --file-headers` shows `ImageBase: 0x6F000000` and file
  characteristics without `IMAGE_FILE_LARGE_ADDRESS_AWARE` (`0x0020`).

Fail / expected stop:

- SSE3 such as `haddps` stops the process (`unimpl`, exit 1). SSE2
  `addps` is implemented and is not a failure probe.
- `tests/msgbox.exe` reaches Wine's dialog template parser and then fails
  in the same way as `wow64cpu` when Wine was built `--without-x`
  (`nodrv_CreateWindow`, graphics driver missing). A real window needs a
  Wine build with a working display driver. That configuration was not
  tested.

Switch back to hardware WoW64 with:

```
wine reg add 'HKLM\Software\Microsoft\Wow64\x86' /ve /d wow64cpu.dll /f
```

## OpenBSD

Not run. After the port patch and an i386-enabled Wine build, the same
prefix steps apply with `WINEPREFIX=$HOME/.wine-steam`. Confirm a 64-bit
program still runs before and after the registry value is set, and that
a 32-bit hello does not print `No LDT support on this platform`.
