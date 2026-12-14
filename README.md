# wow64x86

An interpreter-only WoW64 CPU backend. It is a 64-bit PE DLL (`wow64x86.dll`)
that runs 32-bit x86 Windows code inside a 64-bit Wine process. The guest
never enters hardware compatibility mode, so the host does not need a 32-bit
code segment or an LDT.

That is the gap on OpenBSD amd64. The kernel gives userland a 64-bit user
code segment only, and `sys_machdep` has `AMD64_IOPL` but no `i386_set_ldt`.
Wine's `dlls/wow64cpu` far-jumps through `cs32_sel` (`dlls/ntdll/unix/signal_x86_64.c`:
Linux uses `0x23`, macOS uses `i386_set_ldt`, FreeBSD uses `GUCODE32_SEL`).
On any other platform `ldt_set_entry()` prints `No LDT support on this platform`
and exits. OpenBSD's `emulators/wine` port therefore builds
`--enable-archs=x86_64` only
([Makefile](https://raw.githubusercontent.com/openbsd/ports/master/emulators/wine/Makefile)).
The port already emulates `%gs` for the 64-bit TEB because userland cannot
set that base either.

Wine's `dlls/wow64/syscall.c` `get_cpu_dll_name()` loads whatever DLL is named
by the default value of `HKLM\Software\Microsoft\Wow64\x86`. On x86_64 the
default is `wow64cpu.dll`. The name is not tied to ARM64. A replacement that
exports the `BTCpu*` entry points can run the guest in software.

## What was built

`wow64x86.dll` exports the entry points Wine 11.23 resolves from the CPU
backend (`BTCpuProcessInit`, `BTCpuThreadInit`, `BTCpuSimulate`,
`BTCpuGetContext`, `BTCpuSetContext`, `BTCpuGetBopCode`,
`BTCpuResetToConsistentState`, `BTCpuIsProcessorFeaturePresent`,
`__wine_get_unix_opcode`, and the `BTCpuNotify*` / flush / term hooks).

The guest is a straight interpreter. Integer and x87 opcodes are in
`src/x86_interp.c`. SSE and SSE2 are in `src/sse.c`. Hot instructions are
decoded once into operand structs in `src/x86_fast.c` and replayed from
that cache. The cache is data: handler tags and operands, never host
machine code, and nothing is mapped writable and executable. A store into
a page that holds a cached block drops that page, and the Wine
`BTCpuNotifyMemory*` / flush hooks do the same. Arithmetic flags are
filled in only when a later instruction reads them. The guest MXCSR stays
installed across a run of SSE ops and is flushed on `stmxcsr`, `fxsave`,
a syscall, or return to Wine. Syscalls and Wine Unix calls follow the
same transition as Wine's own `wow64cpu`:

- `BTCpuGetBopCode` returns a readable `int $0x2e; ret` in the DLL (below 4GB).
  The bytes are data. The host CPU never executes them.
- A call to that address is an NT syscall. The interpreter pops the stub's
  return address, passes the argument pointer at `esp+8` (past the stub
  return and the caller's return) to `Wow64SystemServiceEx`, then resumes
  at the `ret $N` in the i386 ntdll stub.
- `__wine_get_unix_opcode` is the same idea for `__wine_unix_call`: handle
  (64-bit), code, and args, then `esp` advanced by 20.
- `%fs` is the 32-bit TEB at `NtCurrentTeb() + WowTebOffset` (byte offset
  `0x180c` in Wine's `TEB64`). No `fs32_sel` is loaded.
- `WOW64_CPUFLAGS_SOFTWARE` is set so wow64 creates the cross-process work list.
- CPUID leaf 1 reports an i686 with FPU, TSC, MSR, CX8, CMOV, MMX, FXSR,
  SSE, and SSE2. It does not report SSE3 or later. `BTCpuIsProcessorFeaturePresent`
  matches that (`PF_XMMI_INSTRUCTIONS_AVAILABLE`, `PF_XMMI64_INSTRUCTIONS_AVAILABLE`,
  `PF_MMX_INSTRUCTIONS_AVAILABLE`, `PF_SSE_DAZ_MODE_AVAILABLE`).
- XMM, MXCSR, and the x87 image are written into `WOW64_CONTEXT.ExtendedRegisters`
  in FXSAVE layout on every syscall (`x86_commit_fpstate` / `x86_apply_fpstate`),
  and `fxsave` / `fxrstor` use the same image.

There is no JIT and no writable-and-executable mapping. The DLL is linked
`NXCOMPAT`, image base `0x6f000000`, large-address-aware cleared, dynamic
base off. On the Linux test run Wine mapped it at `0x6f000000`.

## Why not Box64

Box64 is MIT, and its interpreter can run with the dynarec switched off,
but the WoW64 DLL is not an x86_64-PE target.

- `CMakeLists.txt` builds `wowbox64` only inside `if(WOW64 AND ARM_DYNAREC)`.
  The external project is `wine/wow64`, and the toolchain file is the
  aarch64 MinGW one. RV64 and LoongArch dynarecs are not on that path either.
- `wine/wow64/wowbox64.c` `EmitInterruption` jumps through
  `SEHFrameTrampoline2Args`, which is aarch64 assembly (`.seh_proc`,
  `blr x2`). That file does not compile as an x86_64 PE DLL.
- The build passes the ARM dynarec sources into the DLL. The dynarec's job
  is to write host code and run it. Shipping that, even with
  `BOX64_DYNAREC=0`, means a reviewer has to audit a code generator for W^X.
  OpenBSD ports do not grant `wxallowed` for a new JIT inside Wine when
  Wine itself does not already need it for this path.
- The interpreter is the x86_64 emulator (`src/emu/x64run*.c`) plus Box32,
  on the order of the whole Box64 tree, not a small CPU-backend shim.
  Vendoring it into `emulators/wine`, or as a bundle of a library that
  would be its own port, fails the "small, reviewable diff" bar. Box64 is
  not already an OpenBSD port.

FEX dropped its x86_64 host. Hangover targets aarch64. Neither is a donor
for this DLL.

A from-scratch interpreter is the piece that can stay ISC, W^X-clean, and
small enough to read. It is also incomplete. That tradeoff is the whole
upstreamability question below.

## What ran

Host: Linux x86_64, Wine 11.23 `--enable-archs=i386,x86_64`, llvm-mingw
20261202. Prefix `~/wine-native`. The i386 PE side was rebuilt with
`-march=i686 -msse2 -mfpmath=sse` (no `-mno-sse`). Registry value
`wow64x86.dll` unless a row says `wow64cpu`.

`tests/sse_suite.exe` is a 32-bit program compiled `-msse2 -mfpmath=sse`.
It runs packed and scalar float and double arithmetic, compares (including
`comiss` / `ucomiss`), conversions under all four MXCSR rounding modes,
integer SIMD (padd/psub/pmul/pcmp/pack/punpck/pand/pxor/pmovmskb/pshufd/shifts),
`rsqrtps`/`rcpps`, `fxsave` of MXCSR and `xmm0`,
NaNs, infinities, denormals, DAZ, FTZ, a divide-by-zero that sets MXCSR
flags, and 48 rounds of a deterministic LCG that mixes those edge values
into otherwise random bits. Output is hex, one result per line.

`tests/sha256_bench.exe` is compiled the same way. It computes Adler-32
(the RFC 1950 checksum zlib uses) over 256KB, SHA-256 of `"abc"` (the NIST
vector), SHA-256 of that buffer eight times, and a scalar float reduction
so `-mfpmath=sse` is actually in the loop.

`tests/branch_bench.c` is a jump-table and conditional loop (clang turned
the indirect calls into `jmp [disp+reg*4]`). `tests/lz_bench.c` is a small
LZ77 compressor with a hash chain, expanded and checked against the
original, four passes over 64KB. It is the shape of deflate, not zlib's
own source.

| Program | before | after | wow64cpu |
| --- | --- | --- | --- |
| `tests/bench.exe` (20e6 integer LCG) | 1.29 s | 0.46 s | 0.050 s |
| `tests/sse_bench.exe` (vector saxpy + paddd) | 0.91 s | 0.58 s | 0.042 s |
| `tests/branch_bench.exe` | 0.87 s | 0.65 s | 0.034 s |
| `tests/sha256_bench.exe` | 2.61 s | 2.32 s | 0.037 s |
| `tests/lz_bench.exe` | 0.42 s | 0.31 s | 0.028 s |

Every after-run printed the same result as native: `bench 27057501`,
`ssebench 94013791`, `branch e73f9900 00000001`, the NIST SHA-256 of
`"abc"`, and `lz 00020020`. The 6303-line SSE suite was re-run after the
cache and still matched native with **0 mismatches**.

Wall-clock includes Wine startup. The integer loop went from about 26×
native to about **9×**. The SSE bench went from about 24× to about **14×**.
The jump-table loop went from about 28× to about **19×**. SHA-256 went
from about 79× to about **63×**. The LZ77 loop went from about 15× to
about **11×**. The cache is one process-wide table, **7.3 MB**
(`x86_cache_bytes()` is 7634944: 8192 decoded blocks plus a 4KB-page map).

What the profile actually rewarded: the LCG is five specialized ops
(`imul`, `add`, `inc`, `cmp [esp]`, `jb`) whose flag results are mostly
dead, and the SSE loop is `movups` / `addps` / `movdqu` / `paddd` with
MXCSR left alone between them. SHA-256 is still dominated by instructions
that miss the fast forms. `-O3` made the integer bench slower (0.68 s vs
0.46 s at `-O2`) and did not move the SSE bench, so the DLL stays at
`-O2`. LTO is not enabled.

`tests/msgbox.exe` still does not display a window. This Wine was configured
`--without-x`, and both backends fail the same way after user32 parses the
dialog. A real display was not tested.

## What does not work

- SSE3 and later (`haddps`, `movddup`, `pshufb`, AES-NI, AVX). Those stop
  with `unimpl` and the process exits 1.
- x87 arithmetic still runs in 64-bit `double`, not an 80-bit register file.
  `fxsave` / `fxrstor` convert those doubles through the host x87 unit, so
  ordinary values round-trip, but 80-bit temporaries and instructions such
  as `fsin`, `fprem`, `fyl2x`, and `f2xm1` are not implemented. MMX is a
  separate `mm0`–`mm7` file; it is not aliased with the x87 stack the way
  the hardware aliases them.
- An unmasked MXCSR exception sets the sticky flag and then stops the
  interpreter. It does not enter the 32-bit exception dispatcher with a
  precise guest EIP. Masked exceptions (the usual `0x1F80` default) return
  the hardware result and the sticky flags, which is what the suite checks.
- Guest exception delivery reports the context last written at a syscall,
  not the faulting guest EIP, when the fault is a host access inside the
  interpreter. Guard-page growth still works: Wine's signal handler restarts
  the host load/store after committing the page.
- The decoded-block cache is process-wide and not locked. Two wow64
  threads decoding the same slot at once is untested.
- No test covered an installer, a GUI program on a real display, Direct3D,
  or more than one guest thread doing real work. Callbacks and
  `WOW64_CPURESERVED_FLAG_RESET_STATE` are implemented the way wow64cpu and
  wowbox64 do them; only the console path was observed end to end.
- OpenBSD was not booted. The patch below was dry-run against Wine 11.23
  sources only.

## Build on Linux

```sh
# llvm-mingw UCRT Linux tarball, unpacked so that bin/x86_64-w64-mingw32-clang exists
LLVM_MINGW=/path/to/llvm-mingw ./build.sh
cc -O2 -Wall -Wextra -Werror -c -o /tmp/xi.o src/x86_interp.c
cc -O2 -Wall -Wextra -Werror -c -o /tmp/xf.o src/x86_fast.c
cc -O2 -Wall -Wextra -Werror -c -o /tmp/ss.o src/sse.c
cc -O2 -Wall -Wextra -Werror -o /tmp/host_test tests/host_test.c /tmp/xi.o /tmp/xf.o /tmp/ss.o
/tmp/host_test
cc -O2 -Wall -Wextra -o /tmp/sse_host tests/sse_host.c /tmp/xi.o /tmp/xf.o /tmp/ss.o -lm
/tmp/sse_host
```

`build.sh` links `wow64x86.dll` with lld and then clears
`IMAGE_FILE_LARGE_ADDRESS_AWARE` and the high-entropy-VA DLL characteristic.
lld's MinGW driver has `--large-address-aware` and no matching disable flag.

Wine, from a Wine 11.23 tree, with llvm-mingw or a MinGW gcc that accepts
the same flags:

```sh
mkdir build && cd build
export i386_CFLAGS="-g -O2 -march=i686 -msse2 -mfpmath=sse"
../configure --enable-archs=i386,x86_64 --disable-tests --prefix=$HOME/wine-install
make -j"$(nproc)"
make install
```

`--enable-archs=i386,x86_64` cross-compiles the i386 PE DLLs. It does not
build 32-bit Unix libraries and it does not execute 32-bit code. That is
true on OpenBSD as well: the Unix side stays amd64, and `clang-pe` already
used by the port is a cross compiler.

Run:

```sh
export PATH=$HOME/wine-install/bin:$PATH
export WINEPREFIX=$HOME/wine-wow64x86
export WINEDEBUG=-all
wine tests/hello.exe
cp wow64x86.dll "$WINEPREFIX/drive_c/windows/system32/wow64x86.dll"
wine reg add 'HKLM\Software\Microsoft\Wow64\x86' /ve /d wow64x86.dll /f
wine tests/hello.exe
WOW64X86_LOG=1 wine tests/hello.exe
```

The first `wine tests/hello.exe` creates the prefix under `wow64cpu` and
checks the i386 Wine build. The copy into `drive_c/windows/system32` is
required. Wine will see the DLL on `WINEDLLPATH` and skip it with
`not a builtin`.

## OpenBSD

Untested. The port patch is
`openbsd/patch-dlls_ntdll_unix_signal_x86_64_c-wow64x86`, against Wine 11.23
(`emulators/wine` as of this writing). `patch --dry-run -p0` applies it to
unpatched `dlls/ntdll/unix/signal_x86_64.c`. It does not overlap the port's
existing `patch-dlls_ntdll_unix_signal_x86_64_c` (gs emulation, signal
fixups). Apply it after that patch.

What the patch does, only when a WoW TEB exists (a 32-bit process):

- Reads `HKLM\Software\Microsoft\Wow64\x86`, or `WINE_WOW64_CPU` if that
  variable is set.
- If the value is missing or `wow64cpu.dll`, behaviour stays the current
  one: `ldt_alloc_entry()` runs and `ldt_set_entry()` exits. wow64cpu cannot
  work on OpenBSD, and the patch does not pretend it can.
- If the value is anything else, it does not allocate an LDT entry, leaves
  `fs32_sel` at 0, and stores `cs32_sel = 0x23` only as a guest-context
  sentinel. Nothing loads that selector. The interpreter's `%fs` base is
  `WowTebOffset`.
- A 64-bit process has no WoW TEB, so `signal_alloc_thread` and the
  `cs32_sel` block are skipped. The port's `%gs` emulation is untouched.

The wine port also has to grow an i386 PE build, or there is nothing for
the interpreter to run:

```
CONFIGURE_ARGS = --enable-archs=i386,x86_64 --with-mingw
CONFIGURE_ENV += i386_CC="${WRKDIR}/bin/clang-pe" \
    i386_CFLAGS="-g -O2 -march=i686 -msse2 -mfpmath=sse"
```

`files/clang-pe` is already a thin wrapper around base clang plus the PE
resource dir. Wine passes `-target i686-windows` itself. No new toolchain
and no network fetch at build time beyond Wine's existing distfile. The
DLL should be its own distfile (this tree), checksummed, built with that
same clang, not downloaded as a binary.

Build the DLL on OpenBSD with the port's clang, after the PE resource dir
exists the way the wine port already builds it:

```sh
clang --target=x86_64-windows -fuse-ld=lld \
    -shared -nostartfiles \
    -Wl,--image-base,0x6f000000 \
    -Wl,--nxcompat -Wl,--disable-dynamicbase \
    -Wl,-entry,DllMainCRTStartup \
    -o wow64x86.dll src/wow64x86.c src/x86_interp.c src/x86_fast.c src/sse.c -lntdll
```

Then clear `IMAGE_FILE_LARGE_ADDRESS_AWARE` the way `build.sh` does. Point
`--target` and `-resource-dir` at the same clang the wine port's `clang-pe`
uses. That command was not executed on OpenBSD.

For a user whose prefix is `~/.wine-steam`, after the patched Wine package
and the DLL are installed:

```sh
export WINEPREFIX=$HOME/.wine-steam
export WINEDEBUG=-all
cp /usr/local/share/wow64x86/wow64x86.dll \
    "$WINEPREFIX/drive_c/windows/system32/wow64x86.dll"
wine reg add 'HKLM\Software\Microsoft\Wow64\x86' /ve /d wow64x86.dll /f
wine reg query 'HKLM\Software\Microsoft\Wow64\x86'
wine "$WINEPREFIX/drive_c/windows/syswow64/some32bit.exe"
```

`/usr/local` is `${LOCALBASE}` when that is the default. The DLL has to
land in the prefix `system32` (the 64-bit Wine system directory), not in
`syswow64`. `syswow64` is where the 32-bit guest DLLs live. To put wow64cpu
back:

```sh
wine reg add 'HKLM\Software\Microsoft\Wow64\x86' /ve /d wow64cpu.dll /f
```

Optional, same effect as the registry if the registry is not readable yet
during `signal_init_process`:

```sh
export WINE_WOW64_CPU=wow64x86.dll
```

## Upstreamability

Checked against the [OpenBSD ports guide](https://www.openbsd.org/faq/ports/guide.html)
and the wine port as it stands (`PERMIT_PACKAGE=Yes`, LGPLv2.1+, base clang,
`clang-pe`, no network during the build, patches as `patch-*` files).

**Verdict: a reviewer would not take this into `emulators/wine` as it is.**
The shape that is even worth sending is a separate small port for the DLL
plus the signal patch above. That package would still sit until the
interpreter can run a real 32-bit program the maintainer cares about.
SSE and SSE2 now match native wow64cpu on the suite below; what is left
is SSE3+, 80-bit x87, precise guest faults, and someone who will keep the
`BTCpu*` exports in sync with Wine.

What a reviewer would raise:

- **Code size and maintenance.** `src/x86_interp.c` is a new i386 core.
  OpenBSD already has several emulators; another one needs an owner. Wine's
  CPU-backend structure moves (the export list in `dlls/wow64/syscall.c` is
  longer than the old `wow64cpu` page on source.winehq.org). Every Wine
  release in the port can break the DLL. thfr's port already carries a
  large ntdll/server patch set. Adding an in-tree interpreter on top of
  that is the wrong layer.
- **The i386 arch switch is the big wine diff, not the signal patch.**
  `--enable-archs=i386,x86_64` builds a second copy of every PE DLL. That
  doubles a lot of the package, the plist, and the time `clang-pe` spends
  in the build. It is justified only if 32-bit programs actually run. A
  console hello is not that justification. The signal patch itself is
  small and does not affect 64-bit processes; that part is reviewable.
- **SSE2 is implemented; later SIMD is not.** The 0F / 66 0F / F2 0F / F3 0F
  maps for SSE and SSE2 are in `src/sse.c`, and a 6303-line suite matched
  native wow64cpu with zero mismatches, including an LCG of random bits,
  NaNs, denormals, and rounding. Wine's i386 DLLs were rebuilt with
  `-msse2 -mfpmath=sse` and a console hello still runs. SSE3, SSSE3, SSE4,
  and AVX are still refusals. A lot of 32-bit Windows software from the
  last decade uses those. x87 is still a 64-bit stack, and MMX is not
  aliased with it.
- **Performance.** A decoded-block cache (data only, 7.3 MB) cut the
  integer LCG from about 26× native to about 9×, and the SSE bench from
  about 24× to about 14×. SHA-256 is still about 63× and a jump-table
  loop about 19×. That is the gain from not decoding the hot ops twice
  and from not swapping MXCSR on every SSE instruction. It is not in
  the range of wow64cpu. A JIT would close the rest and would also need
  `wxallowed`. This tree does not generate code. The ports tree has
  accepted JITs in other emulators. It should not get one folded into
  Wine. An interpreter at this speed will be judged on whether real
  programs are usable.
- **`%gs` and `%fs`.** The port's gs emulation is for the *64-bit* TEB,
  inside ntdll unix, because OpenBSD will not let userland set `%gs`.
  This DLL calls `NtCurrentTeb()` like every other 64-bit PE DLL, so it
  rides that existing fault handler. Guest `%fs` is different: it is not
  a CPU register here, it is `WowTebOffset` added in the interpreter.
  Those two mechanisms do not share state, which is what you want, but a
  reviewer will ask what happens when 64-bit code inside a Wine syscall
  (gs emulation) nests with the interpreter (fs base) and with an
  exception. That path was not tested on OpenBSD. `BTCpuResetToConsistentState`
  does not yet recover a precise guest EIP from a host fault.
- **License and bundling.** ISC for this tree, LGPLv2.1+ for Wine. No
  bundled copy of a library that is already a port. Box64's MIT license
  would have been acceptable; its size and its dynarec would not. Do not
  vendor Box64 to fill the remaining SSE3 and x87 gaps without splitting
  an interpreter-only library and deleting the code generator.
- **W^X and security.** The DLL requests no extra `wxallowed`. It does not
  change 64-bit behaviour when the registry still says `wow64cpu.dll`.
  The BOP page is read-only data in the image, not an RWX thunk. The
  remaining security note is the usual one for an interpreter in-process:
  a guest bug becomes a host fault in the Wine process, which is already
  how wow64cpu works, and the interpreter is a large new attack surface
  inside that process. `NtCurrentTeb()` still depends on the port's gs
  emulation; this DLL does not try to set `%gs` itself.

What would have to change before a send to ports@:

1. SSE3/SSSE3 at least, and an 80-bit x87 file that is aliased with MMX,
   so typical MSVC binaries do not stop on the first uncommon opcode.
2. A precise guest context on host faults, including unmasked MXCSR
   exceptions, delivered to 32-bit ntdll.
3. One real program the maintainer can try: a small installer or a known
   32-bit GUI app, on OpenBSD -current, with the display driver the wine
   port already uses. Document the speed honestly.
4. Keep the wine change to the signal patch plus `i386` in
   `--enable-archs` and `i386_CC`. Put the DLL in its own port with a
   versioned distfile, `PERMIT_PACKAGE=Yes`, and a checksum. No network
   in the build.
5. A person who will update the `BTCpu*` exports when Wine does.

Until those are true, the useful artifact is this prototype and the
signal patch, not a ports commit.
