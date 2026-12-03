// Translates dumped Xenos shaders (wolfdata/shaders/*.bin, written with --dump-shaders) and
// optionally validates the HLSL with the Slang compiler (Linux, libslang-compiler.so).
//   shader_test <dir> [path/to/libslang-compiler.so] [--print]
#include "../src/gpu/xenos_shader.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
#include <dlfcn.h>
#include <algorithm>

using namespace wolf::xenos;

typedef void* (*spCreateSession_t)(const char*);
typedef void* (*spCreateCompileRequest_t)(void*);
typedef void (*spSetCodeGenTarget_t)(void*, int);
typedef int (*spAddTranslationUnit_t)(void*, int, const char*);
typedef void (*spAddTranslationUnitSourceString_t)(void*, int, const char*, const char*);
typedef int (*spAddEntryPoint_t)(void*, int, const char*, int);
typedef int (*spCompile_t)(void*);
typedef const char* (*spGetDiagnosticOutput_t)(void*);
typedef void (*spDestroyCompileRequest_t)(void*);

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: shader_test <dir> [libslang-compiler.so] [--print]\n"); return 1; }
    bool print = false;
    const char* slangPath = nullptr;
    for (int i = 2; i < argc; i++)
    {
        if (!strcmp(argv[i], "--print")) print = true;
        else slangPath = argv[i];
    }

    void* lib = slangPath ? dlopen(slangPath, RTLD_NOW) : nullptr;
    if (slangPath && !lib) printf("cannot load %s: %s\n", slangPath, dlerror());
    auto createSession = lib ? (spCreateSession_t)dlsym(lib, "spCreateSession") : nullptr;
    void* session = createSession ? createSession(nullptr) : nullptr;

    int total = 0, translated = 0, compiled = 0;
    std::vector<std::filesystem::path> files;
    for (auto& e : std::filesystem::directory_iterator(argv[1])) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (auto& path : files)
    {
        if (path.extension() != ".bin") continue;
        std::ifstream f(path, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
        std::vector<uint32_t> words(bytes.size() / 4);
        for (size_t i = 0; i < words.size(); i++)
            words[i] = (uint32_t(bytes[i * 4]) << 24) | (uint32_t(bytes[i * 4 + 1]) << 16) | (uint32_t(bytes[i * 4 + 2]) << 8) | bytes[i * 4 + 3];
        bool pixel = path.filename().string().rfind("ps_", 0) == 0;
        auto r = Translate(pixel ? ShaderStage::Pixel : ShaderStage::Vertex, words.data(), uint32_t(words.size()));
        total++;
        if (r.ok) translated++;
        else printf("%s: translation problems: %s\n", path.filename().c_str(), r.error.c_str());
        if (print) printf("=== %s\n%s\n", path.filename().c_str(), r.hlsl.c_str());

        if (session)
        {
            auto req = ((spCreateCompileRequest_t)dlsym(lib, "spCreateCompileRequest"))(session);
            ((spSetCodeGenTarget_t)dlsym(lib, "spSetCodeGenTarget"))(req, 6 /* SPIRV */);
            int tu = ((spAddTranslationUnit_t)dlsym(lib, "spAddTranslationUnit"))(req, 2 /* HLSL */, "xe");
            ((spAddTranslationUnitSourceString_t)dlsym(lib, "spAddTranslationUnitSourceString"))(req, tu, path.filename().c_str(), r.hlsl.c_str());
            ((spAddEntryPoint_t)dlsym(lib, "spAddEntryPoint"))(req, tu, "main", pixel ? 5 : 1);
            int res = ((spCompile_t)dlsym(lib, "spCompile"))(req);
            const char* diag = ((spGetDiagnosticOutput_t)dlsym(lib, "spGetDiagnosticOutput"))(req);
            if (res == 0) compiled++;
            else printf("%s: HLSL compile failed:\n%s\n", path.filename().c_str(), diag ? diag : "");
            ((spDestroyCompileRequest_t)dlsym(lib, "spDestroyCompileRequest"))(req);
        }
    }
    printf("%d shaders, %d translated cleanly, %d compiled\n", total, translated, compiled);
    return 0;
}
