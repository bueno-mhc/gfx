// glslang (GLSL and HLSL to SPIR-V 1.6 for Vulkan 1.3) and SPIRV-Cross (the interface of the entry point) for the shader
// importer. Includes are resolved by the caller's function; every result goes out through the caller's callbacks.
#include "shader_compiler.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <spirv_cross/spirv_cross_c.h>

namespace
{

/// glslang's stage of ShaderAssetStage @p stage (its declaration order).
auto
glslang_stage_of(int stage) noexcept -> glslang_stage_t
{
    constexpr glslang_stage_t STAGES[] = {GLSLANG_STAGE_VERTEX,     GLSLANG_STAGE_TESSCONTROL, GLSLANG_STAGE_TESSEVALUATION, GLSLANG_STAGE_GEOMETRY,
                                          GLSLANG_STAGE_FRAGMENT,   GLSLANG_STAGE_COMPUTE,     GLSLANG_STAGE_TASK,           GLSLANG_STAGE_MESH,
                                          GLSLANG_STAGE_RAYGEN,     GLSLANG_STAGE_ANYHIT,      GLSLANG_STAGE_CLOSESTHIT,     GLSLANG_STAGE_MISS,
                                          GLSLANG_STAGE_INTERSECT,  GLSLANG_STAGE_CALLABLE};
    return stage >= 0 && stage < static_cast<int>(std::size(STAGES)) ? STAGES[stage] : GLSLANG_STAGE_COUNT;
}

/// An include result handed to glslang (freed through the callbacks).
struct Included
{
    glsl_include_result_t result{};
};

/// Forwards glslang's include requests to the caller.
struct Includer
{
    const GfxShaderCompilation* compilation = nullptr;

    static auto include(void* context,
                        const char* header,
                        const char* includer,
                        int local) -> glsl_include_result_t*
    {
        const auto& self = *static_cast<Includer*>(context);
        GfxIncludedFile file{};
        if (self.compilation->include == nullptr
            || self.compilation->include(self.compilation->include_context, header, includer != nullptr ? includer : "", local, &file) == 0)
        {
            return nullptr;
        }
        auto* included = new Included{};
        included->result = {.header_name = file.name, .header_data = file.text, .header_length = static_cast<std::size_t>(file.text_length)};
        return &included->result;
    }

    static auto include_local(void* context,
                              const char* header,
                              const char* includer,
                              std::size_t /*depth*/) -> glsl_include_result_t*
    {
        return include(context, header, includer, 1);
    }

    static auto include_system(void* context,
                               const char* header,
                               const char* includer,
                               std::size_t /*depth*/) -> glsl_include_result_t*
    {
        return include(context, header, includer, 0);
    }

    static auto free_result(void* /*context*/,
                            glsl_include_result_t* result) -> int
    {
        delete reinterpret_cast<Included*>(result);
        return 0;
    }
};

void
send_log(const GfxShaderOutput* output,
         const char* first,
         const char* second)
{
    std::string text;
    text += first != nullptr ? first : "";
    text += second != nullptr ? second : "";
    if (!text.empty())
    {
        output->log(output->context, text.c_str(), text.size());
    }
}

/// Elements of an array type (product of its literal dimensions; 0 for a runtime-sized array).
auto
element_count(spvc_compiler compiler,
              spvc_type type) -> unsigned
{
    unsigned count = 1;
    for (unsigned dimension = 0; dimension < spvc_type_get_num_array_dimensions(type); ++dimension)
    {
        unsigned size = spvc_type_get_array_dimension(type, dimension);
        if (!spvc_type_array_dimension_is_literal(type, dimension))
        {
            size = spvc_constant_get_scalar_u32(spvc_compiler_get_constant_handle(compiler, size), 0, 0);
        }
        if (size == 0)
        {
            return 0;
        }
        count *= size;
    }
    return count;
}

/// Sends the interface of @p spirv's entry point: 0 on success.
auto
reflect(const std::vector<std::uint32_t>& spirv,
        const GfxShaderOutput* output) -> int
{
    spvc_context context = nullptr;
    if (spvc_context_create(&context) != SPVC_SUCCESS)
    {
        return 2;
    }
    struct Release
    {
        spvc_context context;
        ~Release()
        {
            spvc_context_destroy(context);
        }
    } release{context};
    spvc_parsed_ir ir = nullptr;
    spvc_compiler compiler = nullptr;
    if (spvc_context_parse_spirv(context, spirv.data(), spirv.size(), &ir) != SPVC_SUCCESS
        || spvc_context_create_compiler(context, SPVC_BACKEND_NONE, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &compiler) != SPVC_SUCCESS)
    {
        send_log(output, spvc_context_get_last_error_string(context), nullptr);
        return 2;
    }

    // Descriptor bindings of the active variables.
    spvc_set active = nullptr;
    spvc_resources resources = nullptr;
    if (spvc_compiler_get_active_interface_variables(compiler, &active) != SPVC_SUCCESS
        || spvc_compiler_create_shader_resources_for_active_variables(compiler, &resources, active) != SPVC_SUCCESS)
    {
        return 2;
    }
    const auto resource_list = [&](spvc_resource_type type) -> std::pair<const spvc_reflected_resource*, std::size_t>
    {
        const spvc_reflected_resource* list = nullptr;
        std::size_t count = 0;
        spvc_resources_get_resource_list_for_type(resources, type, &list, &count);
        return {list, count};
    };
    struct Kind
    {
        spvc_resource_type type;
        int kind;
        int texel_buffer_kind;
    };
    // ShaderBindingKind: UNIFORM_BUFFER 0, STORAGE_BUFFER 1, SAMPLED_IMAGE 2, COMBINED_IMAGE_SAMPLER 3, STORAGE_IMAGE 4,
    // SAMPLER 5, UNIFORM_TEXEL_BUFFER 6, STORAGE_TEXEL_BUFFER 7, INPUT_ATTACHMENT 8, ACCELERATION_STRUCTURE 9.
    constexpr Kind KINDS[] = {
        {SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, 0, 0},        {SPVC_RESOURCE_TYPE_STORAGE_BUFFER, 1, 1}, {SPVC_RESOURCE_TYPE_SEPARATE_IMAGE, 2, 6},
        {SPVC_RESOURCE_TYPE_SAMPLED_IMAGE, 3, 6},         {SPVC_RESOURCE_TYPE_STORAGE_IMAGE, 4, 7},  {SPVC_RESOURCE_TYPE_SEPARATE_SAMPLERS, 5, 5},
        {SPVC_RESOURCE_TYPE_SUBPASS_INPUT, 8, 8},         {SPVC_RESOURCE_TYPE_ACCELERATION_STRUCTURE, 9, 9},
    };
    for (const Kind& kind : KINDS)
    {
        const auto [list, count] = resource_list(kind.type);
        for (std::size_t index = 0; index < count; ++index)
        {
            const spvc_reflected_resource& resource = list[index];
            const spvc_type type = spvc_compiler_get_type_handle(compiler, resource.type_id);
            const spvc_type base = spvc_compiler_get_type_handle(compiler, resource.base_type_id);
            const bool texel_buffer = (kind.type == SPVC_RESOURCE_TYPE_SEPARATE_IMAGE || kind.type == SPVC_RESOURCE_TYPE_SAMPLED_IMAGE
                                       || kind.type == SPVC_RESOURCE_TYPE_STORAGE_IMAGE)
                                      && spvc_type_get_image_dimension(base) == SpvDimBuffer;
            // The variable's name (a buffer block's instance), else the resource's (the block's type).
            const char* variable = spvc_compiler_get_name(compiler, resource.id);
            const char* name = variable != nullptr && variable[0] != '\0' ? variable : (resource.name != nullptr ? resource.name : "");
            output->binding(output->context, spvc_compiler_get_decoration(compiler, resource.id, SpvDecorationDescriptorSet),
                            spvc_compiler_get_decoration(compiler, resource.id, SpvDecorationBinding), texel_buffer ? kind.texel_buffer_kind : kind.kind,
                            element_count(compiler, type), name);
        }
    }

    // Push constants: the bytes up to the end of the last member used.
    const auto [push_list, push_count] = resource_list(SPVC_RESOURCE_TYPE_PUSH_CONSTANT);
    unsigned push_bytes = 0;
    for (std::size_t index = 0; index < push_count; ++index)
    {
        const spvc_buffer_range* ranges = nullptr;
        std::size_t range_count = 0;
        spvc_compiler_get_active_buffer_ranges(compiler, push_list[index].id, &ranges, &range_count);
        for (std::size_t range = 0; range < range_count; ++range)
        {
            push_bytes = std::max(push_bytes, static_cast<unsigned>(ranges[range].offset + ranges[range].range));
        }
    }
    output->push_constants(output->context, push_bytes);

    // Specialization constants.
    const spvc_specialization_constant* constants = nullptr;
    std::size_t constant_count = 0;
    spvc_compiler_get_specialization_constants(compiler, &constants, &constant_count);
    for (std::size_t index = 0; index < constant_count; ++index)
    {
        const spvc_constant constant = spvc_compiler_get_constant_handle(compiler, constants[index].id);
        const spvc_type type = spvc_compiler_get_type_handle(compiler, spvc_constant_get_type(constant));
        // ShaderConstantKind: BOOLEAN 0, SIGNED 1, UNSIGNED 2, FLOAT 3.
        int kind = 2;
        switch (spvc_type_get_basetype(type))
        {
            case SPVC_BASETYPE_BOOLEAN: kind = 0; break;
            case SPVC_BASETYPE_INT32: kind = 1; break;
            case SPVC_BASETYPE_FP32: kind = 3; break;
            default: kind = 2; break;
        }
        const char* name = spvc_compiler_get_name(compiler, constants[index].id);
        output->constant(output->context, constants[index].constant_id, kind, spvc_constant_get_scalar_u32(constant, 0, 0), name != nullptr ? name : "");
    }

    // The workgroup size of compute, task and mesh shaders.
    output->workgroup(output->context, spvc_compiler_get_execution_mode_argument_by_index(compiler, SpvExecutionModeLocalSize, 0),
                      spvc_compiler_get_execution_mode_argument_by_index(compiler, SpvExecutionModeLocalSize, 1),
                      spvc_compiler_get_execution_mode_argument_by_index(compiler, SpvExecutionModeLocalSize, 2));
    return 0;
}

} // namespace

auto
gfx_compile_and_reflect_shader(const GfxShaderCompilation* compilation,
                               const GfxShaderOutput* output) noexcept -> int
{
    try
    {
        // glslang once per process; the input with the caller's includes and preamble.
        static const bool initialized = glslang_initialize_process() != 0;
        if (!initialized)
        {
            return 3;
        }
        const glslang_stage_t stage = glslang_stage_of(compilation->stage);
        if (stage == GLSLANG_STAGE_COUNT)
        {
            send_log(output, "unknown shader stage", nullptr);
            return 1;
        }
        const std::string source{compilation->source, static_cast<std::size_t>(compilation->source_length)};
        Includer includer{.compilation = compilation};
        const bool hlsl = compilation->hlsl != 0;
        const glslang_input_t input{
            .language = hlsl ? GLSLANG_SOURCE_HLSL : GLSLANG_SOURCE_GLSL,
            .stage = stage,
            .client = GLSLANG_CLIENT_VULKAN,
            .client_version = GLSLANG_TARGET_VULKAN_1_3,
            .target_language = GLSLANG_TARGET_SPV,
            .target_language_version = GLSLANG_TARGET_SPV_1_6,
            .code = source.c_str(),
            .default_version = hlsl ? 100 : 460,
            .default_profile = GLSLANG_NO_PROFILE,
            .force_default_version_and_profile = 0,
            .forward_compatible = 0,
            .messages = static_cast<glslang_messages_t>(GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT
                                                        | (compilation->debug_information != 0 ? GLSLANG_MSG_DEBUG_INFO_BIT : GLSLANG_MSG_DEFAULT_BIT)
                                                        | (hlsl ? GLSLANG_MSG_READ_HLSL_BIT : GLSLANG_MSG_DEFAULT_BIT)),
            .resource = glslang_default_resource(),
            .callbacks = {.include_system = &Includer::include_system, .include_local = &Includer::include_local, .free_include_result = &Includer::free_result},
            .callbacks_ctx = &includer,
        };
        glslang_shader_t* shader = glslang_shader_create(&input);
        glslang_program_t* program = nullptr;
        struct Release
        {
            glslang_shader_t*& shader;
            glslang_program_t*& program;
            ~Release()
            {
                if (program != nullptr)
                {
                    glslang_program_delete(program);
                }
                glslang_shader_delete(shader);
            }
        } release{shader, program};
        if (compilation->preamble != nullptr && compilation->preamble[0] != '\0')
        {
            glslang_shader_set_preamble(shader, compilation->preamble);
        }
        glslang_shader_set_entry_point(shader, compilation->entry_point);

        // Preprocessing, parsing, linking, SPIR-V (unoptimized GLSL; HLSL legalized by the optimizer).
        if (glslang_shader_preprocess(shader, &input) == 0 || glslang_shader_parse(shader, &input) == 0)
        {
            send_log(output, glslang_shader_get_info_log(shader), glslang_shader_get_info_debug_log(shader));
            return 1;
        }
        program = glslang_program_create();
        glslang_program_add_shader(program, shader);
        if (glslang_program_link(program, static_cast<int>(input.messages)) == 0)
        {
            send_log(output, glslang_program_get_info_log(program), glslang_program_get_info_debug_log(program));
            return 1;
        }
        if (compilation->debug_information != 0)
        {
            glslang_program_set_source_file(program, stage, compilation->source_name);
            glslang_program_add_source_text(program, stage, source.c_str(), source.size());
        }
        glslang_spv_options_t options{
            .generate_debug_info = compilation->debug_information != 0,
            .strip_debug_info = false, // names (OpName) are what reflection reports
            .disable_optimizer = !hlsl,
            .optimize_size = false,
            .disassemble = false,
            .validate = false,
            .emit_nonsemantic_shader_debug_info = false,
            .emit_nonsemantic_shader_debug_source = false,
            .compile_only = false,
            .optimize_allow_expanded_id_bound = false,
        };
        glslang_program_SPIRV_generate_with_options(program, stage, &options);
        std::vector<std::uint32_t> spirv(glslang_program_SPIRV_get_size(program));
        glslang_program_SPIRV_get(program, spirv.data());
        if (spirv.empty())
        {
            send_log(output, glslang_program_SPIRV_get_messages(program), nullptr);
            return 1;
        }
        output->spirv(output->context, spirv.data(), spirv.size());
        return reflect(spirv, output);
    }
    catch (...)
    {
        return 3;
    }
}
