#include "platform.h"
#include "log.h"

#include <chrono>
#include <thread>
#include <filesystem>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#include <process.h>
#include <stdio.h>
#else
#include <pthread.h>
#include <unistd.h>
#include <limits.h>
#include <sys/resource.h>
#endif

namespace wolf
{
    struct ThreadStart { std::function<void()> fn; };

#ifdef _WIN32
    static unsigned __stdcall ThreadTrampoline(void* p)
    {
        auto* start = static_cast<ThreadStart*>(p);
        start->fn();
        delete start;
        return 0;
    }

    void* PlatformCreateThread(std::function<void()> fn, size_t stackSize)
    {
        auto* start = new ThreadStart{ std::move(fn) };
        uintptr_t h = _beginthreadex(nullptr, unsigned(stackSize), ThreadTrampoline, start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        return reinterpret_cast<void*>(h);
    }

    void PlatformJoinThread(void* handle)
    {
        WaitForSingleObject(handle, INFINITE);
        CloseHandle(handle);
    }

    void PlatformSetThreadName(const char* name)
    {
        wchar_t wide[128];
        MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 128);
        using SetDesc = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        static auto fn = reinterpret_cast<SetDesc>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"));
        if (fn) fn(GetCurrentThread(), wide);
    }

    uint64_t PlatformSystemTimeFiletime()
    {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }

    std::string PlatformExecutableDir()
    {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        return ToUtf8(std::filesystem::path(path).parent_path());
    }

    int PlatformRaiseOpenFileLimit()
    {
        // UCRT allows 8192 streams, the older msvcrt.dll (MinGW default) 2048
        for (int n : { 8192, 4096, 2048 })
            if (_setmaxstdio(n) != -1) return n;
        return _getmaxstdio();
    }

    std::string PlatformPickFolder(const char* title)
    {
        std::string result;
        HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        IFileOpenDialog* dialog = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog))))
        {
            DWORD options = 0;
            dialog->GetOptions(&options);
            dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
            wchar_t wtitle[256];
            MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 256);
            dialog->SetTitle(wtitle);
            if (SUCCEEDED(dialog->Show(nullptr)))
            {
                IShellItem* item = nullptr;
                if (SUCCEEDED(dialog->GetResult(&item)))
                {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
                    {
                        result = ToUtf8(std::filesystem::path(path));
                        CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            dialog->Release();
        }
        if (SUCCEEDED(hrInit)) CoUninitialize();
        return result;
    }

    void PlatformMessageBox(const char* title, const char* text)
    {
        wchar_t wtitle[256], wtext[2048];
        MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 256);
        MultiByteToWideChar(CP_UTF8, 0, text, -1, wtext, 2048);
        MessageBoxW(nullptr, wtext, wtitle, MB_OK | MB_ICONINFORMATION);
    }
#else
    static void* ThreadTrampoline(void* p)
    {
        auto* start = static_cast<ThreadStart*>(p);
        start->fn();
        delete start;
        return nullptr;
    }

    void* PlatformCreateThread(std::function<void()> fn, size_t stackSize)
    {
        auto* start = new ThreadStart{ std::move(fn) };
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, stackSize);
        pthread_t* t = new pthread_t;
        if (pthread_create(t, &attr, ThreadTrampoline, start) != 0)
        {
            LOGE("pthread_create failed");
            delete t;
            delete start;
            t = nullptr;
        }
        pthread_attr_destroy(&attr);
        return t;
    }

    void PlatformJoinThread(void* handle)
    {
        auto* t = static_cast<pthread_t*>(handle);
        pthread_join(*t, nullptr);
        delete t;
    }

    void PlatformSetThreadName(const char* name)
    {
        char shortName[16];
        snprintf(shortName, sizeof(shortName), "%s", name);
        pthread_setname_np(pthread_self(), shortName);
    }

    uint64_t PlatformSystemTimeFiletime()
    {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        uint64_t unix100ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100);
        return unix100ns + 116444736000000000ull;
    }

    std::string PlatformExecutableDir()
    {
        char path[PATH_MAX] = {};
        ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
        if (n <= 0) return ".";
        return std::filesystem::path(std::string(path, size_t(n))).parent_path().string();
    }

    int PlatformRaiseOpenFileLimit()
    {
        rlimit rl{};
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return -1;
        if (rl.rlim_cur < rl.rlim_max)
        {
            rl.rlim_cur = rl.rlim_max;
            setrlimit(RLIMIT_NOFILE, &rl);
            getrlimit(RLIMIT_NOFILE, &rl);
        }
        return rl.rlim_cur > 0x7FFFFFFF ? 0x7FFFFFFF : int(rl.rlim_cur);
    }

    std::string PlatformPickFolder(const char*) { return {}; }
    void PlatformMessageBox(const char* title, const char* text) { LOGI("%s: %s", title, text); }
#endif

    uint64_t PlatformTicks100ns()
    {
        static auto start = std::chrono::steady_clock::now();
        auto d = std::chrono::steady_clock::now() - start;
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count() / 100);
    }

    void PlatformSleepMs(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
    void PlatformYield() { std::this_thread::yield(); }
}
