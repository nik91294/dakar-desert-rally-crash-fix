# Investigation notes

Kept for anyone hitting a related issue, extending this fix, or wanting to
verify the reasoning rather than just trusting the binary.

## Symptom

Random "Fatal Error" crash to desktop, no consistent trigger, worse in Sport
mode with many AI cars. Crash reports land in
`%LOCALAPPDATA%\Dakar2Game\Saved\Crashes\<id>\` as `UE4Minidump.dmp` +
`CrashContext.runtime-xml`.

## Dead ends (ruled out, in case others are chasing the same leads)

- **RivaTuner Statistics Server / MSI Afterburner**: an early theory, because
  `RTSSHooks64` shows up in several crash callstacks. Turned out to be a
  crash-reporter artifact — the fault address is far outside any loaded
  module, and the stack walker falls back to "nearest module by base
  address," which happened to be RTSS's very-low-based DLL. Confirmed via:
  RTSS's own `.dll` is ~1.7MB but the reported "offset" into it was over
  1000GB (impossible), and disabling RTSS hooking entirely for this game did
  not stop the crash.
- **Forcing `-dx11`**: a commonly suggested community fix. Doesn't work for
  this build — passing `-dx11` on the command line is silently ignored;
  `RHI.RHIName` in the crash telemetry still reports `D3D12` regardless. This
  Epic Games Store build appears to only have D3D12 shader permutations
  cooked (likely because DLSS Frame Generation requires D3D12).
- **DLSS Frame Generation**: disabling it (`DLSSGMode=0` in
  `GameUserSettings.ini`) is still worth doing — some crash variants involve
  NVIDIA's Streamline interposer (`dlss_g`/`interposer` in the stack) — but
  it does not fix the core use-after-free by itself.

## Root cause, confirmed via symbol resolution

The game ships `Dakar2Game-Win64-Shipping.pdb` right next to the exe. Loading
a crash's `.dmp` in WinDbg/cdb with that symbol path resolves the previously
opaque `Dakar2Game-Win64-Shipping.exe+0x2c0cc22`-style offsets into real
Unreal Engine function names:

```
cdb -z UE4Minidump.dmp -y "srv*;<path to Binaries\Win64>" -c "!analyze -v; kb; q"
```

This produced a consistent call chain (see README) landing in
`GetD3D12TextureFromRHITexture`, and disassembly at the faulting instruction
showed the CPU attempting to execute all-zero bytes — the signature of a
vtable call through a pointer into memory that was freed and zeroed, i.e. a
genuine use-after-free in the engine's own D3D12 resource-transition code.
Confirmed independent of GPU driver, RTSS, and DLSS settings.

## Fix iteration history

1. **v1** copied the real `dwmapi.dll` into the game folder as
   `dwmapi_orig.dll` and used PE export forwarders. This broke the game
   entirely (`STATUS_ORDINAL_NOT_FOUND`) — a system DLL loaded from a
   non-standard path can fail to resolve its own dependencies correctly.
2. **v2 attempt 1** loads the genuine `dwmapi.dll` from `System32` at
   runtime instead of copying it, with hand-written asm `jmp` thunks per
   export. Still hit `STATUS_ORDINAL_NOT_FOUND` — turned out the .def file
   was assigning fresh sequential ordinals (1..44) instead of preserving the
   real ones (dwmapi.dll's actual ordinal base is 100, non-sequential), and
   something in the process imports at least one DWM function by ordinal.
   Fixed by generating the `.def` with each export's *exact* genuine
   ordinal (see `gen_thunks.py`).
3. **v2 attempt 2**: with loading fixed, the exception handler recovered
   from the crash by returning `nullptr` from the dangling texture lookup —
   but the caller then dereferenced that null a few instructions later,
   just moving the crash slightly. Fixed by using `RtlVirtualUnwind` to
   unwind the entire faulting call (`RHIEndTransitions`) back to its caller,
   simulating a normal `void` return instead of a value that gets used.
4. **v2 attempt 3**: the same bug was observed surfacing from a different
   RHI command (`RHISetShaderTexture`, not just `RHIEndTransitions`).
   Rather than matching per-function, the handler now unwinds to the single
   choke point both share — `FRHICommandListExecutor::ExecuteInner_DoExecute`'s
   post-dispatch instruction, right after it calls each queued RHI command's
   virtual `Execute()`. Disassembly confirms the command-list iterator is
   advanced to the *next* command in a non-volatile register **before** the
   dispatch call, so resuming there cleanly continues the loop, skipping
   only the one command that faulted. This covers every RHI-command variant
   of the bug through one recovery point.

Validated through a ~2 hour real play session with multiple confirmed
recoveries logged and no crash.

## Bug 2: the freeze-not-a-crash

Even with Bug 1 guarded, a later session "stopped responding" with no crash
dialog at all. A full-process dump (Task Manager -> Details -> Create dump
file) loaded in cdb and inspected with `~*kb` (all thread stacks) showed the
RHIThread sitting inside `ntdll!KiUserExceptionDispatch`, mid-dispatch of an
**unrelated** access violation in `D3DX12Residency::Internal::RemoveEntryList`
(inlined into `LRUCache::ObjectReferenced`, inlined into `ProcessPagingWork`),
called from a completely normal per-frame `RHISubmitCommandsHint`. Above that
on the same thread's stack: `ReportCrash` -> `FCrashReportingThread::WaitUntilCrashIsHandled`,
blocked forever on `WaitForSingleObject`. Every other thread was just waiting
on task-graph completion that would never come because the RHIThread was
stuck. So this wasn't really a hang: it was a *second, separate* crash whose
report dialog likely ended up hidden, and Unreal's crash handler blocking the
whole process while it waits for that dialog is what looked like a freeze.

This corrects an earlier assumption in this project: a *different* residency-manager
crash (`EndTrackingObject`/`LRUCache::Remove`, during `FD3D12Heap` teardown)
was seen only at process shutdown, and it was wrongly generalized to "this
subsystem only misbehaves at shutdown." Bug 2 above proves that's false —
the same LRU-list corruption pattern also hits mid-session.

Precise crash site, found via `.fnent`/disassembly (careful: `ln <sym>+0x170`-style
symbol-relative lookups resolve correctly across compiler-generated code
splits; hand-computing "base address + hex offset" does not, and will point
at the wrong function -- learned the hard way mid-investigation):

```asm
mov rcx, [rdx+8]      ; rcx = node->next
mov rax, [rdx]        ; rax = node->prev
mov [rcx], rax         ; node->next->prev = node->prev   <-- CRASHES (rcx corrupted)
... 8 more instructions completing the unlink+relink ...
mov rcx, [r8+8]        ; loop-continuation check -- safe resume point
cmp ebp, [rcx+14h]
jl  <loop top>
```

The loop's bookkeeping (`ebp`, the output-array index, the iterator) is all
updated *before* this relink code runs, so recovery doesn't need stack
unwinding at all -- just move `Rip` forward past the ~11 faulting
instructions to the continuation check. Because this is a `write`-type fault
(not `execute`-type like Bug 1), the "fault address isn't in any loaded
module" heuristic used for Bug 1 doesn't discriminate here (legitimate list
writes also target heap memory outside any module) -- so this guard instead
matches on the *exact instruction address* of the known-bad write, which is
actually a tighter, lower-false-positive check than Bug 1's.
