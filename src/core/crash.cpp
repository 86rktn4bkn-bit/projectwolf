// Crash reporting: logs the faulting guest address and the recompiled function that crashed.
#include "log.h"
#include "guest.h"
#include "../kernel/kernel.h"

#include <vector>
#include <algorithm>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <signal.h>
#include <execinfo.h>
#include <unistd.h>
#include <ucontext.h>
#endif

namespace wolf
{
    // Finds the recompiled guest function whose host code contains the given host address.
    static uint32_t GuestFunctionForHostAddress(uintptr_t pc)
    {
        uintptr_t best = 0;
        uint32_t guest = 0;
        for (size_t i = 0; PPCFuncMappings[i].guest != 0; i++)
        {
            uintptr_t h = reinterpret_cast<uintptr_t>(PPCFuncMappings[i].host);
            if (h <= pc && h > best)
            {
                best = h;
                guest = uint32_t(PPCFuncMappings[i].guest);
            }
        }
        return (pc - best < 0x200000) ? guest : 0;
    }

    // Walks the guest stack (back chain at 0(r1), saved LR at -8 of the caller frame).
    std::string GuestBacktrace(uint32_t r1, int maxFrames)
    {
        std::string out;
        uint32_t fp = r1;
        for (int i = 0; i < maxFrames; i++)
        {
            if (fp < 0x10000 || fp >= 0xC0000000) break;
            uint32_t next = Load32(fp);
            if (next <= fp || next - fp > 0x100000) break;
            uint32_t lr = Load32(next - 8);
            char tmp[16];
            snprintf(tmp, sizeof(tmp), " %08X", lr);
            out += tmp;
            fp = next;
        }
        return out;
    }

    static void Report(uintptr_t pc, uintptr_t faultAddress)
    {
        GuestThread* t = t_currentThread;
        uintptr_t b = reinterpret_cast<uintptr_t>(g_base);
        bool inGuest = faultAddress >= b && faultAddress < b + PPC_MEMORY_SIZE;
        LOGE("CRASH in thread %u (%s): host pc %p, access %p%s%08X",
             t ? t->threadId : 0, t ? t->name.c_str() : "host",
             reinterpret_cast<void*>(pc), reinterpret_cast<void*>(faultAddress),
             inGuest ? " = guest address " : " (not guest memory) ",
             inGuest ? uint32_t(faultAddress - b) : 0u);
        uint32_t fn = GuestFunctionForHostAddress(pc);
        if (fn) LOGE("  in recompiled function sub_%08X", fn);
        if (t && t->ctx)
        {
            PPCContext& c = *t->ctx;
            LOGE("  r1=%08X r3=%08X r4=%08X r5=%08X r6=%08X r13=%08X", c.r1.u32, c.r3.u32, c.r4.u32, c.r5.u32, c.r6.u32, c.r13.u32);
            LOGE("  guest return addresses:%s", GuestBacktrace(c.r1.u32, 16).c_str());
        }
        LogFlush();
    }

#ifdef _WIN32
    static LONG WINAPI ExceptionFilter(EXCEPTION_POINTERS* ep)
    {
        auto* rec = ep->ExceptionRecord;
        if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || rec->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION ||
            rec->ExceptionCode == EXCEPTION_STACK_OVERFLOW || rec->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO)
        {
            uintptr_t fault = rec->NumberParameters >= 2 ? uintptr_t(rec->ExceptionInformation[1]) : 0;
            LOGE("Exception %08lX", rec->ExceptionCode);
            Report(uintptr_t(rec->ExceptionAddress), fault);
            MessageBoxA(nullptr, "projectwolf ist abgestuerzt. Details stehen in projectwolf.log.", "projectwolf", MB_OK | MB_ICONERROR);
            TerminateProcess(GetCurrentProcess(), 3);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void CrashHandlerInstall()
    {
        SetUnhandledExceptionFilter(ExceptionFilter);
    }
#else
    static void SignalHandler(int sig, siginfo_t* info, void* uctx)
    {
        auto* uc = static_cast<ucontext_t*>(uctx);
        uintptr_t pc = uintptr_t(uc->uc_mcontext.gregs[REG_RIP]);
        LOGE("Signal %d", sig);
        Report(pc, uintptr_t(info->si_addr));
        void* frames[48];
        int n = backtrace(frames, 48);
        for (int i = 0; i < n; i++)
        {
            uint32_t g = GuestFunctionForHostAddress(uintptr_t(frames[i]));
            if (g) LOGE("  #%d sub_%08X", i, g);
        }
        LogFlush();
        _exit(3);
    }

    void CrashHandlerInstall()
    {
        // alternate stack so stack overflows can be reported too
        static std::vector<uint8_t> altStack(256 * 1024);
        stack_t ss{};
        ss.ss_sp = altStack.data();
        ss.ss_size = altStack.size();
        sigaltstack(&ss, nullptr);
        struct sigaction sa{};
        sa.sa_sigaction = SignalHandler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGBUS, &sa, nullptr);
        sigaction(SIGILL, &sa, nullptr);
        sigaction(SIGFPE, &sa, nullptr);
    }
#endif
}

// ------------------------------------------------------------------ indirect calls

namespace wolf
{
    PPCFunc* HostExportForAddress(uint32_t target);   // kernel/exports.cpp
}

void WolfIndirectCall(uint32_t target, PPCContext& ctx, uint8_t* base)
{
    using namespace wolf;
    if (target >= PPC_CODE_BASE && target < PPC_CODE_BASE + PPC_CODE_SIZE) [[likely]]
    {
        PPCFunc* fn = PPC_LOOKUP_FUNC(base, target);
        if (fn) [[likely]]
        {
            fn(ctx, base);
            return;
        }
    }
    if (PPCFunc* host = HostExportForAddress(target))
    {
        host(ctx, base);
        return;
    }
    GuestThread* t = t_currentThread;
    LOGE("Indirect call to unknown address %08X from thread %u (%s): r3=%08X r4=%08X r5=%08X r1=%08X",
         target, t ? t->threadId : 0, t ? t->name.c_str() : "?", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r1.u32);
    LogFlush();
    // Treat it as a function returning 0 so execution can continue.
    ctx.r3.u64 = 0;
}
