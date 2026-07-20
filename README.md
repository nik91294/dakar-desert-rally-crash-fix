# Dakar Desert Rally — "Fatal Error" crash fix (unofficial, community)

Dakar Desert Rally (Unreal Engine 4.27, Windows, Epic Games Store) has a
long-standing intermittent "Fatal Error" crash to desktop. This repo is an
**unofficial runtime patch** that catches the specific bug behind a big chunk
of these crashes and recovers from it instead of crashing, so you can keep
playing.

**This is not an official fix from the developer/publisher.** It's a
workaround built by analyzing the game's own crash dumps against the
`.pdb` debug symbol file the game ships with (which map machine code
addresses back to the original Unreal Engine function names). No game files
are modified, decompiled, or redistributed — this only reads public Windows
API information and the shipped symbol names to build a small companion DLL.
Use at your own risk; see [Disclaimer](#disclaimer).

## The bug

Symbolicating the game's minidumps (`%LOCALAPPDATA%\Dakar2Game\Saved\Crashes\*\UE4Minidump.dmp`)
against `Dakar2Game-Win64-Shipping.pdb` shows a consistent pattern: a **use-after-free**
in the D3D12 renderer backend, in the code that resolves a texture handle while
processing a GPU resource-barrier transition:

```
FRHICommandListExecutor::ExecuteInner_DoExecute
 -> FD3D12CommandContext::RHIEndTransitions          (or RHISetShaderTexture, etc.)
  -> ProcessResource<lambda>
   -> FD3D12CommandContext::RetrieveTextureBase
    -> GetD3D12TextureFromRHITexture                  <-- jumps through a dangling
                                                            pointer into freed/zeroed
                                                            heap memory
```

The crash is an `EXCEPTION_ACCESS_VIOLATION` of the "execute" kind — the CPU
tries to run code at an address that turns out to be freed heap memory, not
a real function. This confirms a stale/dangling engine object is being used
after it was already destroyed. It's a bug in the shipped game binary, not a
driver or overlay problem (both were ruled out during investigation — see
[NOTES.md](NOTES.md) for the full trail, including two dead ends: RTSS/RivaTuner
was *not* the cause, and forcing `-dx11` doesn't work because this build wasn't
cooked with D3D11 shaders).

## The fix

Since there's no source access, the actual buggy code can't be corrected —
only worked around. This DLL:

1. **Installs itself as `dwmapi.dll`** next to the game executable. The game
   already statically imports `dwmapi.dll` (Windows' desktop-composition
   API, unrelated to rendering), so Windows loads this file automatically at
   startup, before the game's own code runs.
2. **Forwards every real DWM export untouched** to the genuine
   `C:\Windows\System32\dwmapi.dll`, loaded from its correct location at
   runtime (not copied — copying it elsewhere breaks its own dependency
   resolution). Ordinal numbers are preserved exactly, since some code
   imports DWM functions by ordinal rather than by name.
3. **Installs a Vectored Exception Handler** that watches for the exact
   fault signature above (execute-type access violation, at an address
   outside any loaded module, originating from inside the RHI command
   executor). When it matches, it uses `RtlVirtualUnwind` to cleanly unwind
   the stack back to the RHI command loop's dispatch point and continues to
   the next command — skipping only the one GPU command that would have
   crashed, instead of killing the whole process.

No bytes of the game's own executable or `.pak` files are ever touched.
Removing `dwmapi.dll` fully reverts to stock behavior.

## What this does and doesn't fix

- ✅ Covers the use-after-free described above, in whichever RHI command it
  surfaces from (confirmed across several different call sites during
  testing).
- ❌ Does **not** cover a separate, unrelated crash in the D3D12 residency
  manager (`D3DX12Residency::...::LRUCache::Remove`) that can occur during
  final process shutdown/teardown. This one only happens as the game is
  closing (after any save is already written), so it costs you nothing but
  an extra crash dialog on exit.
- ❌ Does not fix crashes unrelated to this specific bug (corrupted
  installs, GPU driver issues, etc.). Run Epic Games Launcher's "Verify"
  and keep your GPU driver current regardless.

## Build

Requires Python 3 and a MinGW-w64 GCC toolchain:

```
winget install --id BrechtSanders.WinLibs.POSIX.UCRT
```

Then, from Git Bash (or WSL):

```
./build.sh
```

This regenerates `src/thunks.S` / `src/dwmapi.def` from **your own**
`C:\Windows\System32\dwmapi.dll` before compiling — export ordinals aren't
guaranteed identical across every Windows build, so building fresh on your
machine (rather than using someone else's precompiled binary) avoids that
mismatch entirely. This is also why no prebuilt `dwmapi.dll` is committed to
this repo.

## Install

Copy the built `dwmapi.dll` into:

```
<your game install>\Dakar2Game\Binaries\Win64\dwmapi.dll
```

Launch the game normally through the Epic Games Launcher.

## Verify it's working

A log file appears next to the game executable:
`Dakar2Game\Binaries\Win64\dakar_uaf_guard.log`

```
dakar_uaf_guard v2 attached; forwarding init missing=0/44     <- confirms it loaded correctly
Recovered UAF #1: skipped faulting RHI command (fault @...)   <- a crash was caught and avoided
```

If you see `missing=N/44` with `N > 0`, something in your specific game
build/Windows version doesn't match what this was built against — please
open an issue with your log.

## Uninstall

Delete `dwmapi.dll` from `Dakar2Game\Binaries\Win64`. That's it — nothing
else was changed.

## Disclaimer

This is an unofficial, community-built workaround, provided as-is with no
warranty. It works by intercepting a specific crash signature and skipping
the GPU command that would have caused it; the practical effect when it
triggers is usually invisible, occasionally a very minor visual glitch (e.g.
a texture/shadow not updating for one frame) — a trade-off for staying in
the game instead of crashing to desktop. It has been tested through multi-hour
play sessions but, like the underlying game bug itself, may not cover every
possible trigger. Use at your own risk.
