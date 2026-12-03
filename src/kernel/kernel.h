// High level emulation of the Xbox 360 kernel (xboxkrnl.exe) and system libraries (xam.xex).
#pragma once

#include "../core/guest.h"
#include "../core/memory.h"
#include "../core/log.h"

#include <cstdint>
#include <string>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <memory>
#include <atomic>

namespace wolf
{
    // NTSTATUS / Win32 codes used by the title
    constexpr uint32_t STATUS_SUCCESS                = 0x00000000;
    constexpr uint32_t STATUS_ABANDONED_WAIT_0       = 0x00000080;
    constexpr uint32_t STATUS_USER_APC               = 0x000000C0;
    constexpr uint32_t STATUS_ALERTED                = 0x00000101;
    constexpr uint32_t STATUS_TIMEOUT                = 0x00000102;
    constexpr uint32_t STATUS_PENDING                = 0x00000103;
    constexpr uint32_t STATUS_NO_MORE_FILES          = 0x80000006;
    constexpr uint32_t STATUS_UNSUCCESSFUL           = 0xC0000001;
    constexpr uint32_t STATUS_NOT_IMPLEMENTED        = 0xC0000002;
    constexpr uint32_t STATUS_INVALID_HANDLE         = 0xC0000008;
    constexpr uint32_t STATUS_INVALID_PARAMETER      = 0xC000000D;
    constexpr uint32_t STATUS_NO_SUCH_FILE           = 0xC000000F;
    constexpr uint32_t STATUS_END_OF_FILE            = 0xC0000011;
    constexpr uint32_t STATUS_NO_MEMORY              = 0xC0000017;
    constexpr uint32_t STATUS_ACCESS_DENIED          = 0xC0000022;
    constexpr uint32_t STATUS_BUFFER_TOO_SMALL       = 0xC0000023;
    constexpr uint32_t STATUS_OBJECT_TYPE_MISMATCH   = 0xC0000024;
    constexpr uint32_t STATUS_OBJECT_NAME_INVALID    = 0xC0000033;
    constexpr uint32_t STATUS_OBJECT_NAME_NOT_FOUND  = 0xC0000034;
    constexpr uint32_t STATUS_OBJECT_NAME_COLLISION  = 0xC0000035;
    constexpr uint32_t STATUS_OBJECT_PATH_NOT_FOUND  = 0xC000003A;
    constexpr uint32_t STATUS_MUTANT_NOT_OWNED       = 0xC0000046;
    constexpr uint32_t STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047;
    constexpr uint32_t STATUS_PROCEDURE_NOT_FOUND    = 0xC000007A;
    constexpr uint32_t STATUS_NOT_A_DIRECTORY        = 0xC0000103;
    constexpr uint32_t STATUS_FILE_IS_A_DIRECTORY    = 0xC00000BA;
    constexpr uint32_t STATUS_NOT_SUPPORTED          = 0xC00000BB;
    constexpr uint32_t STATUS_INFO_LENGTH_MISMATCH   = 0xC0000004;

    constexpr uint32_t ERROR_SUCCESS = 0;
    constexpr uint32_t ERROR_FILE_NOT_FOUND = 2;
    constexpr uint32_t ERROR_PATH_NOT_FOUND = 3;
    constexpr uint32_t ERROR_ACCESS_DENIED = 5;
    constexpr uint32_t ERROR_INVALID_HANDLE = 6;
    constexpr uint32_t ERROR_NO_MORE_FILES = 18;
    constexpr uint32_t ERROR_INVALID_PARAMETER = 87;
    constexpr uint32_t ERROR_INSUFFICIENT_BUFFER = 122;
    constexpr uint32_t ERROR_ALREADY_EXISTS = 183;
    constexpr uint32_t ERROR_IO_PENDING = 997;
    constexpr uint32_t ERROR_DEVICE_NOT_CONNECTED = 1167;
    constexpr uint32_t ERROR_NOT_FOUND = 1168;
    constexpr uint32_t ERROR_CANCELLED = 1223;
    constexpr uint32_t ERROR_NO_SUCH_USER = 1317;
    constexpr uint32_t ERROR_FUNCTION_FAILED = 1627;
    constexpr uint32_t ERROR_EMPTY = 4306;
    constexpr uint32_t ERROR_NOT_LOGGED_ON = 1245;

    // ---------------------------------------------------------------- objects

    enum class ObjectType : uint8_t
    {
        Event, Semaphore, Mutant, Timer, Thread, File, Enumerator, Notify, Session, Other
    };

    struct GuestThread;

    struct KObject
    {
        ObjectType type;
        std::atomic<int32_t> handleCount{ 0 };
        uint32_t guestBody = 0;        // dispatcher header in guest memory (if any)
        std::string name;

        explicit KObject(ObjectType t) : type(t) {}
        virtual ~KObject() = default;

        // Waitable objects. Called with g_dispatcherLock held.
        virtual bool IsWaitable() const { return false; }
        virtual bool IsSignaled(GuestThread*) const { return false; }
        virtual void OnAcquire(GuestThread*) {}
    };

    struct KEvent : KObject
    {
        bool manualReset = true;
        bool signaled = false;
        KEvent() : KObject(ObjectType::Event) {}
        bool IsWaitable() const override { return true; }
        bool IsSignaled(GuestThread*) const override { return signaled; }
        void OnAcquire(GuestThread*) override { if (!manualReset) signaled = false; }
    };

    struct KSemaphore : KObject
    {
        int32_t count = 0, limit = 1;
        KSemaphore() : KObject(ObjectType::Semaphore) {}
        bool IsWaitable() const override { return true; }
        bool IsSignaled(GuestThread*) const override { return count > 0; }
        void OnAcquire(GuestThread*) override { count--; }
    };

    struct KMutant : KObject
    {
        GuestThread* owner = nullptr;
        int32_t recursion = 0;
        bool abandoned = false;
        KMutant() : KObject(ObjectType::Mutant) {}
        bool IsWaitable() const override { return true; }
        bool IsSignaled(GuestThread* t) const override { return owner == nullptr || owner == t; }
        void OnAcquire(GuestThread* t) override { owner = t; recursion++; }
    };

    struct KTimer : KObject
    {
        bool manualReset = true;
        bool signaled = false;
        uint64_t dueTicks = 0;      // PlatformTicks100ns domain, 0 = inactive
        uint32_t periodMs = 0;
        uint32_t apcRoutine = 0, apcContext = 0;
        GuestThread* apcThread = nullptr;
        KTimer() : KObject(ObjectType::Timer) {}
        bool IsWaitable() const override { return true; }
        bool IsSignaled(GuestThread*) const override { return signaled; }
        void OnAcquire(GuestThread*) override { if (!manualReset) signaled = false; }
    };

    struct KThreadObject;

    // Generic handle-only object (enumerators, sessions, notification listeners ...)
    struct KGeneric : KObject
    {
        explicit KGeneric(ObjectType t) : KObject(t) {}
        std::vector<uint8_t> data;
        uint32_t index = 0;
        uint64_t mask = 0;
        bool signaled = false;
        bool IsWaitable() const override { return type == ObjectType::Notify; }
        bool IsSignaled(GuestThread*) const override { return signaled; }
    };

    // Global dispatcher state: one lock + one condition variable keeps waits simple and correct.
    extern std::mutex g_dispatcherLock;
    extern std::condition_variable g_dispatcherCv;

    // Handles
    uint32_t HandleCreate(KObject* obj);
    KObject* HandleLookup(uint32_t handle);   // resolves pseudo handles; does not add a reference
    bool HandleClose(uint32_t handle);
    uint32_t HandleDuplicate(uint32_t handle);
    template <typename T> T* HandleLookupAs(uint32_t handle, ObjectType type)
    {
        KObject* o = HandleLookup(handle);
        return (o && o->type == type) ? static_cast<T*>(o) : nullptr;
    }

    // Objects that live in guest memory (KEVENT, KSEMAPHORE ... initialised by title code).
    KObject* ObjectFromGuest(uint32_t guestObject);
    uint32_t ObjectEnsureGuestBody(KObject* obj);
    KObject* NamedObjectFind(const std::string& name);
    void NamedObjectRegister(const std::string& name, KObject* obj);

    // Waiting. timeoutPtr is a guest pointer to a big-endian LARGE_INTEGER (0 = infinite).
    uint32_t WaitMultiple(KObject** objects, uint32_t count, bool waitAll, uint32_t timeoutPtr, bool alertable);
    uint32_t WaitSingle(KObject* object, uint32_t timeoutPtr, bool alertable);
    void SignalStateChanged();  // notify waiters (call after modifying state under g_dispatcherLock)
    int64_t TimeoutToRelativeTicks(uint32_t timeoutPtr); // <0 infinite

    // ---------------------------------------------------------------- threads

    constexpr uint32_t kPcrSize = 0x2D8;
    constexpr uint32_t kKThreadSize = 0xAB0;

    struct GuestThread
    {
        uint32_t threadId = 0;
        uint32_t handle = 0;
        uint32_t kthread = 0;       // X_KTHREAD in guest memory
        uint32_t pcr = 0;           // processor control region (r13)
        uint32_t stackBase = 0;     // allocation start (lowest address)
        uint32_t stackSize = 0;
        uint32_t tlsStatic = 0;
        uint32_t startAddress = 0, startContext = 0, xapiStartup = 0;
        uint32_t creationFlags = 0;
        uint32_t tlsSlots[64] = {};
        int32_t suspendCount = 0;
        bool started = false;
        bool exited = false;
        uint32_t exitCode = 0;
        std::string name;
        void* hostThread = nullptr;
        PPCContext* ctx = nullptr;
        KThreadObject* object = nullptr;
        std::vector<std::pair<uint32_t, std::vector<uint32_t>>> pendingApcs; // routine, args
        bool isHostHelper = false;  // interrupt/audio threads that only run callbacks
    };

    struct KThreadObject : KObject
    {
        GuestThread* thread = nullptr;
        KThreadObject() : KObject(ObjectType::Thread) {}
        bool IsWaitable() const override { return true; }
        bool IsSignaled(GuestThread*) const override { return thread && thread->exited; }
    };

    extern thread_local GuestThread* t_currentThread;

    GuestThread* ThreadCreate(uint32_t stackSize, uint32_t startAddress, uint32_t startContext,
                              uint32_t xapiStartup, uint32_t creationFlags, const char* name);
    void ThreadResume(GuestThread* thread);
    [[noreturn]] void ThreadExitCurrent(uint32_t exitCode);
    GuestThread* ThreadCreateHelper(const char* name); // host thread that calls into the guest
    GuestThread* ThreadFromId(uint32_t id);
    void ThreadsSetMainEntry(uint32_t entry, uint32_t stackSize);
    void ThreadsWaitForExit();
    void ThreadsRequestExit(uint32_t code);
    extern std::atomic<bool> g_exitRequested;

    // Executes a guest function on the calling host thread (which must own a GuestThread).
    uint64_t GuestInvoke(uint32_t address, std::initializer_list<uint64_t> args);

    // ---------------------------------------------------------------- module / kernel data

    struct ModuleInfo
    {
        uint32_t imageBase = 0, imageSize = 0, entryPoint = 0;
        uint32_t headerAddress = 0, headerSize = 0;   // copy of the XEX header in guest memory
        uint32_t ldrEntry = 0;                        // X_LDR_DATA_TABLE_ENTRY
        uint32_t tlsSlotCount = 0, tlsRawAddress = 0, tlsDataSize = 0, tlsRawSize = 0;
        uint32_t defaultStackSize = 0x40000;
        uint32_t titleId = 0;
        uint32_t executionIdAddress = 0;
        std::vector<uint8_t> header;
    };
    extern ModuleInfo g_module;

    bool KernelInit();
    void KernelBindImportVariables(const std::vector<std::pair<uint32_t, uint32_t>>& variableSlots,
                                   const std::vector<std::string>& libraries,
                                   const std::vector<uint32_t>& libraryOfSlot);
    uint32_t XexHeaderField(uint32_t key, bool& found);

    // ---------------------------------------------------------------- misc helpers

    void CompleteOverlapped(uint32_t overlapped, uint32_t result, uint32_t extended = 0, uint32_t length = 0);
    void SetEventByHandle(uint32_t handle);
    void SetEventByGuest(uint32_t guestEvent);

    uint64_t TimebaseNow();  // 50 MHz guest timebase

    // File system (file_system.cpp)
    void FileSystemInit(const std::string& gameDir, const std::string& dataDir);
    void FileSystemAddSymlink(const std::string& link, const std::string& target);
    void FileSystemRemoveSymlink(const std::string& link);
    std::string FileSystemResolve(const std::string& guestPath, bool& isWritable);
    const std::string& FileSystemDataDir();

    // GPU front end (gpu/command_processor.cpp)
    void GpuInit();
    void GpuShutdown();

    // Audio (kernel/audio.cpp)
    void AudioShutdown();

    // Formatting guest printf style strings (args fetched from registers/stack or va_list)
    std::string GuestFormat(const std::string& fmt, PPCContext& ctx, int firstArgReg, uint32_t vaList);
}

namespace wolf
{
    struct ExportRegistrar
    {
        ExportRegistrar(const char* name, PPCFunc* fn);
    };
}

// Helpers for writing imports. Every implementation is also registered by name so that
// XexGetProcedureAddress can hand out callable addresses for it.
#define WOLF_IMPORT(name) \
    PPC_FUNC(__imp__##name); \
    static ::wolf::ExportRegistrar s_exportRegistrar_##name(#name, __imp__##name); \
    PPC_FUNC(__imp__##name)
#define ARG_U32(n) (ctx.r##n.u32)
#define ARG_S32(n) (ctx.r##n.s32)
#define ARG_U64(n) (ctx.r##n.u64)
#define RET(v) do { ctx.r3.u64 = uint64_t(v); return; } while (0)
