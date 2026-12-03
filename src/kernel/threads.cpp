// Guest threads: every guest thread runs on its own host thread with its own PPCContext.
#include "kernel.h"
#include "../core/platform.h"

#include <algorithm>
#include <thread>

namespace wolf
{
    thread_local GuestThread* t_currentThread = nullptr;
    std::atomic<bool> g_exitRequested{ false };
    static std::atomic<uint32_t> s_exitCode{ 0 };

    static std::mutex s_threadListLock;
    static std::vector<GuestThread*> s_threads;
    static std::atomic<uint32_t> s_nextThreadId{ 1 };
    static GuestThread* s_mainThread = nullptr;

    void RegisterGuestObject(uint32_t g, KObject* o);

    struct ThreadExitException { uint32_t code; };

    // Host stack for recompiled code: functions keep all guest registers as locals.
    static constexpr size_t kHostStackSize = 64ull * 1024 * 1024;

    static void SetupGuestState(GuestThread* t, uint32_t stackSize)
    {
        stackSize = std::max<uint32_t>((stackSize + 0xFFF) & ~0xFFFu, 0x10000);
        t->stackSize = stackSize;
        t->stackBase = g_virtualHeap.Alloc(stackSize, 0x10000);

        t->pcr = KernelAlloc(kPcrSize);
        t->kthread = KernelAlloc(kKThreadSize);

        // static TLS (__declspec(thread) data), accessed by the title through 0(r13)
        uint32_t tlsSize = std::max<uint32_t>((g_module.tlsDataSize + 15) & ~15u, 16);
        t->tlsStatic = KernelAlloc(tlsSize + 0x100);
        if (g_module.tlsRawAddress && g_module.tlsRawSize)
            memcpy(Host(t->tlsStatic), Host(g_module.tlsRawAddress), g_module.tlsRawSize);

        uint32_t stackTop = t->stackBase + stackSize;

        // X_KPCR
        Store32(t->pcr + 0x00, t->tlsStatic);
        Store32(t->pcr + 0x30, t->pcr);
        Store32(t->pcr + 0x70, stackTop);
        Store32(t->pcr + 0x74, t->stackBase);
        Store32(t->pcr + 0x100, t->kthread);
        Store8(t->pcr + 0x10C, uint8_t(t->threadId % 6));

        // X_KTHREAD
        Store8(t->kthread + 0x00, 6);           // ThreadObject
        Store8(t->kthread + 0x02, kKThreadSize / 4);
        Store32(t->kthread + 0x08, t->kthread + 0x08);
        Store32(t->kthread + 0x0C, t->kthread + 0x08);
        Store32(t->kthread + 0x5C, stackTop);
        Store32(t->kthread + 0x60, t->stackBase);
        Store32(t->kthread + 0x64, stackTop);
        Store32(t->kthread + 0x68, t->tlsStatic);
        Store32(t->kthread + 0x14C, t->threadId);

        t->ctx = new PPCContext{};
        t->ctx->fpscr.csr = t->ctx->fpscr.getcsr();
        t->ctx->r1.u64 = stackTop - 0x200;
        Store32(uint32_t(t->ctx->r1.u64), 0);   // back chain
        t->ctx->r13.u64 = t->pcr;
    }

    static GuestThread* AllocateThread(const char* name)
    {
        auto* t = new GuestThread();
        t->threadId = s_nextThreadId++;
        t->name = name ? name : "";
        t->object = new KThreadObject();
        t->object->thread = t;
        {
            std::lock_guard lock(s_threadListLock);
            s_threads.push_back(t);
        }
        return t;
    }

    static void MarkExited(GuestThread* t, uint32_t code)
    {
        std::lock_guard lock(g_dispatcherLock);
        t->exited = true;
        t->exitCode = code;
        if (t->kthread) Store32(t->kthread + 4, 1);
        SignalStateChanged();
    }

    static void ThreadMain(GuestThread* t)
    {
        t_currentThread = t;
        PlatformSetThreadName(t->name.empty() ? "guest thread" : t->name.c_str());
        uint32_t code = 0;
        try
        {
            PPCContext& ctx = *t->ctx;
            ctx.fpscr.setcsr(ctx.fpscr.csr);
            if (t->xapiStartup)
            {
                ctx.r3.u64 = t->startAddress;
                ctx.r4.u64 = t->startContext;
                GuestCall(t->xapiStartup, ctx);
            }
            else
            {
                ctx.r3.u64 = t->startContext;
                GuestCall(t->startAddress, ctx);
            }
            code = ctx.r3.u32;
        }
        catch (const ThreadExitException& e)
        {
            code = e.code;
        }
        LOGI("Thread %u (%s) exited with code %08X", t->threadId, t->name.c_str(), code);
        MarkExited(t, code);
        if (t == s_mainThread) ThreadsRequestExit(code);
    }

    GuestThread* ThreadCreate(uint32_t stackSize, uint32_t startAddress, uint32_t startContext,
                              uint32_t xapiStartup, uint32_t creationFlags, const char* name)
    {
        GuestThread* t = AllocateThread(name);
        t->startAddress = startAddress;
        t->startContext = startContext;
        t->xapiStartup = xapiStartup;
        t->creationFlags = creationFlags;
        SetupGuestState(t, stackSize ? stackSize : g_module.defaultStackSize);
        RegisterGuestObject(t->kthread, t->object);
        t->suspendCount = (creationFlags & 1) ? 1 : 0;
        LOGI("Thread %u created: start %08X ctx %08X xapi %08X stack %X%s", t->threadId, startAddress, startContext,
             xapiStartup, t->stackSize, t->suspendCount ? " (suspended)" : "");
        if (!t->suspendCount) ThreadResume(t);
        return t;
    }

    void ThreadResume(GuestThread* t)
    {
        std::lock_guard lock(s_threadListLock);
        if (t->suspendCount > 0) t->suspendCount--;
        if (t->suspendCount == 0 && !t->started)
        {
            t->started = true;
            t->hostThread = PlatformCreateThread([t] { ThreadMain(t); }, kHostStackSize);
        }
    }

    void ThreadExitCurrent(uint32_t exitCode)
    {
        throw ThreadExitException{ exitCode };
    }

    GuestThread* ThreadCreateHelper(const char* name)
    {
        GuestThread* t = AllocateThread(name);
        t->isHostHelper = true;
        SetupGuestState(t, 0x40000);
        RegisterGuestObject(t->kthread, t->object);
        t->started = true;
        t_currentThread = t;
        PlatformSetThreadName(name);
        return t;
    }

    GuestThread* ThreadFromId(uint32_t id)
    {
        std::lock_guard lock(s_threadListLock);
        for (auto* t : s_threads) if (t->threadId == id) return t;
        return nullptr;
    }

    void ThreadsSetMainEntry(uint32_t entry, uint32_t stackSize)
    {
        GuestThread* t = AllocateThread("main");
        t->startAddress = entry;
        SetupGuestState(t, stackSize);
        RegisterGuestObject(t->kthread, t->object);
        t->handle = HandleCreate(t->object);
        s_mainThread = t;
        ThreadResume(t);
    }

    void ThreadsRequestExit(uint32_t code)
    {
        s_exitCode = code;
        g_exitRequested = true;
        SignalStateChanged();
    }

    void ThreadsWaitForExit()
    {
        std::unique_lock lock(g_dispatcherLock);
        while (!g_exitRequested)
            g_dispatcherCv.wait_for(lock, std::chrono::milliseconds(200));
    }

    uint64_t GuestInvoke(uint32_t address, std::initializer_list<uint64_t> args)
    {
        GuestThread* t = t_currentThread;
        if (!t || !t->ctx)
        {
            LOGE("GuestInvoke(%08X) from a host thread without guest state", address);
            return 0;
        }
        PPCContext& ctx = *t->ctx;
        // Preserve the caller's volatile state: we may be called in the middle of an import.
        PPCContext saved = ctx;
        int i = 0;
        for (uint64_t a : args)
        {
            switch (i++)
            {
            case 0: ctx.r3.u64 = a; break;
            case 1: ctx.r4.u64 = a; break;
            case 2: ctx.r5.u64 = a; break;
            case 3: ctx.r6.u64 = a; break;
            case 4: ctx.r7.u64 = a; break;
            case 5: ctx.r8.u64 = a; break;
            case 6: ctx.r9.u64 = a; break;
            case 7: ctx.r10.u64 = a; break;
            }
        }
        // leave room below the current frame
        ctx.r1.u64 = (ctx.r1.u64 - 0x100) & ~uint64_t(0xF);
        GuestCall(address, ctx);
        uint64_t result = ctx.r3.u64;
        ctx = saved;
        return result;
    }
}
