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

## The bugs

Symbolicating the game's crash dumps (both the automatic
`%LOCALAPPDATA%\Dakar2Game\Saved\Crashes\*\UE4Minidump.dmp` reports and a
manual full-process dump taken during a freeze) against
`Dakar2Game-Win64-Shipping.pdb` reveals **two separate, unrelated bugs** in
the shipped D3D12 renderer backend:

**Bug 1 — dangling-texture use-after-free** (the more common "Fatal Error" crash):

```
FRHICommandListExecutor::ExecuteInner_DoExecute
 -> FD3D12CommandContext::RHIEndTransitions          (or RHISetShaderTexture, etc.)
  -> ProcessResource<lambda>
   -> FD3D12CommandContext::RetrieveTextureBase
    -> GetD3D12TextureFromRHITexture                  <-- jumps through a dangling
                                                            pointer into freed/zeroed
                                                            heap memory
```

An `EXCEPTION_ACCESS_VIOLATION` of the "execute" kind — the CPU tries to run
code at an address that turns out to be freed heap memory, not a real
function. Confirms a stale/dangling engine object being used after it was
already destroyed.

**Bug 2 — residency-manager linked-list corruption** (causes what looks like
a total freeze, not a crash dialog):

```
FD3D12CommandListManager::ExecuteAndIncrementFence
 -> D3DX12Residency::ResidencyManager::ExecuteCommandLists
  -> ResidencyManagerInternal::ExecuteSubset -> ProcessPagingWork
   -> LRUCache::ObjectReferenced -> RemoveEntryList        <-- writes through
                                                                 a corrupted
                                                                 "next" pointer
                                                                 in a doubly-
                                                                 linked list
```

This one is a `write`-type access violation during a completely normal
per-frame GPU command submit. Unreal's own exception handler catches it and
blocks the whole process waiting on the external `CrashReportClient.exe`
helper to finish — which can look exactly like the game hanging/freezing
rather than crashing, especially if that helper's dialog ends up hidden
behind the game window.

Both are bugs in the shipped game binary, not a driver or overlay problem
(both were ruled out during investigation — see [NOTES.md](NOTES.md) for the
full trail, including dead ends: RTSS/RivaTuner was *not* the cause, forcing
`-dx11` doesn't work because this build wasn't cooked with D3D11 shaders, and
Bug 2 is not exclusive to shutdown as initially assumed — it's been observed
mid-session too).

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
3. **Installs a Vectored Exception Handler** with two independent recovery
   paths:
   - **Bug 1**: on the confirmed fault signature (execute-type AV, address
     outside any loaded module, originating inside the RHI command
     executor), uses `RtlVirtualUnwind` to cleanly unwind back to the RHI
     command loop's dispatch point and continue to the next command —
     skipping only the one GPU command that would have crashed.
   - **Bug 2**: on a write-type AV at the exact instruction address of the
     confirmed corrupted linked-list write, skips forward past the ~11
     instructions doing the (corrupted) relink and resumes at the loop's
     continuation check — no stack unwinding needed, since the loop's
     bookkeeping is already updated before the faulting code runs.

No bytes of the game's own executable or `.pak` files are ever touched.
Removing `dwmapi.dll` fully reverts to stock behavior.

## What this does and doesn't fix

- ✅ Covers both confirmed bugs above, including the mid-session freeze.
- ❌ Does not fix crashes unrelated to these two specific bugs (corrupted
  installs, GPU driver issues, etc.). Run Epic Games Launcher's "Verify"
  and keep your GPU driver current regardless.
- ⚠️ Both recoveries are damage control, not a real fix — the underlying
  corruption that causes them isn't addressed, just its visible symptom at
  one specific point. In rare cases you may see a very minor visual glitch
  (a texture/shadow not updating for one frame) where a recovery fires.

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
dakar_uaf_guard v2 attached; forwarding init missing=0/44           <- confirms it loaded correctly
Recovered UAF #1: skipped faulting RHI command (fault @...)         <- Bug 1 caught and avoided
Recovered residency-LRU write-AV #1: skipped corrupted LRU touch    <- Bug 2 caught and avoided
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
