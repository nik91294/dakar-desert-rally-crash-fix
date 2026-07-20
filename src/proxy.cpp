// Dakar Desert Rally - dwmapi.dll proxy + D3D12 use-after-free crash guard (v2)
//
// v2 change vs v1: does NOT copy the system dwmapi.dll into the game folder.
// Instead it loads the genuine dwmapi.dll from its real System32 path at
// runtime and forwards every export through a jmp thunk (thunks.S). This
// avoids the STATUS_ORDINAL_NOT_FOUND failure that a mislocated copy caused.
//
// Injection vector: the game statically imports dwmapi.dll, so Windows loads
// our same-named DLL from the game's Binaries\Win64 folder first. We forward
// every real DWM export untouched to the genuine module, and additionally
// install a Vectored Exception Handler that recognizes the confirmed
// use-after-free crash signature (execute-type access violation, fault
// address in no loaded module, called from within the game's own module)
// and simulates a clean return instead of letting the process die.
//
// NAMES[] / kExportCount come from names_generated.inc, produced by
// gen_thunks.py from the dwmapi.dll actually installed on THIS machine (see
// README). Do not hand-edit that file. g_real[] is sized generously above
// the real export count so this doesn't need to change if a future Windows
// build adds a couple more exports; thunks.S is regenerated in lockstep so
// its indices always match NAMES[] exactly.

#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstdint>

#include "names_generated.inc"

static const int kMaxExports = 128;  // generous headroom above kExportCount

// The real function pointers, indexed identically to NAMES[] and to the
// offsets baked into thunks.S. Must be a plain C array named g_real.
extern "C" void* g_real[kMaxExports] = { nullptr };

// ---------------------------------------------------------------------------
// Logging (next to the host executable).
// ---------------------------------------------------------------------------
static void LogLine(const char* msg)
{
    char path[MAX_PATH];
    if (!GetModuleFileNameA(nullptr, path, MAX_PATH)) return;
    char* lastSlash = strrchr(path, '\\');
    if (lastSlash) *(lastSlash + 1) = '\0';
    strcat_s(path, MAX_PATH, "dakar_uaf_guard.log");

    FILE* f = nullptr;
    if (fopen_s(&f, path, "a") == 0 && f)
    {
        SYSTEMTIME st; GetLocalTime(&st);
        fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] %s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, msg);
        fclose(f);
    }
}

// ---------------------------------------------------------------------------
// Runtime forwarding: load the genuine dwmapi.dll from System32 (its correct
// location, so its own dependencies resolve normally) and fill g_real[].
// Returns the count of exports that failed to resolve (0 == all good).
// ---------------------------------------------------------------------------
static HMODULE g_selfModule = nullptr;

static int InitForwarding()
{
    LogLine("InitForwarding: entered");

    wchar_t sysdir[MAX_PATH];
    UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { LogLine("InitForwarding: GetSystemDirectory failed"); return kExportCount; }

    wchar_t path[MAX_PATH];
    lstrcpyW(path, sysdir);
    lstrcatW(path, L"\\dwmapi.dll");

    char amsg[MAX_PATH + 64];
    snprintf(amsg, sizeof(amsg), "InitForwarding: loading genuine from %ls", path);
    LogLine(amsg);

    HMODULE real = LoadLibraryW(path);
    if (!real) { LogLine("InitForwarding: LoadLibraryW returned NULL"); return kExportCount; }

    // Guard against the loader returning OUR own module because the base name
    // ("dwmapi.dll") collides -- that would make every forward self-referential.
    if (real == g_selfModule)
    {
        LogLine("InitForwarding: WARNING LoadLibraryW returned OUR module (base-name collision)");
        return kExportCount;
    }

    wchar_t realPath[MAX_PATH] = {0};
    GetModuleFileNameW(real, realPath, MAX_PATH);
    snprintf(amsg, sizeof(amsg), "InitForwarding: genuine module resolved at %ls", realPath);
    LogLine(amsg);

    int missing = 0;
    for (int i = 0; i < kExportCount; ++i)
    {
        g_real[i] = reinterpret_cast<void*>(GetProcAddress(real, NAMES[i]));
        if (!g_real[i]) ++missing;
    }
    return missing;
}

// ---------------------------------------------------------------------------
// Crash guard: Vectored Exception Handler for the confirmed D3D12 UAF.
// ---------------------------------------------------------------------------
static bool AddressInAnyModule(void* addr)
{
    HMODULE hMod = nullptr;
    return GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(addr), &hMod) != 0;
}

static bool AddressInMainModule(void* addr)
{
    HMODULE hMain = GetModuleHandleA(nullptr);
    if (!hMain) return false;
    MODULEINFO mi{};
    if (!GetModuleInformation(GetCurrentProcess(), hMain, &mi, sizeof(mi)))
        return false;
    uintptr_t base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
    uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    return a >= base && a < base + mi.SizeOfImage;
}

static volatile LONG g_recoveryCount = 0;

// Return address inside FRHICommandListExecutor::ExecuteInner_DoExecute right
// after it dispatches a single RHI command via `call [vtable]` (i.e.
// ExecuteInner_DoExecute+0xdb, RVA 0x2C0DFCB). Confirmed identical across
// every crash dump for this shipping build.
//
// This is the universal choke point for the confirmed dangling-texture
// use-after-free: EVERY affected RHI command (RHIEndTransitions,
// RHISetShaderTexture, and any other caller of the buggy
// GetD3D12TextureFromRHITexture) is dispatched from this one call site. The
// executor advances its iterator to the *next* command (into non-volatile rdi)
// BEFORE the dispatch call, so unwinding back here -- which restores rdi --
// lets the loop cleanly continue to the next command, skipping only the one
// that faulted. The dispatched Execute is void, so no return value is needed.
static const DWORD kExecutorDispatchReturnRVA = 0x2C0DFCB;

// Second, independent bug: a write-type access violation inside
// D3DX12Residency::Internal::ResidencyManagerInternal::ProcessPagingWork, in
// an inlined LRU-list "touch" (move-to-head) operation -- a doubly-linked
// list unlink+relink where the node's `next` pointer is corrupted. Confirmed
// via a full-process hang dump: the game didn't visibly crash, it hit this
// AV during a normal per-frame GPU command submit, and froze waiting on
// Unreal's own crash-report handshake (every other thread just piles up
// waiting on the one that's stuck). Unlike the texture UAF above, this
// doesn't need stack unwinding -- the crash sits inside a simple loop whose
// bookkeeping (element count, output array index) is already updated before
// the faulting relink code runs, so recovery is just: skip the ~11
// instructions that do the (corrupted) relink and resume at the loop's
// continuation check. Both RVAs were confirmed via disassembly of this exact
// shipping build (see NOTES.md).
static const DWORD kResidencyTouchCrashRVA  = 0x1FD2B70;
static const DWORD kResidencyTouchResumeRVA = 0x1FD2B94;

static DWORD64 g_mainBase = 0;
static volatile LONG g_residencyRecoveryCount = 0;

static LONG WINAPI VectoredHandler(EXCEPTION_POINTERS* info)
{
    EXCEPTION_RECORD* rec = info->ExceptionRecord;
    CONTEXT* ctx = info->ContextRecord;

    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    if (rec->NumberParameters < 1 || g_mainBase == 0)
        return EXCEPTION_CONTINUE_SEARCH;

    // --- Bug 2: residency-manager LRU-touch write AV (exact-address match) ---
    if (rec->ExceptionInformation[0] == 1)  // write-type
    {
        DWORD64 faultRVA = reinterpret_cast<DWORD64>(rec->ExceptionAddress) - g_mainBase;
        if (faultRVA == kResidencyTouchCrashRVA)
        {
            ctx->Rip = g_mainBase + kResidencyTouchResumeRVA;

            LONG count = InterlockedIncrement(&g_residencyRecoveryCount);
            if (count <= 100)
            {
                char msg[160];
                snprintf(msg, sizeof(msg),
                         "Recovered residency-LRU write-AV #%ld: skipped corrupted LRU touch, resumed loop",
                         count);
                LogLine(msg);
            }
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    // --- Bug 1: dangling-texture execute AV (unwind-based recovery) ---
    // ExceptionInformation[0] == 8 -> execute-type AV (the confirmed root
    // signature: a call through a dangling vtable pointer into freed memory).
    if (rec->ExceptionInformation[0] != 8)
        return EXCEPTION_CONTINUE_SEARCH;

    void* faultAddr = rec->ExceptionAddress;
    if (AddressInAnyModule(faultAddr))
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_mainBase == 0)
        return EXCEPTION_CONTINUE_SEARCH;

    // Work on a copy; only commit if we reach the executor dispatch return.
    CONTEXT work = *ctx;

    // The faulting rip is junk (no prologue ran), so the return address into
    // the caller sits at the top of the stack. Pop it to land on a real frame.
    uintptr_t rsp = static_cast<uintptr_t>(work.Rsp);
    void* returnAddr = *reinterpret_cast<void**>(rsp);
    if (!AddressInMainModule(returnAddr))
        return EXCEPTION_CONTINUE_SEARCH;
    work.Rip = reinterpret_cast<DWORD64>(returnAddr);
    work.Rsp = rsp + 8;

    const DWORD64 targetRip = g_mainBase + kExecutorDispatchReturnRVA;

    // Unwind frame by frame (restoring saved registers/stack each time) until
    // we're back at the executor's post-dispatch instruction, then resume the
    // command loop there -- skipping just the one command that faulted.
    bool recovered = false;
    for (int i = 0; i < 16; ++i)
    {
        if (work.Rip == targetRip) { recovered = true; break; }

        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(work.Rip, &imageBase, nullptr);
        if (!fe) break;  // no unwind info -> can't safely continue

        PVOID handlerData = nullptr;
        DWORD64 establisherFrame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, work.Rip, fe,
                         &work, &handlerData, &establisherFrame, nullptr);
    }

    if (!recovered)
        return EXCEPTION_CONTINUE_SEARCH;  // not the RHI-executor chain -> let it crash

    *ctx = work;  // resume the RHI command loop at the next command

    LONG count = InterlockedIncrement(&g_recoveryCount);
    if (count <= 100)  // rate-limit logging in case it recurs frequently
    {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "Recovered UAF #%ld: skipped faulting RHI command (fault @%p), resumed executor loop",
                 count, faultAddr);
        LogLine(msg);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static PVOID g_veh = nullptr;

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_selfModule = hInst;
        g_mainBase = reinterpret_cast<DWORD64>(GetModuleHandleA(nullptr));
        LogLine("DllMain: DLL_PROCESS_ATTACH entered");
        int missing = InitForwarding();
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "dakar_uaf_guard v2 attached; forwarding init missing=%d/%d", missing, kExportCount);
        LogLine(msg);
        g_veh = AddVectoredExceptionHandler(1 /* CALL_FIRST */, VectoredHandler);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        if (g_veh) RemoveVectoredExceptionHandler(g_veh);
    }
    return TRUE;
}
