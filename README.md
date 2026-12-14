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

The guest is a straight interpreter in `src/x86_interp.c`. Syscalls and
Wine Unix calls are the same transition Box64's wowbox64 uses, checked
against Wine's own `wow64cpu`:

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
- CPUID leaf 1 reports an i686 with FPU, TSC, CX8, and CMOV, and without
  MMX/SSE. `BTCpuIsProcessorFeaturePresent` matches that.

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

Host: Linux x86_64, Wine 11.23 built `--enable-archs=i386,x86_64` with
`i386_CFLAGS=-march=i686 -mno-sse -mno-sse2 -mfpmath=387 -fno-tree-vectorize`,
llvm-mingw 20261202. Prefix `~/wine-native`. Registry default value
`wow64x86.dll`. Three runs of each timing.

| Program | wow64x86 | wow64cpu |
| --- | --- | --- |
| `tests/hello.exe` (console WriteFile) | prints `hello from i386`, exit 0, ~0.048 s | same text, exit 0, ~0.025 s |
| `tests/bench.exe` (20,000,000 LCG steps) | `bench 27057501`, ~1.43 s | `bench 27057501`, ~0.048 s |
| `tests/msgbox.exe` | exit 255, dialog template parsed, then `nodrv_CreateWindow` | exit 255, same missing-driver error |

Subtracting the hello startup from the benchmark leaves about 1.38 s of
guest loop under the interpreter and about 0.024 s under wow64cpu, roughly
**60×** for this integer loop. Startup of the tiny console program is about
2× (0.048 s vs 0.025 s) because most of that is Wine, not the guest.

`tests/msgbox.exe` is not a displayed window. This Wine was configured
`--without-x`, and both backends die the same way: user32 parses the
message-box dialog, then `nodrv_CreateWindow` reports that the graphics
driver is missing. A window on a Wine build that has a real display driver
was not tested.

`tests/sse_probe.c` executes `addps %xmm0, %xmm0` and the interpreter stops.
(`xorps` is implemented; `addps` is not.)
CPUID does not advertise SSE, and the i386 half of Wine has to be built
without it. A default clang i686 target (SSE2 on) will not get through
ntdll.

## What does not work

- SSE, SSE2, AVX, and most MMX. The process logs `unimpl` and
  `NtTerminateProcess`s.
- x87 is a `double` stack plus the control/memory forms ntdll and a
  `-mfpmath=387` compiler actually hit (fld/fst/fild/fist, fadd/fsub/fmul/fdiv,
  fldcw/fnstcw, fninit, fld1/fldz). It is not 80-bit, and many transcendental
  and transcendental-adjacent opcodes are still `unimpl`.
- Guest exception delivery reports the context last written at a syscall,
  not the faulting guest EIP, when the fault is a host access inside the
  interpreter. Guard-page growth still works: Wine's signal handler restarts
  the host load/store after committing the page.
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
cc -O2 -Wall -Wextra -Werror -o /tmp/host_test tests/host_test.c src/x86_interp.c
/tmp/host_test
```

`build.sh` links `wow64x86.dll` with lld and then clears
`IMAGE_FILE_LARGE_ADDRESS_AWARE` and the high-entropy-VA DLL characteristic.
lld's MinGW driver has `--large-address-aware` and no matching disable flag.

Wine, from a Wine 11.23 tree, with llvm-mingw or a MinGW gcc that accepts
the same flags:

```sh
mkdir build && cd build
export i386_CFLAGS="-g -O2 -march=i686 -mno-sse -mno-sse2 -mfpmath=387 -fno-tree-vectorize"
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
    i386_CFLAGS="-g -O2 -march=i686 -mno-sse -mno-sse2 -mfpmath=387 -fno-tree-vectorize"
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
    -o wow64x86.dll src/wow64x86.c src/x86_interp.c -lntdll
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
interpreter can run a real 32-bit program the maintainer cares about, with
SSE handled honestly, and with someone who will keep the interpreter in
sync with Wine's `BTCpu*` set.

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
- **SSE.** The interpreter is wrong for a default i686 clang, which emits
  SSE2. Forcing `-mno-sse` on Wine's i386 DLLs is a local workaround, and
  it does not help a third-party 32-bit EXE that was built with SSE2
  (almost all of them). Until SSE2 is implemented, or the port states a
  hard "no SSE2 binaries" limit, this cannot replace wow64cpu for the
  programs people want (installers, old games, 32-bit audio plugins).
- **Performance.** About 60× on a 20-million-iteration integer loop against
  native wow64cpu on this machine. A JIT would close that and would also
  need `wxallowed` and a W^X design (write the page, then `mprotect` to
  executable, never write-and-execute). The ports tree has accepted JITs
  in other emulators with `wxallowed`. It should not accept one that is
  half-finished and folded into Wine. An interpreter that is this slow
  will be judged on whether the programs are usable at all.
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
  vendor Box64 to "finish SSE" without splitting an interpreter-only
  library and deleting the code generator.
- **W^X and security.** The DLL requests no extra `wxallowed`. It does not
  change 64-bit behaviour when the registry still says `wow64cpu.dll`.
  The BOP page is read-only data in the image, not an RWX thunk. The
  remaining security note is the usual one for an interpreter in-process:
  a guest bug becomes a host fault in the Wine process, which is already
  how wow64cpu works, and the interpreter is a large new attack surface
  inside that process. `NtCurrentTeb()` still depends on the port's gs
  emulation; this DLL does not try to set `%gs` itself.

What would have to change before a send to ports@:

1. SSE2 (at least) so normal MinGW and MSVC 32-bit binaries run, and so
   Wine's i386 DLLs can be built with the compiler's default.
2. A precise guest context on host faults, and a test that an exception
   in the guest is delivered to 32-bit ntdll.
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
