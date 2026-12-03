// Export registry: maps kernel/xam export names and ordinals to host implementations and gives
// them callable guest addresses (used by XexGetProcedureAddress and indirect calls).
#include "kernel.h"

#include <map>

namespace wolf
{
    constexpr uint32_t kExportTrampolineBase = 0x8F000000;

    static PPC_FUNC(ExportReturnZero)
    {
        (void)base;
        ctx.r3.u64 = 0;
    }

    static std::map<std::string, PPCFunc*>& Registry()
    {
        static std::map<std::string, PPCFunc*> r;
        return r;
    }

    ExportRegistrar::ExportRegistrar(const char* name, PPCFunc* fn)
    {
        Registry()[name] = fn;
    }

    struct ExportName { uint32_t ordinal; const char* name; };

#define XE_EXPORT(MODULE, ORDINAL, NAME, TYPE) { ORDINAL, #NAME },
    static const ExportName s_xamExports[] = {
#include <xbox/xam_table.inc>
    };
    static const ExportName s_kernelExports[] = {
#include <xbox/xboxkrnl_table.inc>
    };
#undef XE_EXPORT

    static std::mutex s_lock;
    static std::vector<std::pair<std::string, PPCFunc*>> s_trampolines;

    const char* ExportNameForOrdinal(bool xam, uint32_t ordinal)
    {
        if (xam)
        {
            for (auto& e : s_xamExports) if (e.ordinal == ordinal) return e.name;
        }
        else
        {
            for (auto& e : s_kernelExports) if (e.ordinal == ordinal) return e.name;
        }
        return nullptr;
    }

    // Returns a guest address that calls the named export (implemented or not).
    uint32_t ExportAddress(const std::string& name)
    {
        std::lock_guard lock(s_lock);
        for (size_t i = 0; i < s_trampolines.size(); i++)
            if (s_trampolines[i].first == name) return kExportTrampolineBase + uint32_t(i) * 4;
        auto it = Registry().find(name);
        s_trampolines.push_back({ name, it == Registry().end() ? nullptr : it->second });
        if (it == Registry().end()) LOGW("Export %s requested but not implemented", name.c_str());
        return kExportTrampolineBase + uint32_t(s_trampolines.size() - 1) * 4;
    }

    PPCFunc* HostExportForAddress(uint32_t target)
    {
        if (target < kExportTrampolineBase || target >= kExportTrampolineBase + 0x10000) return nullptr;
        std::lock_guard lock(s_lock);
        size_t i = (target - kExportTrampolineBase) / 4;
        if (i >= s_trampolines.size()) return nullptr;
        if (!s_trampolines[i].second)
        {
            LOGW("Unimplemented export %s called (returning 0)", s_trampolines[i].first.c_str());
            return &ExportReturnZero;
        }
        return s_trampolines[i].second;
    }
}
