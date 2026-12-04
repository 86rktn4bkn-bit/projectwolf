// xam.xex: users, input, content (saves), UI, notifications, tasks and networking stubs.
#include <algorithm>
#include <unordered_map>
#include "kernel.h"
#include "../core/platform.h"
#include "../input/input.h"

#include <filesystem>

namespace fs = std::filesystem;

namespace wolf
{
    static std::unordered_map<std::string, std::string> s_contentRoots; // root name -> host dir

    static uint32_t FinishXam(uint32_t overlapped, uint32_t result, uint32_t length = 0)
    {
        if (overlapped)
        {
            CompleteOverlapped(overlapped, result, result, length);
            return ERROR_IO_PENDING;
        }
        return result;
    }

    static std::vector<KGeneric*> s_listeners;
    static std::mutex s_listenerLock;

    static void PostNotification(uint32_t id, uint32_t param)
    {
        std::lock_guard lock(s_listenerLock);
        for (auto* l : s_listeners)
        {
            // data holds pairs of (id, param) as uint32 big-endian
            uint8_t rec[8];
            uint32_t a = id, b = param;
            memcpy(rec, &a, 4);
            memcpy(rec + 4, &b, 4);
            l->data.insert(l->data.end(), rec, rec + 8);
            std::lock_guard dl(g_dispatcherLock);
            l->signaled = true;
        }
        SignalStateChanged();
    }
}

using namespace wolf;

// ------------------------------------------------------------------ system / loader

WOLF_IMPORT(XamGetSystemVersion) { RET(0x20005302); }

WOLF_IMPORT(XamGetExecutionId)
{
    if (ARG_U32(3)) Store32(ARG_U32(3), g_module.executionIdAddress);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(XamLoaderGetLaunchData) { RET(ERROR_NOT_FOUND); }
WOLF_IMPORT(XamLoaderSetLaunchData) { RET(ERROR_SUCCESS); }

WOLF_IMPORT(XamLoaderLaunchTitle)
{
    LOGI("XamLoaderLaunchTitle(%s) - exiting", LoadString(ARG_U32(3)).c_str());
    ThreadsRequestExit(0);
    ThreadExitCurrent(0);
}

WOLF_IMPORT(XamLoaderTerminateTitle)
{
    LOGI("XamLoaderTerminateTitle - exiting");
    ThreadsRequestExit(0);
    ThreadExitCurrent(0);
}

WOLF_IMPORT(XamSwapDisc) { RET(ERROR_FUNCTION_FAILED); }

WOLF_IMPORT(XGetAVPack) { RET(6); }
WOLF_IMPORT(XGetGameRegion) { RET(0xFFFF); }
WOLF_IMPORT(XGetVideoCapabilities) { RET(0); }

WOLF_IMPORT(XGetVideoMode)
{
    // X_VIDEO_MODE
    uint32_t m = ARG_U32(3);
    memset(Host(m), 0, 0x30);
    Store32(m + 0x00, 1280);
    Store32(m + 0x04, 720);
    Store32(m + 0x08, 0);
    Store32(m + 0x0C, 1);
    Store32(m + 0x10, 1);
    StoreF32(m + 0x14, 60.0f);
    Store32(m + 0x18, 1);
    Store32(m + 0x1C, 0x4A);
    Store32(m + 0x20, 1);
    RET(0);
}

WOLF_IMPORT(XamAlloc)
{
    // (flags, size, out_ptr)
    uint32_t a = g_virtualHeap.Alloc(ARG_U32(4), 0x1000);
    Store32(ARG_U32(5), a);
    RET(a ? ERROR_SUCCESS : 8);
}

WOLF_IMPORT(XamFree) { g_virtualHeap.Free(ARG_U32(3)); RET(ERROR_SUCCESS); }

// ------------------------------------------------------------------ tasks

WOLF_IMPORT(XamTaskSchedule)
{
    // (callback, context, unknown, handle_out)
    GuestThread* t = ThreadCreate(0x10000, ARG_U32(3), ARG_U32(4), 0, 0, "XamTask");
    uint32_t h = HandleCreate(t->object);
    if (ARG_U32(6)) Store32(ARG_U32(6), h);
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamTaskShouldExit) { RET(g_exitRequested ? 1 : 0); }
WOLF_IMPORT(XamTaskCloseHandle) { HandleClose(ARG_U32(3)); RET(ERROR_SUCCESS); }

// ------------------------------------------------------------------ users

WOLF_IMPORT(XamUserGetSigninState) { RET(ARG_U32(3) == 0 ? 1 : 0); }

WOLF_IMPORT(XamUserGetXUID)
{
    // (user_index, type?, xuid_ptr)  - older XDKs: (user_index, xuid_ptr)
    uint32_t out = ARG_U32(5) ? ARG_U32(5) : ARG_U32(4);
    if (ARG_U32(3) != 0) RET(ERROR_NO_SUCH_USER);
    if (out) Store64(out, 0xE000000057304C46ull);
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamUserGetName)
{
    // (user_index, buffer, buffer_size)
    if (ARG_U32(3) != 0) RET(ERROR_NO_SUCH_USER);
    const char* name = "Player";
    uint32_t size = ARG_U32(5);
    if (size)
    {
        size_t n = std::min<size_t>(strlen(name), size - 1);
        memcpy(Host(ARG_U32(4)), name, n);
        Store8(ARG_U32(4) + uint32_t(n), 0);
    }
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamUserGetSigninInfo)
{
    // (user_index, flags, X_USER_SIGNIN_INFO*)
    uint32_t out = ARG_U32(5);
    memset(Host(out), 0, 0x28);
    if (ARG_U32(3) != 0) RET(ERROR_NO_SUCH_USER);
    Store64(out, 0xE000000057304C46ull);
    Store32(out + 0x0C, 1);  // signin state: signed in locally
    memcpy(Host(out + 0x18), "Player", 6);
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamUserCheckPrivilege)
{
    // (user_index, privilege, result_ptr)
    if (ARG_U32(5)) Store32(ARG_U32(5), 1);
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamUserAreUsersFriends)
{
    // (user_index, xuids, count, result_ptr, overlapped)
    if (ARG_U32(6)) Store32(ARG_U32(6), 0);
    RET(FinishXam(ARG_U32(7), ERROR_SUCCESS));
}

WOLF_IMPORT(XamUserGetDeviceContext) { if (ARG_U32(5)) Store32(ARG_U32(5), 0); RET(ERROR_SUCCESS); }

WOLF_IMPORT(XamUserReadProfileSettings)
{
    // (title_id, user_index, xuid_count, xuids, setting_count, setting_ids, buffer_size_ptr, buffer, overlapped)
    uint32_t settingCount = ARG_U32(7), ids = ARG_U32(8), sizePtr = ARG_U32(9), buffer = ARG_U32(10);
    uint32_t overlapped = Load32(ctx.r1.u32 + 0x54);
    uint32_t xuidCount = std::max<uint32_t>(ARG_U32(5), 1);
    uint32_t needed = 8 + settingCount * xuidCount * 0x28;
    // binary/unicode settings get trailing data space
    for (uint32_t i = 0; i < settingCount; i++)
    {
        uint32_t id = Load32(ids + i * 4);
        uint32_t type = id >> 28, size = (id >> 16) & 0xFFF;
        if (type == 4 || type == 6) needed += ((size + 7) & ~7u) * xuidCount;
    }
    uint32_t available = Load32(sizePtr);
    if (!buffer || available < needed)
    {
        Store32(sizePtr, needed);
        RET(ERROR_INSUFFICIENT_BUFFER);
    }
    memset(Host(buffer), 0, needed);
    uint32_t settingsStart = buffer + 8;
    Store32(buffer, settingCount * xuidCount);
    Store32(buffer + 4, settingsStart);
    uint32_t extra = settingsStart + settingCount * xuidCount * 0x28;
    uint32_t p = settingsStart;
    for (uint32_t u = 0; u < xuidCount; u++)
    {
        for (uint32_t i = 0; i < settingCount; i++, p += 0x28)
        {
            uint32_t id = Load32(ids + i * 4);
            uint32_t type = id >> 28, size = (id >> 16) & 0xFFF;
            Store32(p + 0x00, 0);              // source: not set -> title uses its defaults
            Store32(p + 0x08, ARG_U32(4));     // user index
            Store32(p + 0x10, id);
            Store8(p + 0x18, uint8_t(type));
            if (type == 4 || type == 6)
            {
                Store32(p + 0x20, 0);
                Store32(p + 0x24, extra);
                extra += (size + 7) & ~7u;
            }
        }
    }
    RET(FinishXam(overlapped, ERROR_SUCCESS));
}

WOLF_IMPORT(XamUserWriteProfileSettings)
{
    // (title_id, user_index, setting_count, settings, overlapped)
    RET(FinishXam(ARG_U32(7), ERROR_SUCCESS));
}

WOLF_IMPORT(XamUserCreateStatsEnumerator) { RET(ERROR_FUNCTION_FAILED); }
WOLF_IMPORT(XamUserCreateAchievementEnumerator)
{
    // (title_id, user_index, xuid, flags, offset, count, buffer_size_ptr, handle_ptr)
    if (ARG_U32(9)) Store32(ARG_U32(9), 0x500);
    auto* e = new KGeneric(ObjectType::Enumerator);
    Store32(ARG_U32(10), HandleCreate(e));
    RET(ERROR_SUCCESS);
}

// ------------------------------------------------------------------ input

WOLF_IMPORT(XamInputGetCapabilities)
{
    // (user_index, flags, caps)
    uint32_t user = ARG_U32(3);
    if (user >= 4 || !InputIsConnected(user)) RET(ERROR_DEVICE_NOT_CONNECTED);
    uint32_t caps = ARG_U32(5);
    memset(Host(caps), 0, 0x18);
    Store8(caps + 0, 1);      // XINPUT_DEVTYPE_GAMEPAD
    Store8(caps + 1, 1);      // XINPUT_DEVSUBTYPE_GAMEPAD
    Store16(caps + 4, 0xF3FF);
    Store8(caps + 6, 0xFF);
    Store8(caps + 7, 0xFF);
    Store16(caps + 8, 0xFFC0); Store16(caps + 10, 0xFFC0); Store16(caps + 12, 0xFFC0); Store16(caps + 14, 0xFFC0);
    Store16(caps + 16, 0xFFFF); Store16(caps + 18, 0xFFFF);
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamInputGetState)
{
    // (user_index, flags, X_INPUT_STATE*)
    uint32_t user = ARG_U32(3);
    if (user >= 4 || !InputIsConnected(user)) RET(ERROR_DEVICE_NOT_CONNECTED);
    GamepadState s = InputGetGamepad(user);
    uint32_t out = ARG_U32(5);
    Store32(out + 0, s.packet);
    Store16(out + 4, s.buttons);
    Store8(out + 6, s.leftTrigger);
    Store8(out + 7, s.rightTrigger);
    Store16(out + 8, uint16_t(s.thumbLX));
    Store16(out + 10, uint16_t(s.thumbLY));
    Store16(out + 12, uint16_t(s.thumbRX));
    Store16(out + 14, uint16_t(s.thumbRY));
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamInputSetState)
{
    uint32_t user = ARG_U32(3);
    if (user >= 4 || !InputIsConnected(user)) RET(ERROR_DEVICE_NOT_CONNECTED);
    uint32_t vib = ARG_U32(5);
    InputSetVibration(user, Load16(vib), Load16(vib + 2));
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamInputGetKeystrokeEx)
{
    // (user_index_ptr, flags, X_INPUT_KEYSTROKE*)
    Keystroke k;
    if (!InputPopKeystroke(k)) RET(ERROR_EMPTY);
    static const bool trace = getenv("WOLF_TRACE_KEYS") != nullptr;
    if (trace) LOGI("Keystroke -> game: vk %02X char %04X flags %02X", k.virtualKey, k.unicode, k.flags);
    uint32_t out = ARG_U32(5);
    Store16(out + 0, k.virtualKey);
    Store16(out + 2, k.unicode);
    Store16(out + 4, k.flags);
    Store8(out + 6, 0);
    Store8(out + 7, k.hidCode);
    if (ARG_U32(3)) Store32(ARG_U32(3), 0);
    RET(ERROR_SUCCESS);
}

// ------------------------------------------------------------------ notifications

WOLF_IMPORT(XamNotifyCreateListener)
{
    auto* l = new KGeneric(ObjectType::Notify);
    l->mask = ARG_U64(3);
    {
        std::lock_guard lock(s_listenerLock);
        s_listeners.push_back(l);
    }
    uint32_t h = HandleCreate(l);
    // report the signed in user and the storage device once, like the dashboard does at boot
    static bool once = false;
    if (!once)
    {
        once = true;
        PostNotification(0x0000000A, 1);  // XN_SYS_SIGNINCHANGED
    }
    RET(h);
}

WOLF_IMPORT(XNotifyGetNext)
{
    // (handle, match_id, id_ptr, param_ptr)
    auto* l = HandleLookupAs<KGeneric>(ARG_U32(3), ObjectType::Notify);
    if (!l) RET(0);
    std::lock_guard lock(s_listenerLock);
    uint32_t match = ARG_U32(4);
    for (size_t i = 0; i + 8 <= l->data.size(); i += 8)
    {
        uint32_t id, param;
        memcpy(&id, &l->data[i], 4);
        memcpy(&param, &l->data[i + 4], 4);
        if (match && id != match) continue;
        l->data.erase(l->data.begin() + long(i), l->data.begin() + long(i + 8));
        if (ARG_U32(5)) Store32(ARG_U32(5), id);
        if (ARG_U32(6)) Store32(ARG_U32(6), param);
        std::lock_guard dl(g_dispatcherLock);
        l->signaled = !l->data.empty();
        RET(1);
    }
    RET(0);
}

// ------------------------------------------------------------------ UI

WOLF_IMPORT(XamShowSigninUI) { RET(ERROR_SUCCESS); }
WOLF_IMPORT(XamShowFriendsUI) { RET(ERROR_SUCCESS); }
WOLF_IMPORT(XamShowGamerCardUIForXUID) { RET(ERROR_SUCCESS); }
WOLF_IMPORT(XamShowMarketplaceUI) { RET(ERROR_SUCCESS); }

WOLF_IMPORT(XamShowDeviceSelectorUI)
{
    // (user_index, content_type, content_flags, total_requested, device_id_ptr, overlapped)
    if (ARG_U32(7)) Store32(ARG_U32(7), 1);
    RET(FinishXam(ARG_U32(8), ERROR_SUCCESS));
}

WOLF_IMPORT(XamShowMessageBoxUIEx)
{
    // (user_index, title, text, button_count, buttons, focus_button, flags, result_ptr, overlapped)
    std::string title = Narrow(LoadWString(ARG_U32(4))), text = Narrow(LoadWString(ARG_U32(5)));
    LOGW("Message box: %s - %s", title.c_str(), text.c_str());
    if (ARG_U32(10)) Store32(ARG_U32(10), ARG_U32(8));
    RET(FinishXam(Load32(ctx.r1.u32 + 0x54), ERROR_SUCCESS));
}

// ------------------------------------------------------------------ content (save games)

WOLF_IMPORT(XamContentCreateEx)
{
    // (user_index, root_name, content_data, flags, disposition_ptr, license_mask_ptr, cache_size, content_size, overlapped)
    std::string root = LoadString(ARG_U32(4));
    uint32_t data = ARG_U32(5);
    std::string fileName = LoadString(data + 0x108, 42);
    uint32_t contentType = Load32(data + 4);
    uint32_t flags = ARG_U32(6);
    char typeDir[16];
    snprintf(typeDir, sizeof(typeDir), "%08X", contentType);
    fs::path dir = fs::u8path(FileSystemDataDir()) / "content" / typeDir / fs::u8path(fileName);
    std::error_code ec;
    bool existed = fs::exists(dir, ec);
    uint32_t mode = flags & 0xF; // 1 create new, 2 create always, 3 open existing, 4 open always, 5 truncate existing
    if (mode == 3 && !existed) RET(FinishXam(Load32(ctx.r1.u32 + 0x54), ERROR_PATH_NOT_FOUND));
    if (mode == 1 && existed) RET(FinishXam(Load32(ctx.r1.u32 + 0x54), ERROR_ALREADY_EXISTS));
    fs::create_directories(dir, ec);
    FileSystemAddSymlink(root + ":", "HOST:" + ToUtf8(dir));
    s_contentRoots[root] = ToUtf8(dir);
    if (ARG_U32(7)) Store32(ARG_U32(7), existed ? 2 : 1);
    if (ARG_U32(8)) Store32(ARG_U32(8), 0xFFFFFFFF);
    LOGI("XamContentCreateEx %s: -> %s", root.c_str(), ToUtf8(dir).c_str());
    RET(FinishXam(Load32(ctx.r1.u32 + 0x54), ERROR_SUCCESS));
}

WOLF_IMPORT(XamContentClose)
{
    std::string root = LoadString(ARG_U32(3));
    FileSystemRemoveSymlink(root + ":");
    s_contentRoots.erase(root);
    RET(FinishXam(ARG_U32(4), ERROR_SUCCESS));
}

WOLF_IMPORT(XamContentDelete) { RET(FinishXam(ARG_U32(5), ERROR_SUCCESS)); }

WOLF_IMPORT(XamContentGetDeviceState) { RET(FinishXam(ARG_U32(5), ERROR_SUCCESS)); }

WOLF_IMPORT(XamContentGetDeviceData)
{
    // (device_id, XDEVICE_DATA*)
    uint32_t out = ARG_U32(4);
    memset(Host(out), 0, 0x50);
    Store32(out + 0, ARG_U32(3));
    Store32(out + 4, 1);                 // hard drive
    Store64(out + 8, 20ull << 30);
    Store64(out + 16, 10ull << 30);
    StoreWString(out + 24, u"Hard Drive", 28);
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamContentResolve) { RET(ERROR_FUNCTION_FAILED); }

WOLF_IMPORT(XamContentCreateEnumerator)
{
    // (user_index, device_id, content_type, content_flags, items_per_enum, buffer_size_ptr, handle_ptr)
    if (ARG_U32(8)) Store32(ARG_U32(8), std::max<uint32_t>(ARG_U32(7), 1) * 0x134);
    auto* e = new KGeneric(ObjectType::Enumerator);
    Store32(ARG_U32(9), HandleCreate(e));
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamCreateEnumeratorHandle)
{
    // (user_index, app_id, open_message, close_message, extra_size, item_count, flags, handle_out)
    auto* e = new KGeneric(ObjectType::Enumerator);
    uint32_t extra = ARG_U32(7);
    e->index = g_virtualHeap.Alloc(extra + 0x40);   // private structure handed to the caller
    e->mask = (uint64_t(ARG_U32(4)) << 32) | ARG_U32(6);
    uint32_t h = HandleCreate(e);
    if (ARG_U32(10)) Store32(ARG_U32(10), h);
    LOGT("XamCreateEnumeratorHandle app %u msg %X extra %u -> %X", ARG_U32(4), ARG_U32(5), extra, h);
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamGetPrivateEnumStructureFromHandle)
{
    // (handle, out_ptr)
    auto* e = HandleLookupAs<KGeneric>(ARG_U32(3), ObjectType::Enumerator);
    if (!e || !e->index) RET(STATUS_INVALID_HANDLE);
    Store32(ARG_U32(4), e->index);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(XamEnumerate)
{
    // (handle, flags, buffer, buffer_size, items_returned_ptr, overlapped)
    if (ARG_U32(7)) Store32(ARG_U32(7), 0);
    uint32_t r = ERROR_NO_MORE_FILES;
    if (ARG_U32(8))
    {
        CompleteOverlapped(ARG_U32(8), r, r, 0);
        RET(ERROR_IO_PENDING);
    }
    RET(r);
}

// ------------------------------------------------------------------ sessions & messages

WOLF_IMPORT(XamSessionCreateHandle)
{
    auto* s = new KGeneric(ObjectType::Session);
    Store32(ARG_U32(3), HandleCreate(s));
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XamSessionRefObjByHandle)
{
    KObject* o = HandleLookup(ARG_U32(3));
    if (!o) RET(ERROR_INVALID_HANDLE);
    Store32(ARG_U32(4), ObjectEnsureGuestBody(o));
    RET(ERROR_SUCCESS);
}

WOLF_IMPORT(XMsgInProcessCall)
{
    // (app, message, param1, param2)
    LOGT("XMsgInProcessCall app %08X msg %08X", ARG_U32(3), ARG_U32(4));
    if (ARG_U32(3) == 0xFA) RET(STATUS_SUCCESS); // content app: enumerations start empty
    RET(STATUS_UNSUCCESSFUL);
}

WOLF_IMPORT(XMsgStartIORequest)
{
    // (app, message, overlapped, buffer, buffer_length)
    LOGT("XMsgStartIORequest app %08X msg %08X", ARG_U32(3), ARG_U32(4));
    if (ARG_U32(5)) { CompleteOverlapped(ARG_U32(5), STATUS_UNSUCCESSFUL, STATUS_UNSUCCESSFUL); RET(ERROR_IO_PENDING); }
    RET(STATUS_UNSUCCESSFUL);
}

WOLF_IMPORT(XMsgStartIORequestEx)
{
    LOGT("XMsgStartIORequestEx app %08X msg %08X", ARG_U32(3), ARG_U32(4));
    if (ARG_U32(5)) { CompleteOverlapped(ARG_U32(5), STATUS_UNSUCCESSFUL, STATUS_UNSUCCESSFUL); RET(ERROR_IO_PENDING); }
    RET(STATUS_UNSUCCESSFUL);
}

WOLF_IMPORT(XMsgCancelIORequest) { RET(STATUS_SUCCESS); }

// ------------------------------------------------------------------ voice

WOLF_IMPORT(XamVoiceIsActiveProcess) { RET(0); }
WOLF_IMPORT(XamVoiceHeadsetPresent) { RET(0); }
WOLF_IMPORT(XamVoiceCreate) { RET(ERROR_DEVICE_NOT_CONNECTED); }
WOLF_IMPORT(XamVoiceClose) { RET(0); }
WOLF_IMPORT(XamVoiceSubmitPacket) { RET(ERROR_DEVICE_NOT_CONNECTED); }

// ------------------------------------------------------------------ network (offline)

static uint32_t s_wsaError = 10050; // WSAENETDOWN

WOLF_IMPORT(NetDll_WSAStartup)
{
    // (caller, version, WSADATA*)
    if (ARG_U32(5))
    {
        memset(Host(ARG_U32(5)), 0, 0x190);
        Store16(ARG_U32(5), 0x0202);
        Store16(ARG_U32(5) + 2, 0x0202);
    }
    RET(0);
}

WOLF_IMPORT(NetDll_WSAGetLastError) { RET(s_wsaError); }
WOLF_IMPORT(NetDll_XNetStartup) { RET(0); }
WOLF_IMPORT(NetDll_XNetGetTitleXnAddr)
{
    if (ARG_U32(4)) memset(Host(ARG_U32(4)), 0, 0x24);
    RET(0x4); // XNET_GET_XNADDR_ETHERNET (offline, no address)
}
WOLF_IMPORT(NetDll_XNetRegisterKey) { RET(0); }
WOLF_IMPORT(NetDll_XNetUnregisterKey) { RET(0); }
WOLF_IMPORT(NetDll_XNetXnAddrToInAddr) { RET(10065); }
WOLF_IMPORT(NetDll_XNetInAddrToXnAddr) { RET(10065); }
WOLF_IMPORT(NetDll_XNetXnAddrToMachineId) { RET(10065); }
WOLF_IMPORT(NetDll_XNetConnect) { RET(10065); }
WOLF_IMPORT(NetDll_XNetDnsLookup) { RET(10065); }
WOLF_IMPORT(NetDll_XNetDnsRelease) { RET(0); }
WOLF_IMPORT(NetDll_XNetQosListen) { RET(10065); }
WOLF_IMPORT(NetDll_XNetQosLookup) { RET(10065); }
WOLF_IMPORT(NetDll_XNetQosRelease) { RET(0); }
// "Null network": sockets can be created and bound so the engine stops retrying every frame
// (it used to fill the console with "UDP_OpenSocket: socket: WSAENETDOWN"), but nothing is ever
// received and TCP connections are refused. All NetDll functions take the caller type first.
namespace
{
    constexpr uint32_t kWsaWouldBlock = 10035, kWsaConnRefused = 10061, kWsaNotSock = 10038;
    struct FakeSocket { uint32_t type = 0; uint16_t port = 0; };
    std::mutex s_socketLock;
    std::unordered_map<uint32_t, FakeSocket> s_sockets;
    uint32_t s_nextSocket = 0x100;

    bool FindSocket(uint32_t s, FakeSocket& out)
    {
        std::lock_guard lock(s_socketLock);
        auto it = s_sockets.find(s);
        if (it == s_sockets.end()) return false;
        out = it->second;
        return true;
    }
}

WOLF_IMPORT(NetDll_socket)
{
    // (caller, af, type, protocol)
    std::lock_guard lock(s_socketLock);
    uint32_t s = s_nextSocket++;
    s_sockets[s] = FakeSocket{ ARG_U32(5), 0 };
    s_wsaError = 0;
    RET(s);
}
WOLF_IMPORT(NetDll_closesocket)
{
    std::lock_guard lock(s_socketLock);
    s_sockets.erase(ARG_U32(4));
    RET(0);
}
WOLF_IMPORT(NetDll_ioctlsocket) { RET(0); }
WOLF_IMPORT(NetDll_setsockopt) { RET(0); }
WOLF_IMPORT(NetDll_getsockopt) { RET(0); }
WOLF_IMPORT(NetDll_shutdown) { RET(0); }
WOLF_IMPORT(NetDll_bind)
{
    // (caller, s, sockaddr*, namelen): remember the port for getsockname
    uint32_t addr = ARG_U32(5);
    std::lock_guard lock(s_socketLock);
    auto it = s_sockets.find(ARG_U32(4));
    if (it == s_sockets.end()) { s_wsaError = kWsaNotSock; RET(0xFFFFFFFF); }
    if (addr) it->second.port = Load16(addr + 2);
    RET(0);
}
WOLF_IMPORT(NetDll_getsockname)
{
    // (caller, s, sockaddr*, int* namelen): AF_INET 127.0.0.1
    FakeSocket f;
    if (!FindSocket(ARG_U32(4), f)) { s_wsaError = kWsaNotSock; RET(0xFFFFFFFF); }
    uint32_t addr = ARG_U32(5);
    if (addr)
    {
        memset(Host(addr), 0, 16);
        Store16(addr, 2);
        Store16(addr + 2, f.port);
        Store32(addr + 4, 0x7F000001);
    }
    if (ARG_U32(6)) Store32(ARG_U32(6), 16);
    RET(0);
}
WOLF_IMPORT(NetDll_connect)
{
    FakeSocket f;
    if (!FindSocket(ARG_U32(4), f)) { s_wsaError = kWsaNotSock; RET(0xFFFFFFFF); }
    if (f.type == 2) RET(0);            // UDP: just sets the default destination
    s_wsaError = kWsaConnRefused;       // TCP: nobody is listening
    RET(0xFFFFFFFF);
}
WOLF_IMPORT(NetDll_listen) { RET(0); }
// Nothing ever connects. The game's debug HTTP server (port 8080) polls accept/select in a loop:
// without waiting there, that thread burned a whole CPU core for the entire session.
WOLF_IMPORT(NetDll_accept) { PlatformSleepMs(10); s_wsaError = kWsaWouldBlock; RET(0xFFFFFFFF); }
WOLF_IMPORT(NetDll_select)
{
    // (caller, nfds, readfds, writefds, exceptfds, timeout): nothing is ever ready, so wait out
    // the timeout like a real select (null timeout = wait forever: wait in slices)
    for (uint32_t set : { ARG_U32(5), ARG_U32(6), ARG_U32(7) })
        if (set) Store32(set, 0);
    uint32_t tv = ARG_U32(8);
    uint64_t ms = 100;
    if (tv) ms = uint64_t(Load32(tv)) * 1000 + Load32(tv + 4) / 1000;
    PlatformSleepMs(uint32_t(std::clamp<uint64_t>(ms, 1, 100)));
    RET(0);
}
WOLF_IMPORT(NetDll_recv) { PlatformSleepMs(1); s_wsaError = kWsaWouldBlock; RET(0xFFFFFFFF); }
WOLF_IMPORT(NetDll_recvfrom) { PlatformSleepMs(1); s_wsaError = kWsaWouldBlock; RET(0xFFFFFFFF); }
WOLF_IMPORT(NetDll_send) { RET(ARG_U32(6)); }      // (caller, s, buf, len, flags): pretend it was sent
WOLF_IMPORT(NetDll_sendto) { RET(ARG_U32(6)); }    // (caller, s, buf, len, flags, to, tolen)
WOLF_IMPORT(NetDll_inet_addr)
{
    // (caller, const char*): dotted IPv4 in network byte order (big-endian = as written)
    uint32_t p = ARG_U32(4);
    if (!p) RET(0xFFFFFFFF);
    const char* sz = reinterpret_cast<const char*>(Host(p));
    uint32_t parts[4] = {}, n = 0, value = 0;
    bool digit = false;
    for (size_t i = 0; i < 64; i++)
    {
        char c = sz[i];
        if (c >= '0' && c <= '9') { value = value * 10 + uint32_t(c - '0'); digit = true; if (value > 255) RET(0xFFFFFFFF); continue; }
        if ((c == '.' || c == 0) && digit && n < 4) { parts[n++] = value; value = 0; digit = false; if (c == 0) break; continue; }
        RET(0xFFFFFFFF);
    }
    if (n != 4) RET(0xFFFFFFFF);
    RET((parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3]);
}
WOLF_IMPORT(NetDll___WSAFDIsSet) { RET(0); }
