// Handles, dispatcher objects and waiting.
#include "kernel.h"
#include "../core/platform.h"

#include <chrono>
#include <algorithm>
#include <thread>

namespace wolf
{
    std::mutex g_dispatcherLock;
    std::condition_variable g_dispatcherCv;

    static std::mutex s_handleLock;
    static std::unordered_map<uint32_t, KObject*> s_handles;
    static uint32_t s_nextHandle = 0x10000;

    static std::unordered_map<uint32_t, KObject*> s_guestObjects;   // guarded by g_dispatcherLock
    static std::unordered_map<std::string, KObject*> s_namedObjects; // guarded by s_handleLock

    uint32_t HandleCreate(KObject* obj)
    {
        std::lock_guard lock(s_handleLock);
        uint32_t h = s_nextHandle;
        s_nextHandle += 4;
        s_handles[h] = obj;
        obj->handleCount++;
        return h;
    }

    KObject* HandleLookup(uint32_t handle)
    {
        if (handle == 0xFFFFFFFE) // NtCurrentThread()
            return t_currentThread ? reinterpret_cast<KObject*>(t_currentThread->object) : nullptr;
        std::lock_guard lock(s_handleLock);
        auto it = s_handles.find(handle);
        return it == s_handles.end() ? nullptr : it->second;
    }

    bool HandleClose(uint32_t handle)
    {
        std::lock_guard lock(s_handleLock);
        auto it = s_handles.find(handle);
        if (it == s_handles.end()) return false;
        it->second->handleCount--;
        // Objects are kept alive: guest code may still reference their bodies.
        s_handles.erase(it);
        return true;
    }

    uint32_t HandleDuplicate(uint32_t handle)
    {
        KObject* o = HandleLookup(handle);
        return o ? HandleCreate(o) : 0;
    }

    KObject* NamedObjectFind(const std::string& name)
    {
        std::lock_guard lock(s_handleLock);
        auto it = s_namedObjects.find(name);
        return it == s_namedObjects.end() ? nullptr : it->second;
    }

    void NamedObjectRegister(const std::string& name, KObject* obj)
    {
        std::lock_guard lock(s_handleLock);
        obj->name = name;
        s_namedObjects[name] = obj;
    }

    // X_DISPATCHER_HEADER: u8 type; u8 absolute; u8 size; u8 inserted; be32 signal_state; list entry (8)
    static uint8_t GuestTypeOf(KObject* o)
    {
        switch (o->type)
        {
        case ObjectType::Event: return static_cast<KEvent*>(o)->manualReset ? 0 : 1;
        case ObjectType::Mutant: return 2;
        case ObjectType::Semaphore: return 5;
        case ObjectType::Thread: return 6;
        case ObjectType::Timer: return static_cast<KTimer*>(o)->manualReset ? 8 : 9;
        default: return 0xFF;
        }
    }

    static int32_t SignalStateOf(KObject* o)
    {
        switch (o->type)
        {
        case ObjectType::Event: return static_cast<KEvent*>(o)->signaled;
        case ObjectType::Semaphore: return static_cast<KSemaphore*>(o)->count;
        case ObjectType::Mutant: return static_cast<KMutant*>(o)->owner ? 0 : 1;
        case ObjectType::Timer: return static_cast<KTimer*>(o)->signaled;
        case ObjectType::Thread: { auto* t = static_cast<KThreadObject*>(o); return t->thread && t->thread->exited; }
        default: return 0;
        }
    }

    // Mirror the host state into the guest header so code that peeks at it sees the truth.
    static void SyncGuestHeader(KObject* o)
    {
        if (!o->guestBody) return;
        Store32(o->guestBody + 4, uint32_t(SignalStateOf(o)));
    }

    uint32_t ObjectEnsureGuestBody(KObject* obj)
    {
        std::lock_guard lock(g_dispatcherLock);
        if (!obj->guestBody)
        {
            obj->guestBody = KernelAlloc(0x20);
            Store8(obj->guestBody, GuestTypeOf(obj));
            Store8(obj->guestBody + 2, 0x20 / 4);
            uint32_t list = obj->guestBody + 8;
            Store32(list, list);
            Store32(list + 4, list);
            s_guestObjects[obj->guestBody] = obj;
        }
        SyncGuestHeader(obj);
        return obj->guestBody;
    }

    KObject* ObjectFromGuest(uint32_t g)
    {
        if (!g) return nullptr;
        std::lock_guard lock(g_dispatcherLock);
        uint8_t type = Load8(g);
        int32_t guestSignal = int32_t(Load32(g + 4));
        auto it = s_guestObjects.find(g);
        if (it != s_guestObjects.end())
        {
            KObject* o = it->second;
            if (GuestTypeOf(o) == type || o->type == ObjectType::Thread)
            {
                // Re-initialised by the title (e.g. KeInitializeEvent on reused memory)?
                if (guestSignal != SignalStateOf(o))
                {
                    if (o->type == ObjectType::Event) static_cast<KEvent*>(o)->signaled = guestSignal != 0;
                    else if (o->type == ObjectType::Semaphore) static_cast<KSemaphore*>(o)->count = guestSignal;
                    else if (o->type == ObjectType::Timer) static_cast<KTimer*>(o)->signaled = guestSignal != 0;
                }
                return o;
            }
            s_guestObjects.erase(it);
        }

        KObject* o = nullptr;
        switch (type)
        {
        case 0: case 1:
        {
            auto* e = new KEvent();
            e->manualReset = type == 0;
            e->signaled = guestSignal != 0;
            o = e;
            break;
        }
        case 2:
        {
            auto* m = new KMutant();
            o = m;
            break;
        }
        case 5:
        {
            auto* s = new KSemaphore();
            s->count = guestSignal;
            s->limit = int32_t(Load32(g + 0x10));
            o = s;
            break;
        }
        case 8: case 9:
        {
            auto* t = new KTimer();
            t->manualReset = type == 8;
            t->signaled = guestSignal != 0;
            o = t;
            break;
        }
        default:
            LOGW("ObjectFromGuest: unsupported dispatcher type %u at %08X", type, g);
            auto* e = new KEvent();
            e->manualReset = true;
            e->signaled = guestSignal != 0;
            o = e;
            break;
        }
        o->guestBody = g;
        s_guestObjects[g] = o;
        return o;
    }

    void RegisterGuestObject(uint32_t g, KObject* o)
    {
        std::lock_guard lock(g_dispatcherLock);
        o->guestBody = g;
        s_guestObjects[g] = o;
    }

    void SignalStateChanged()
    {
        g_dispatcherCv.notify_all();
    }

    int64_t TimeoutToRelativeTicks(uint32_t timeoutPtr)
    {
        if (!timeoutPtr) return -1;
        int64_t v = int64_t(Load64(timeoutPtr));
        if (v < 0) return -v;
        if (v == 0) return 0;
        int64_t rel = v - int64_t(PlatformSystemTimeFiletime());
        return rel < 0 ? 0 : rel;
    }

    static bool RunPendingApcs(std::unique_lock<std::mutex>& lock)
    {
        GuestThread* t = t_currentThread;
        if (!t || t->pendingApcs.empty()) return false;
        auto apcs = std::move(t->pendingApcs);
        t->pendingApcs.clear();
        lock.unlock();
        for (auto& [routine, args] : apcs)
        {
            uint64_t a0 = args.size() > 0 ? args[0] : 0, a1 = args.size() > 1 ? args[1] : 0, a2 = args.size() > 2 ? args[2] : 0;
            GuestInvoke(routine, { a0, a1, a2 });
        }
        lock.lock();
        return true;
    }

    uint32_t WaitMultiple(KObject** objects, uint32_t count, bool waitAll, uint32_t timeoutPtr, bool alertable)
    {
        int64_t rel = TimeoutToRelativeTicks(timeoutPtr);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(rel < 0 ? 0 : rel * 100);
        GuestThread* self = t_currentThread;

        std::unique_lock lock(g_dispatcherLock);
        for (;;)
        {
            if (waitAll)
            {
                bool all = true;
                for (uint32_t i = 0; i < count; i++)
                    if (!objects[i] || !objects[i]->IsSignaled(self)) { all = false; break; }
                if (all)
                {
                    for (uint32_t i = 0; i < count; i++) { objects[i]->OnAcquire(self); SyncGuestHeader(objects[i]); }
                    return STATUS_SUCCESS;
                }
            }
            else
            {
                for (uint32_t i = 0; i < count; i++)
                {
                    KObject* o = objects[i];
                    if (o && o->IsSignaled(self))
                    {
                        o->OnAcquire(self);
                        SyncGuestHeader(o);
                        if (o->type == ObjectType::Mutant && static_cast<KMutant*>(o)->abandoned)
                        {
                            static_cast<KMutant*>(o)->abandoned = false;
                            return STATUS_ABANDONED_WAIT_0 + i;
                        }
                        return STATUS_SUCCESS + i;
                    }
                }
            }

            if (alertable && RunPendingApcs(lock))
                return STATUS_USER_APC;

            if (g_exitRequested.load(std::memory_order_relaxed))
            {
                lock.unlock();
                ThreadExitCurrent(0);
            }

            if (rel == 0) return STATUS_TIMEOUT;
            if (rel < 0)
            {
                // wake up regularly so exit requests and APCs are noticed
                g_dispatcherCv.wait_for(lock, std::chrono::milliseconds(100));
            }
            else if (g_dispatcherCv.wait_until(lock, deadline) == std::cv_status::timeout)
            {
                // one final check happens at the top of the loop
                rel = 0;
            }
        }
    }

    uint32_t WaitSingle(KObject* object, uint32_t timeoutPtr, bool alertable)
    {
        return WaitMultiple(&object, 1, false, timeoutPtr, alertable);
    }

    // ---------------------------------------------------------------- timers

    static std::vector<KTimer*> s_timers;
    static void* s_timerThread = nullptr;
    static std::atomic<bool> s_timerRunning{ false };

    void TimerArm(KTimer* t)
    {
        // called with g_dispatcherLock held
        if (std::find(s_timers.begin(), s_timers.end(), t) == s_timers.end()) s_timers.push_back(t);
        if (!s_timerRunning.exchange(true))
        {
            s_timerThread = PlatformCreateThread([] {
                PlatformSetThreadName("wolf timers");
                while (!g_exitRequested)
                {
                    {
                        std::lock_guard lock(g_dispatcherLock);
                        uint64_t now = PlatformTicks100ns();
                        bool any = false;
                        for (KTimer* t : s_timers)
                        {
                            if (!t->dueTicks || now < t->dueTicks) continue;
                            t->signaled = true;
                            SyncGuestHeader(t);
                            any = true;
                            if (t->apcRoutine && t->apcThread)
                            {
                                uint64_t ft = PlatformSystemTimeFiletime();
                                t->apcThread->pendingApcs.push_back({ t->apcRoutine, { t->apcContext, uint32_t(ft), uint32_t(ft >> 32) } });
                            }
                            t->dueTicks = t->periodMs ? now + uint64_t(t->periodMs) * 10000 : 0;
                        }
                        if (any) SignalStateChanged();
                    }
                    PlatformSleepMs(1);
                }
            }, 256 * 1024);
        }
    }

    void SetEventByHandle(uint32_t handle)
    {
        if (!handle) return;
        auto* e = HandleLookupAs<KEvent>(handle, ObjectType::Event);
        if (!e) return;
        std::lock_guard lock(g_dispatcherLock);
        e->signaled = true;
        SyncGuestHeader(e);
        SignalStateChanged();
    }

    void SetEventByGuest(uint32_t guestEvent)
    {
        KObject* o = ObjectFromGuest(guestEvent);
        if (!o || o->type != ObjectType::Event) return;
        std::lock_guard lock(g_dispatcherLock);
        static_cast<KEvent*>(o)->signaled = true;
        SyncGuestHeader(o);
        SignalStateChanged();
    }

    void SyncGuestHeaderPublic(KObject* o) { SyncGuestHeader(o); }

    // XOVERLAPPED { be32 InternalLow; be32 InternalHigh; be32 InternalContext; be32 hEvent;
    //               be32 pCompletionRoutine; be32 dwCompletionContext; be32 dwExtendedError; }
    void CompleteOverlapped(uint32_t ov, uint32_t result, uint32_t extended, uint32_t length)
    {
        if (!ov) return;
        Store32(ov + 0, result);
        Store32(ov + 4, length);
        Store32(ov + 0x18, extended);
        uint32_t ev = Load32(ov + 0xC);
        if (ev) SetEventByHandle(ev);
        uint32_t routine = Load32(ov + 0x10);
        if (routine && t_currentThread)
        {
            std::lock_guard lock(g_dispatcherLock);
            t_currentThread->pendingApcs.push_back({ routine, { result, length, ov } });
        }
    }
}
