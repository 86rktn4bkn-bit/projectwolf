// xboxkrnl.exe: threads, synchronisation, memory, time, objects.
#include "kernel.h"
#include "../core/platform.h"

#include <thread>
#include <algorithm>

namespace wolf
{
    void TimerArm(KTimer* t);
    void SyncGuestHeaderPublic(KObject* o);
    void RegisterGuestObject(uint32_t g, KObject* o);

    static std::string ObjectName(uint32_t objAttr)
    {
        if (!objAttr) return {};
        uint32_t namePtr = Load32(objAttr + 4);
        return namePtr ? LoadAnsiString(namePtr) : std::string();
    }

    static uint32_t s_tlsBitmap[2] = {};
    static std::mutex s_tlsLock;
}

using namespace wolf;

// ------------------------------------------------------------------ threads

WOLF_IMPORT(ExCreateThread)
{
    // (handle_ptr, stack_size, thread_id_ptr, xapi_startup, start_address, start_context, creation_flags)
    GuestThread* t = ThreadCreate(ARG_U32(4), ARG_U32(7), ARG_U32(8), ARG_U32(6), ARG_U32(9), nullptr);
    uint32_t handle = HandleCreate(t->object);
    t->handle = handle;
    if (ARG_U32(3)) Store32(ARG_U32(3), handle);
    if (ARG_U32(5)) Store32(ARG_U32(5), t->threadId);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(ExTerminateThread)
{
    ThreadExitCurrent(ARG_U32(3));
}

WOLF_IMPORT(NtResumeThread)
{
    auto* o = HandleLookupAs<KThreadObject>(ARG_U32(3), ObjectType::Thread);
    if (!o) RET(STATUS_INVALID_HANDLE);
    uint32_t prev = uint32_t(o->thread->suspendCount);
    ThreadResume(o->thread);
    if (ARG_U32(4)) Store32(ARG_U32(4), prev);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(KeSetAffinityThread)
{
    if (ARG_U32(5)) Store32(ARG_U32(5), 0x3F);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(KeQueryBasePriorityThread) { RET(0); }
WOLF_IMPORT(KeSetBasePriorityThread) { RET(0); }

WOLF_IMPORT(KeSetCurrentStackPointers)
{
    // (stack_ptr, thread, stack_alloc_base, stack_base, stack_limit) - used by fibers
    GuestThread* t = t_currentThread;
    if (t)
    {
        Store32(t->pcr + 0x70, ARG_U32(6));
        Store32(t->pcr + 0x74, ARG_U32(7));
        Store32(t->kthread + 0x5C, ARG_U32(6));
        Store32(t->kthread + 0x60, ARG_U32(7));
    }
    LOGW("KeSetCurrentStackPointers(%08X) - fibers are not supported by the recompiled code", ARG_U32(3));
    RET(0);
}

namespace wolf { std::string GuestBacktrace(uint32_t r1, int maxFrames); }

WOLF_IMPORT(KeDelayExecutionThread)
{
    // (processor_mode, alertable, interval)
    if (g_logLevel <= LogLevel::Trace && t_currentThread)
    {
        static thread_local uint64_t lastLog = 0;
        uint64_t now = TimebaseNow();
        if (now - lastLog > 50000000ull)
        {
            lastLog = now;
            LOGT("Thread %u sleeps; guest stack:%s", t_currentThread->threadId, GuestBacktrace(ctx.r1.u32, 10).c_str());
        }
    }
    int64_t rel = TimeoutToRelativeTicks(ARG_U32(5));
    bool alertable = ARG_U32(4) != 0;
    if (alertable)
    {
        KEvent dummy;
        KObject* o = &dummy;
        uint32_t r = WaitMultiple(&o, 1, false, ARG_U32(5), true);
        RET(r == STATUS_USER_APC ? STATUS_USER_APC : STATUS_SUCCESS);
    }
    if (rel <= 0) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::nanoseconds(rel * 100));
    if (g_exitRequested) ThreadExitCurrent(0);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtYieldExecution)
{
    std::this_thread::yield();
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(KeTlsAlloc)
{
    std::lock_guard lock(s_tlsLock);
    for (uint32_t i = 0; i < 64; i++)
    {
        if (!(s_tlsBitmap[i / 32] & (1u << (i % 32))))
        {
            s_tlsBitmap[i / 32] |= 1u << (i % 32);
            RET(i);
        }
    }
    RET(0xFFFFFFFF);
}

WOLF_IMPORT(KeTlsFree)
{
    uint32_t i = ARG_U32(3);
    if (i >= 64) RET(0);
    std::lock_guard lock(s_tlsLock);
    s_tlsBitmap[i / 32] &= ~(1u << (i % 32));
    RET(1);
}

WOLF_IMPORT(KeTlsGetValue)
{
    uint32_t i = ARG_U32(3);
    RET((t_currentThread && i < 64) ? t_currentThread->tlsSlots[i] : 0);
}

WOLF_IMPORT(KeTlsSetValue)
{
    uint32_t i = ARG_U32(3);
    if (!t_currentThread || i >= 64) RET(0);
    t_currentThread->tlsSlots[i] = ARG_U32(4);
    RET(1);
}

WOLF_IMPORT(KeGetCurrentProcessType) { RET(1); }
WOLF_IMPORT(KeSetCurrentProcessType) { RET(0); }
WOLF_IMPORT(KeEnableFpuExceptions) { RET(0); }
WOLF_IMPORT(KeEnterCriticalRegion) { RET(0); }
WOLF_IMPORT(KeLeaveCriticalRegion) { RET(0); }
WOLF_IMPORT(KeLockL2) { RET(0); }
WOLF_IMPORT(KeUnlockL2) { RET(0); }
WOLF_IMPORT(KiApcNormalRoutineNop) { RET(0); }

// ------------------------------------------------------------------ spin locks

static void SpinAcquire(uint32_t lock)
{
    uint32_t self = t_currentThread ? ByteSwap(t_currentThread->kthread) : 1;
    auto* a = Atomic32(lock);
    uint32_t spins = 0;
    for (;;)
    {
        uint32_t expected = 0;
        if (a->compare_exchange_weak(expected, self, std::memory_order_acquire)) return;
        if (++spins > 64) std::this_thread::yield();
    }
}

WOLF_IMPORT(KfAcquireSpinLock) { SpinAcquire(ARG_U32(3)); RET(0); }
WOLF_IMPORT(KfReleaseSpinLock) { Atomic32(ARG_U32(3))->store(0, std::memory_order_release); RET(0); }
WOLF_IMPORT(KeAcquireSpinLockAtRaisedIrql) { SpinAcquire(ARG_U32(3)); RET(0); }
WOLF_IMPORT(KeReleaseSpinLockFromRaisedIrql) { Atomic32(ARG_U32(3))->store(0, std::memory_order_release); RET(0); }

// ------------------------------------------------------------------ DPCs

WOLF_IMPORT(KeInitializeDpc)
{
    // KDPC { be16 type; u8 selected_cpu; u8 desired_cpu; LIST_ENTRY; be32 routine; be32 context; be32 arg1; be32 arg2; }
    uint32_t dpc = ARG_U32(3);
    Store16(dpc, 19);
    Store32(dpc + 0x0C, ARG_U32(4));
    Store32(dpc + 0x10, ARG_U32(5));
    RET(0);
}

WOLF_IMPORT(KeInsertQueueDpc)
{
    uint32_t dpc = ARG_U32(3);
    uint32_t routine = Load32(dpc + 0x0C), context = Load32(dpc + 0x10);
    // Run immediately on the calling thread (DPCs are queued from interrupt callbacks).
    if (routine) GuestInvoke(routine, { dpc, context, ARG_U32(4), ARG_U32(5) });
    RET(1);
}

// ------------------------------------------------------------------ events & co (guest objects)

WOLF_IMPORT(KeSetEvent)
{
    KObject* o = ObjectFromGuest(ARG_U32(3));
    if (!o) RET(0);
    std::lock_guard lock(g_dispatcherLock);
    uint32_t prev = 0;
    if (o->type == ObjectType::Event)
    {
        prev = static_cast<KEvent*>(o)->signaled;
        static_cast<KEvent*>(o)->signaled = true;
    }
    SyncGuestHeaderPublic(o);
    SignalStateChanged();
    RET(prev);
}

WOLF_IMPORT(KeResetEvent)
{
    KObject* o = ObjectFromGuest(ARG_U32(3));
    if (!o) RET(0);
    std::lock_guard lock(g_dispatcherLock);
    uint32_t prev = 0;
    if (o->type == ObjectType::Event)
    {
        prev = static_cast<KEvent*>(o)->signaled;
        static_cast<KEvent*>(o)->signaled = false;
    }
    SyncGuestHeaderPublic(o);
    RET(prev);
}

WOLF_IMPORT(KeWaitForSingleObject)
{
    // (object, reason, processor_mode, alertable, timeout)
    KObject* o = ObjectFromGuest(ARG_U32(3));
    if (!o) RET(STATUS_INVALID_HANDLE);
    RET(WaitSingle(o, ARG_U32(7), ARG_U32(6) != 0));
}

WOLF_IMPORT(KeWaitForMultipleObjects)
{
    // (count, objects, wait_type, reason, processor_mode, alertable, timeout, wait_blocks)
    uint32_t count = ARG_U32(3);
    std::vector<KObject*> objs;
    for (uint32_t i = 0; i < count; i++) objs.push_back(ObjectFromGuest(Load32(ARG_U32(4) + i * 4)));
    RET(WaitMultiple(objs.data(), count, ARG_U32(5) == 0, ARG_U32(9), ARG_U32(8) != 0));
}

WOLF_IMPORT(NtWaitForSingleObjectEx)
{
    // (handle, wait_mode, alertable, timeout)
    KObject* o = HandleLookup(ARG_U32(3));
    if (!o) RET(STATUS_INVALID_HANDLE);
    if (!o->IsWaitable())
    {
        // files and other non dispatcher objects are always signalled
        RET(STATUS_SUCCESS);
    }
    RET(WaitSingle(o, ARG_U32(6), ARG_U32(5) != 0));
}

// ------------------------------------------------------------------ Nt sync objects

static uint32_t CreateNamed(uint32_t handleOut, uint32_t objAttr, const std::function<KObject*()>& make, ObjectType type)
{
    std::string name = ObjectName(objAttr);
    if (!name.empty())
    {
        if (KObject* existing = NamedObjectFind(name))
        {
            if (existing->type != type) return STATUS_OBJECT_TYPE_MISMATCH;
            Store32(handleOut, HandleCreate(existing));
            return 0x40000000; // STATUS_OBJECT_NAME_EXISTS
        }
    }
    KObject* o = make();
    if (!name.empty()) NamedObjectRegister(name, o);
    Store32(handleOut, HandleCreate(o));
    return STATUS_SUCCESS;
}

WOLF_IMPORT(NtCreateEvent)
{
    // (handle_out, object_attributes, event_type, initial_state)
    uint32_t type = ARG_U32(5), initial = ARG_U32(6);
    RET(CreateNamed(ARG_U32(3), ARG_U32(4), [&] {
        auto* e = new KEvent();
        e->manualReset = type == 0;
        e->signaled = initial != 0;
        return static_cast<KObject*>(e);
    }, ObjectType::Event));
}

WOLF_IMPORT(NtSetEvent)
{
    auto* e = HandleLookupAs<KEvent>(ARG_U32(3), ObjectType::Event);
    if (!e) RET(STATUS_INVALID_HANDLE);
    std::lock_guard lock(g_dispatcherLock);
    if (ARG_U32(4)) Store32(ARG_U32(4), e->signaled);
    e->signaled = true;
    SyncGuestHeaderPublic(e);
    SignalStateChanged();
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtClearEvent)
{
    auto* e = HandleLookupAs<KEvent>(ARG_U32(3), ObjectType::Event);
    if (!e) RET(STATUS_INVALID_HANDLE);
    std::lock_guard lock(g_dispatcherLock);
    e->signaled = false;
    SyncGuestHeaderPublic(e);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtCreateSemaphore)
{
    // (handle_out, object_attributes, initial_count, maximum_count)
    int32_t initial = ARG_S32(5), limit = ARG_S32(6);
    RET(CreateNamed(ARG_U32(3), ARG_U32(4), [&] {
        auto* s = new KSemaphore();
        s->count = initial;
        s->limit = limit;
        return static_cast<KObject*>(s);
    }, ObjectType::Semaphore));
}

WOLF_IMPORT(NtReleaseSemaphore)
{
    // (handle, release_count, previous_count_ptr)
    auto* s = HandleLookupAs<KSemaphore>(ARG_U32(3), ObjectType::Semaphore);
    if (!s) RET(STATUS_INVALID_HANDLE);
    std::lock_guard lock(g_dispatcherLock);
    if (ARG_U32(5)) Store32(ARG_U32(5), uint32_t(s->count));
    if (s->count + ARG_S32(4) > s->limit) RET(STATUS_SEMAPHORE_LIMIT_EXCEEDED);
    s->count += ARG_S32(4);
    SyncGuestHeaderPublic(s);
    SignalStateChanged();
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtCreateMutant)
{
    // (handle_out, object_attributes, initial_owner)
    bool own = ARG_U32(5) != 0;
    RET(CreateNamed(ARG_U32(3), ARG_U32(4), [&] {
        auto* m = new KMutant();
        if (own) { m->owner = t_currentThread; m->recursion = 1; }
        return static_cast<KObject*>(m);
    }, ObjectType::Mutant));
}

WOLF_IMPORT(NtReleaseMutant)
{
    auto* m = HandleLookupAs<KMutant>(ARG_U32(3), ObjectType::Mutant);
    if (!m) RET(STATUS_INVALID_HANDLE);
    std::lock_guard lock(g_dispatcherLock);
    if (m->owner != t_currentThread) RET(STATUS_MUTANT_NOT_OWNED);
    if (ARG_U32(4)) Store32(ARG_U32(4), uint32_t(m->recursion));
    if (--m->recursion <= 0) { m->recursion = 0; m->owner = nullptr; }
    SyncGuestHeaderPublic(m);
    SignalStateChanged();
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtCreateTimer)
{
    // (handle_out, object_attributes, timer_type)
    uint32_t type = ARG_U32(5);
    RET(CreateNamed(ARG_U32(3), ARG_U32(4), [&] {
        auto* t = new KTimer();
        t->manualReset = type == 0;
        return static_cast<KObject*>(t);
    }, ObjectType::Timer));
}

WOLF_IMPORT(NtSetTimerEx)
{
    // (handle, due_time_ptr, apc_routine, apc_mode, apc_context, resume, period_ms, previous_state_ptr)
    auto* t = HandleLookupAs<KTimer>(ARG_U32(3), ObjectType::Timer);
    if (!t) RET(STATUS_INVALID_HANDLE);
    int64_t rel = TimeoutToRelativeTicks(ARG_U32(4));
    std::lock_guard lock(g_dispatcherLock);
    if (ARG_U32(10)) Store32(ARG_U32(10), t->signaled);
    t->signaled = false;
    t->dueTicks = PlatformTicks100ns() + uint64_t(rel < 0 ? 0 : rel);
    if (t->dueTicks == 0) t->dueTicks = 1;
    t->periodMs = ARG_U32(9);
    t->apcRoutine = ARG_U32(5);
    t->apcContext = ARG_U32(7);
    t->apcThread = t_currentThread;
    TimerArm(t);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtCancelTimer)
{
    auto* t = HandleLookupAs<KTimer>(ARG_U32(3), ObjectType::Timer);
    if (!t) RET(STATUS_INVALID_HANDLE);
    std::lock_guard lock(g_dispatcherLock);
    if (ARG_U32(4)) Store32(ARG_U32(4), t->signaled);
    t->dueTicks = 0;
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtClose)
{
    RET(HandleClose(ARG_U32(3)) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE);
}

WOLF_IMPORT(NtDuplicateObject)
{
    // (handle, new_handle_ptr, options)
    uint32_t h = ARG_U32(3);
    if (h == 0xFFFFFFFE && t_currentThread) h = t_currentThread->handle ? t_currentThread->handle : HandleCreate(t_currentThread->object);
    uint32_t dup = HandleDuplicate(h);
    if (!dup) RET(STATUS_INVALID_HANDLE);
    if (ARG_U32(4)) Store32(ARG_U32(4), dup);
    if (ARG_U32(5) & 1) HandleClose(h); // DUPLICATE_CLOSE_SOURCE
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(ObReferenceObjectByHandle)
{
    // (handle, object_type, out_object)
    KObject* o = HandleLookup(ARG_U32(3));
    if (!o) RET(STATUS_INVALID_HANDLE);
    uint32_t body = o->type == ObjectType::Thread ? static_cast<KThreadObject*>(o)->thread->kthread : ObjectEnsureGuestBody(o);
    if (ARG_U32(5)) Store32(ARG_U32(5), body);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(ObReferenceObject) { RET(0); }
WOLF_IMPORT(ObDereferenceObject) { RET(0); }
WOLF_IMPORT(ObIsTitleObject) { RET(1); }

// ------------------------------------------------------------------ memory

WOLF_IMPORT(NtAllocateVirtualMemory)
{
    // (base_address_ptr, region_size_ptr, allocation_type, protect, unknown)
    uint32_t basePtr = ARG_U32(3), sizePtr = ARG_U32(4), type = ARG_U32(5);
    uint32_t requested = Load32(basePtr), size = Load32(sizePtr);
    if (!size) RET(STATUS_INVALID_PARAMETER);
    uint32_t pageSize = (type & 0x20000000) ? 0x10000 : 0x1000; // MEM_LARGE_PAGES
    size = (size + pageSize - 1) & ~(pageSize - 1);

    uint32_t result = 0;
    if (requested)
    {
        uint32_t allocBase, allocSize;
        if (g_virtualHeap.Find(requested, allocBase, allocSize))
            result = requested & ~0xFFFu;     // commit inside an existing reservation
        else
            result = g_virtualHeap.AllocAt(requested, size);
    }
    else
        result = g_virtualHeap.Alloc(size, pageSize);

    if (!result)
    {
        LOGE("NtAllocateVirtualMemory failed (base %08X size %X type %X)", requested, size, type);
        RET(STATUS_NO_MEMORY);
    }
    Store32(basePtr, result);
    Store32(sizePtr, size);
    LOGT("NtAllocateVirtualMemory -> %08X size %X type %X", result, size, type);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtFreeVirtualMemory)
{
    // (base_address_ptr, region_size_ptr, free_type, unknown)
    uint32_t region = Load32(ARG_U32(3));
    uint32_t type = ARG_U32(5);
    if (type & 0x8000) // MEM_RELEASE
        g_virtualHeap.Free(region);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtQueryVirtualMemory)
{
    // (base_address, MEMORY_BASIC_INFORMATION*)
    uint32_t addr = ARG_U32(3), out = ARG_U32(4);
    uint32_t allocBase = 0, allocSize = 0;
    bool found = g_virtualHeap.Find(addr, allocBase, allocSize) || g_physicalHeap.Find(addr, allocBase, allocSize);
    memset(Host(out), 0, 0x1C);
    Store32(out + 0x00, addr & ~0xFFFu);
    Store32(out + 0x04, found ? allocBase : 0);
    Store32(out + 0x08, found ? 4 : 1);
    Store32(out + 0x0C, found ? allocBase + allocSize - (addr & ~0xFFFu) : 0x1000);
    Store32(out + 0x10, found ? 0x1000 : 0x10000);  // MEM_COMMIT / MEM_FREE
    Store32(out + 0x14, found ? 4 : 1);
    Store32(out + 0x18, found ? 0x20000 : 0);
    RET(found ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER);
}

WOLF_IMPORT(MmAllocatePhysicalMemoryEx)
{
    // (flags, size, protect, min_address, max_address, alignment)
    uint32_t size = ARG_U32(4), protect = ARG_U32(5), alignment = ARG_U32(8);
    uint32_t pageSize = (protect & 0x80000000) ? 0x1000000 : (protect & 0x20000000) ? 0x10000 : 0x1000;
    if (pageSize == 0x1000000) pageSize = 0x10000; // keep the physical heap compact
    uint32_t a = g_physicalHeap.Alloc((size + pageSize - 1) & ~(pageSize - 1), std::max(alignment, pageSize));
    LOGT("MmAllocatePhysicalMemoryEx size %X protect %X align %X -> %08X", size, protect, alignment, a);
    RET(a);
}

WOLF_IMPORT(MmFreePhysicalMemory)
{
    // (type, address)
    g_physicalHeap.Free(ARG_U32(4));
    RET(0);
}

WOLF_IMPORT(MmGetPhysicalAddress)
{
    uint32_t a = ARG_U32(3);
    RET(a >= kPhysicalHeapBase ? a - kPhysicalHeapBase : a & 0x1FFFFFFF);
}

WOLF_IMPORT(MmMapIoSpace)
{
    RET(ARG_U32(3) | kPhysicalHeapBase);
}

WOLF_IMPORT(MmQueryAddressProtect) { RET(4); /* PAGE_READWRITE */ }
WOLF_IMPORT(MmSetAddressProtect) { RET(0); }

WOLF_IMPORT(MmQueryAllocationSize)
{
    uint32_t allocBase, size;
    if (g_virtualHeap.Find(ARG_U32(3), allocBase, size) || g_physicalHeap.Find(ARG_U32(3), allocBase, size)) RET(size);
    RET(0);
}

WOLF_IMPORT(MmQueryStatistics)
{
    uint32_t out = ARG_U32(3);
    uint32_t len = Load32(out);
    if (len < 0x68) RET(STATUS_BUFFER_TOO_SMALL);
    memset(Host(out + 4), 0, 0x64);
    uint32_t total = 0x20000;  // 512 MB in 4 KB pages
    uint32_t used = uint32_t((g_virtualHeap.UsedBytes() + g_physicalHeap.UsedBytes()) / 0x1000);
    Store32(out + 0x04, total);
    Store32(out + 0x08, 0x1000);                    // kernel pages
    Store32(out + 0x0C, total > used ? total - used : 0); // title available pages
    Store32(out + 0x10, 0x20000000);                // title total virtual bytes
    Store32(out + 0x14, uint32_t(g_virtualHeap.UsedBytes()));
    Store32(out + 0x18, used);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(MmCreateKernelStack)
{
    uint32_t size = (ARG_U32(3) + 0xFFF) & ~0xFFFu;
    uint32_t stack = g_virtualHeap.Alloc(size, 0x10000);
    RET(stack + size);
}

WOLF_IMPORT(MmDeleteKernelStack)
{
    // (stack_base (top), stack_limit (bottom))
    g_virtualHeap.Free(ARG_U32(4));
    RET(0);
}

WOLF_IMPORT(ExAllocatePool) { RET(g_virtualHeap.Alloc(ARG_U32(3), 0x1000)); }
WOLF_IMPORT(ExAllocatePoolTypeWithTag) { RET(g_virtualHeap.Alloc(ARG_U32(3), 0x1000)); }
WOLF_IMPORT(ExFreePool) { g_virtualHeap.Free(ARG_U32(3)); RET(0); }

// ------------------------------------------------------------------ time

WOLF_IMPORT(KeQueryPerformanceFrequency) { RET(50000000); }

WOLF_IMPORT(KeQuerySystemTime)
{
    if (ARG_U32(3)) Store64(ARG_U32(3), PlatformSystemTimeFiletime());
    RET(0);
}

// TIME_FIELDS { be16 Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday; }
WOLF_IMPORT(RtlTimeToTimeFields)
{
    uint64_t ft = Load64(ARG_U32(3));
    uint64_t ms = ft / 10000;
    uint64_t days = ms / 86400000ull;
    uint64_t rem = ms % 86400000ull;
    // days since 1601-01-01 -> civil date
    int64_t z = int64_t(days) - 134774 + 719468; // shift to 1970 epoch then to 0000-03-01
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = uint64_t(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = int64_t(yoe) + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t d = doy - (153 * mp + 2) / 5 + 1;
    uint64_t m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    uint32_t out = ARG_U32(4);
    Store16(out + 0, uint16_t(y));
    Store16(out + 2, uint16_t(m));
    Store16(out + 4, uint16_t(d));
    Store16(out + 6, uint16_t(rem / 3600000));
    Store16(out + 8, uint16_t((rem / 60000) % 60));
    Store16(out + 10, uint16_t((rem / 1000) % 60));
    Store16(out + 12, uint16_t(rem % 1000));
    Store16(out + 14, uint16_t((days + 1) % 7)); // 1601-01-01 was a Monday
    RET(0);
}

WOLF_IMPORT(RtlTimeFieldsToTime)
{
    uint32_t in = ARG_U32(3);
    int64_t y = int16_t(Load16(in)), m = Load16(in + 2), d = Load16(in + 4);
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    uint64_t yoe = uint64_t(y - era * 400);
    uint64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    uint64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t daysSince1970 = era * 146097 + int64_t(doe) - 719468;
    int64_t days = daysSince1970 + 134774;
    uint64_t ms = uint64_t(days) * 86400000ull + Load16(in + 6) * 3600000ull + Load16(in + 8) * 60000ull +
                  Load16(in + 10) * 1000ull + Load16(in + 12);
    Store64(ARG_U32(4), ms * 10000);
    RET(1);
}

// ------------------------------------------------------------------ critical sections

// RTL_CRITICAL_SECTION { DISPATCHER_HEADER (0x10); be32 lock_count; be32 recursion; be32 owning_thread; }
static void CsInit(uint32_t cs, uint32_t spin)
{
    Store8(cs, 1);
    Store8(cs + 1, uint8_t(spin / 256));
    Store32(cs + 4, 0);
    Store32(cs + 0x10, 0xFFFFFFFF);
    Store32(cs + 0x14, 0);
    Store32(cs + 0x18, 0);
}

WOLF_IMPORT(RtlInitializeCriticalSection) { CsInit(ARG_U32(3), 0); RET(0); }
WOLF_IMPORT(RtlInitializeCriticalSectionAndSpinCount) { CsInit(ARG_U32(3), ARG_U32(4)); RET(STATUS_SUCCESS); }

static bool CsTryEnter(uint32_t cs, uint32_t self)
{
    auto* lockCount = Atomic32(cs + 0x10);
    uint32_t owner = Load32(cs + 0x18);
    if (owner == self)
    {
        Store32(cs + 0x10, Load32(cs + 0x10) + 1);
        Store32(cs + 0x14, Load32(cs + 0x14) + 1);
        return true;
    }
    uint32_t expected = 0xFFFFFFFF; // -1 (byte order irrelevant)
    if (lockCount->compare_exchange_strong(expected, 0, std::memory_order_acquire))
    {
        Store32(cs + 0x18, self);
        Store32(cs + 0x14, 1);
        return true;
    }
    return false;
}

WOLF_IMPORT(RtlEnterCriticalSection)
{
    uint32_t cs = ARG_U32(3);
    uint32_t self = t_currentThread ? t_currentThread->kthread : 1;
    uint32_t spins = 0;
    auto waitStart = std::chrono::steady_clock::now();
    bool reported = false;
    while (!CsTryEnter(cs, self))
    {
        if (++spins < 256) continue;
        if (spins < 4096) std::this_thread::yield();
        else
        {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            if (g_exitRequested) ThreadExitCurrent(0);
            if (!reported && std::chrono::steady_clock::now() - waitStart > std::chrono::seconds(3))
            {
                reported = true;
                uint32_t owner = Load32(cs + 0x18);
                LOGW("Thread %u waits >3s for critical section %08X (lock %d, recursion %u, owner KTHREAD %08X = thread %u)",
                     t_currentThread ? t_currentThread->threadId : 0, cs, int32_t(Load32(cs + 0x10)), Load32(cs + 0x14), owner,
                     owner ? Load32(owner + 0x14C) : 0);
            }
        }
    }
    RET(0);
}

WOLF_IMPORT(RtlTryEnterCriticalSection)
{
    uint32_t self = t_currentThread ? t_currentThread->kthread : 1;
    RET(CsTryEnter(ARG_U32(3), self) ? 1 : 0);
}

WOLF_IMPORT(RtlLeaveCriticalSection)
{
    uint32_t cs = ARG_U32(3);
    uint32_t rec = Load32(cs + 0x14);
    if (rec > 1)
    {
        Store32(cs + 0x14, rec - 1);
        Store32(cs + 0x10, Load32(cs + 0x10) - 1);
        RET(0);
    }
    Store32(cs + 0x14, 0);
    Store32(cs + 0x18, 0);
    Atomic32(cs + 0x10)->store(0xFFFFFFFF, std::memory_order_release);
    RET(0);
}
