// The shader importer's access to glslang and SPIRV-Cross (shader_compiler.cpp, a plain translation unit: their headers
// cannot share a module unit with import std). C types and callbacks only.
#pragma once

/// A file an #include names, found by the caller.
struct GfxIncludedFile
{
    const char* name;          // its resolved path (kept alive by the caller until the compilation ends)
    unsigned long long name_length;
    const char* text;          // its contents (likewise)
    unsigned long long text_length;
};

/// Finds @p requested, included by @p includer ("" for the main source), as #include "..." (@p local 1) or <...> (0):
/// 1 and @p file filled when found, 0 otherwise.
using GfxIncludeFunction = int (*)(void* context,
                                   const char* requested,
                                   const char* includer,
                                   int local,
                                   GfxIncludedFile* file);

/// What to compile.
struct GfxShaderCompilation
{
    const char* source;              // the source text (not terminated by its length: source_length counts)
    unsigned long long source_length;
    const char* source_name;         // for messages and debug information
    int stage;                       // ShaderAssetStage's value
    int hlsl;                        // 1 for HLSL
    const char* entry_point;
    const char* preamble;            // #define lines (may be empty)
    int debug_information;           // 1: line information and the source text in the SPIR-V
    GfxIncludeFunction include;
    void* include_context;
};

/// Where the results go (each callback may be called any number of times, in order).
struct GfxShaderOutput
{
    void* context;
    void (*spirv)(void* context, const unsigned int* words, unsigned long long count);
    void (*log)(void* context, const char* text, unsigned long long length);
    void (*binding)(void* context, unsigned set, unsigned binding, int kind, unsigned count, const char* name);
    void (*constant)(void* context, unsigned id, int kind, unsigned default_value, const char* name);
    void (*push_constants)(void* context, unsigned bytes);
    void (*workgroup)(void* context, unsigned x, unsigned y, unsigned z);
};

/// Compiles and reflects: 0 on success; 1 the source does not compile (the log says why); 2 the SPIR-V could not be
/// reflected; 3 glslang could not be initialized.
auto gfx_compile_and_reflect_shader(const GfxShaderCompilation* compilation,
                                    const GfxShaderOutput* output) noexcept -> int;
