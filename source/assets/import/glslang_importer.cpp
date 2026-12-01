// shader.glslang: the stage from the settings or the extension, definitions as a preamble, includes read through the
// context's FileSource (each file kept alive until the compilation ends, and listed as a dependency), the SPIR-V and its
// interface gathered from the compiler's callbacks and sorted.
module;

#include "shader_compiler.hpp"

module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 16> EXTENSIONS{".vert", ".tesc", ".tese", ".geom", ".frag", ".comp", ".task", ".mesh",
                                                      ".rgen", ".rahit", ".rchit", ".rmiss", ".rint", ".rcall", ".glsl", ".hlsl"};

constexpr ImporterInformation INFORMATION{
    .identifier = "shader.glslang",
    .kind = ImportKind::SHADER,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "glslang + SPIRV-Cross",
    .library_version = "vulkan-sdk-1.4.350.0",
    .license = "BSD-3-Clause AND Apache-2.0",
    .extensions = EXTENSIONS,
    .magics = {},
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::EXTERNAL_REFERENCES,
};

/// The stage an extension names.
auto
stage_of_extension(std::string_view extension) -> std::optional<ShaderAssetStage>
{
    constexpr std::array<std::pair<std::string_view, ShaderAssetStage>, 14> STAGES{{
        {".vert", ShaderAssetStage::VERTEX},
        {".tesc", ShaderAssetStage::TESSELLATION_CONTROL},
        {".tese", ShaderAssetStage::TESSELLATION_EVALUATION},
        {".geom", ShaderAssetStage::GEOMETRY},
        {".frag", ShaderAssetStage::FRAGMENT},
        {".comp", ShaderAssetStage::COMPUTE},
        {".task", ShaderAssetStage::TASK},
        {".mesh", ShaderAssetStage::MESH},
        {".rgen", ShaderAssetStage::RAY_GENERATION},
        {".rahit", ShaderAssetStage::ANY_HIT},
        {".rchit", ShaderAssetStage::CLOSEST_HIT},
        {".rmiss", ShaderAssetStage::MISS},
        {".rint", ShaderAssetStage::INTERSECTION},
        {".rcall", ShaderAssetStage::CALLABLE},
    }};
    for (const auto& [name, stage] : STAGES)
    {
        if (name == extension)
        {
            return stage;
        }
    }
    return std::nullopt;
}

/// What one compilation gathers (the callbacks' context).
struct Gathered
{
    const ImportContext* context = nullptr;
    std::string source_path{};
    std::deque<std::pair<std::string, std::string>> includes{}; // resolved path, contents: alive (and in place) until the end
    std::vector<std::string> included_files{};
    ImportError include_error{};
    ImportedShader imported{};
    std::string log{};

    static auto include(void* self_pointer,
                        const char* requested,
                        const char* includer,
                        int /*local*/,
                        GfxIncludedFile* file) -> int
    {
        // Read through the FileSource, next to the including file (the main source for the first level); kept.
        auto& self = *static_cast<Gathered*>(self_pointer);
        if (self.context->files == nullptr)
        {
            self.include_error = ImportError{.code = ImportErrorCode::INPUT_OUTPUT, .message = std::format("'{}' is included, but no files may be read", requested),
                                             .path = self.source_path};
            return 0;
        }
        if (self.includes.size() >= self.context->limits.maximum_nesting * 16U)
        {
            self.include_error = ImportError{.code = ImportErrorCode::LIMIT_EXCEEDED, .message = "too many included files", .path = self.source_path};
            return 0;
        }
        const std::string_view including = includer[0] != '\0' ? std::string_view{includer} : std::string_view{self.source_path};
        auto read = self.context->files->read(requested, including, self.context->limits);
        if (!read)
        {
            self.include_error = std::move(read.error());
            return 0;
        }
        std::string text(read->second.size(), '\0');
        std::ranges::transform(read->second, text.begin(), [](std::byte byte) { return static_cast<char>(byte); });
        if (std::ranges::find(self.included_files, read->first) == self.included_files.end())
        {
            self.included_files.push_back(read->first);
        }
        self.includes.emplace_back(std::move(read->first), std::move(text));
        const auto& [path, contents] = self.includes.back();
        *file = GfxIncludedFile{.name = path.c_str(), .name_length = path.size(), .text = contents.c_str(), .text_length = contents.size()};
        return 1;
    }

    static void spirv(void* self_pointer,
                      const unsigned int* words,
                      unsigned long long count)
    {
        auto& self = *static_cast<Gathered*>(self_pointer);
        self.imported.shader.spirv.assign(words, words + count);
    }

    static void log_text(void* self_pointer,
                         const char* text,
                         unsigned long long length)
    {
        static_cast<Gathered*>(self_pointer)->log.append(text, static_cast<std::size_t>(length));
    }

    static void binding(void* self_pointer,
                        unsigned set,
                        unsigned binding_index,
                        int kind,
                        unsigned count,
                        const char* name)
    {
        static_cast<Gathered*>(self_pointer)
            ->imported.shader.bindings.push_back(ShaderBinding{.set = set, .binding = binding_index, .kind = static_cast<ShaderBindingKind>(kind), .count = count, .name = name});
    }

    static void constant(void* self_pointer,
                         unsigned id,
                         int kind,
                         unsigned default_value,
                         const char* name)
    {
        static_cast<Gathered*>(self_pointer)
            ->imported.shader.constants.push_back(ShaderConstant{.id = id, .kind = static_cast<ShaderConstantKind>(kind), .default_value = default_value, .name = name});
    }

    static void push_constants(void* self_pointer,
                               unsigned bytes)
    {
        static_cast<Gathered*>(self_pointer)->imported.shader.push_constant_bytes = bytes;
    }

    static void workgroup(void* self_pointer,
                          unsigned x,
                          unsigned y,
                          unsigned z)
    {
        static_cast<Gathered*>(self_pointer)->imported.shader.workgroup_size = {x, y, z};
    }
};

/// Compiles GLSL and HLSL through glslang; reflects through SPIRV-Cross.
class GlslangImporter final : public ShaderImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return INFORMATION;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const ShaderImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedShader, ImportError> override
    {
        try
        {
            return compile(source, settings, context);
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the shader", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the shader could not be imported", source.path);
        }
    }

private:
    [[nodiscard]] static auto compile(const ByteSource& source,
                                      const ShaderImportSettings& settings,
                                      const ImportContext& context) -> std::expected<ImportedShader, ImportError>
    {
        // Its stage and language; its definitions as #define lines.
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
        }
        if (source.bytes.size() > context.limits.maximum_bytes)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "the source is larger than the limit", source.path);
        }
        const std::string extension = path_extension(source.path);
        const std::optional<ShaderAssetStage> stage = settings.stage ? settings.stage : stage_of_extension(extension);
        if (!stage)
        {
            return import_failure(ImportErrorCode::UNSUPPORTED, "the shader's stage is neither given nor named by its extension", source.path);
        }
        const bool hlsl = settings.language == ShaderSourceLanguage::HLSL || extension == ".hlsl";
        if (!hlsl && settings.entry_point != "main")
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("GLSL entry points are always 'main', not '{}'", settings.entry_point), source.path);
        }
        std::string preamble;
        for (const ShaderDefinition& definition : settings.definitions)
        {
            preamble += std::format("#define {} {}\n", definition.name, definition.value);
        }

        // Compiled and reflected through the callbacks.
        Gathered gathered{.context = &context, .source_path = source.path};
        const GfxShaderCompilation compilation{
            .source = reinterpret_cast<const char*>(source.bytes.data()),
            .source_length = source.bytes.size(),
            .source_name = source.path.c_str(),
            .stage = static_cast<int>(std::to_underlying(*stage)),
            .hlsl = hlsl ? 1 : 0,
            .entry_point = settings.entry_point.c_str(),
            .preamble = preamble.c_str(),
            .debug_information = settings.debug_information ? 1 : 0,
            .include = &Gathered::include,
            .include_context = &gathered,
        };
        const GfxShaderOutput output{.context = &gathered,
                                     .spirv = &Gathered::spirv,
                                     .log = &Gathered::log_text,
                                     .binding = &Gathered::binding,
                                     .constant = &Gathered::constant,
                                     .push_constants = &Gathered::push_constants,
                                     .workgroup = &Gathered::workgroup};
        const int result = gfx_compile_and_reflect_shader(&compilation, &output);
        if (gathered.include_error)
        {
            return std::unexpected(std::move(gathered.include_error));
        }
        if (result == 1)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("the shader does not compile:\n{}", gathered.log), source.path);
        }
        if (result != 0)
        {
            return import_failure(ImportErrorCode::INTERNAL, result == 2 ? "SPIRV-Cross could not reflect the SPIR-V" : "glslang could not be initialized", source.path);
        }

        // Sorted interface, the stage and entry point, the files it depends on.
        ImportedShader imported = std::move(gathered.imported);
        imported.shader.stage = *stage;
        imported.shader.entry_point = hlsl ? settings.entry_point : "main";
        std::ranges::sort(imported.shader.bindings, {}, [](const ShaderBinding& binding) { return std::pair{binding.set, binding.binding}; });
        std::ranges::sort(imported.shader.constants, {}, &ShaderConstant::id);
        if (*stage != ShaderAssetStage::COMPUTE && *stage != ShaderAssetStage::TASK && *stage != ShaderAssetStage::MESH)
        {
            imported.shader.workgroup_size = {};
        }
        imported.included_files = std::move(gathered.included_files);
        if (!gathered.log.empty())
        {
            context.warn(std::format("'{}': {}", source.path, gathered.log));
        }
        return imported;
    }
};

} // namespace

auto
make_glslang_importer() -> std::unique_ptr<ShaderImporter>
{
    return std::make_unique<GlslangImporter>();
}

} // namespace gfx::assets
