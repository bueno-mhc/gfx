/// @file gpu_common.cppm
/// @brief What the GPU libraries of physics share (the GPU XPBD backend, gfx::water): growable device arrays and mapped host
///        buffers read through the bindless table, compute passes with their barriers and GPU timing, compute pipelines shared by
///        everything a device runs, and the table of collision shapes the passes read (GpuShapeTable). Not for applications: its
///        names follow what those libraries need. Its GLSL counterparts are shaders/gpu_common.glsl and shaders/shape_table.glsl.
export module gfx.physics.gpu_common;

import std;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.profiler;
import gfx.profiler.graphics;
import gfx.physics.enums;
import gfx.physics.shapes;

export namespace gfx::physics::gpu_common
{

/// Four floats: a vec4 of the shaders (std430).
using GpuVector = std::array<float, 4>;

// ===================================================================================================== buffers

/// A device-local array of fixed-size elements, read and written by the passes through its bindless index, grown by
/// powers of two (the old contents copied into the new buffer by the step that grows it).
class GpuArray
{
public:
    /// @param usage What the buffer is used for beyond storage and copies (INDIRECT for dispatch arguments).
    GpuArray(std::string_view name,
             std::uint32_t element_size,
             BufferUsage usage = BufferUsage::NONE);

    /// Makes room for @p count elements: a larger buffer, the first @p kept elements of the old one copied into it by
    /// @p recorder, the old buffer moved into @p retired (the copy reads it: it lives until the step completes).
    /// @return Whether it grew.
    auto reserve(Device& device,
                 ComputeRecorder& recorder,
                 std::uint32_t count,
                 std::uint32_t kept,
                 std::vector<std::unique_ptr<Buffer>>& retired) -> bool;

    [[nodiscard]] auto buffer() const noexcept -> const Buffer&;
    [[nodiscard]] auto index() const noexcept -> std::uint32_t;
    [[nodiscard]] auto capacity() const noexcept -> std::uint32_t;
    [[nodiscard]] auto element_size() const noexcept -> std::uint32_t;

private:
    std::string m_name{};
    std::uint32_t m_element_size = 0;
    BufferUsage m_usage = BufferUsage::NONE;
    std::uint32_t m_capacity = 0;
    std::unique_ptr<Buffer> m_buffer{};
};

/// A persistently mapped buffer the CPU writes (HOST_UPLOAD, read by the shaders) or reads (HOST_READBACK, written by
/// copies), grown by powers of two between steps.
class HostBuffer
{
public:
    HostBuffer(std::string_view name,
               MemoryLocation location,
               BufferUsage usage);

    /// Makes room for @p size bytes (contents lost when it grows; the old buffer moved into @p retired).
    void reserve(Device& device,
                 std::uint64_t size,
                 std::vector<std::unique_ptr<Buffer>>& retired);

    [[nodiscard]] auto buffer() noexcept -> Buffer&;
    [[nodiscard]] auto index() const noexcept -> std::uint32_t;
    [[nodiscard]] auto bytes() noexcept -> std::span<std::byte>;

private:
    std::string m_name{};
    MemoryLocation m_location = MemoryLocation::HOST_UPLOAD;
    BufferUsage m_usage = BufferUsage::NONE;
    std::unique_ptr<Buffer> m_buffer{};
};

// ===================================================================================================== GPU timing

/// Closes a pass's GPU scope (PassTimer::scope()) when destroyed.
class PassScope
{
public:
    PassScope(profiler::GpuTimer* timer,
              ComputeRecorder& recorder,
              profiler::GpuScopeToken token) noexcept
        : m_timer{timer}
        , m_recorder{&recorder}
        , m_token{token}
    {
    }

    ~PassScope()
    {
        if (m_timer != nullptr)
        {
            m_timer->end_scope(*m_recorder, m_token);
        }
    }

    PassScope(const PassScope&) = delete;
    PassScope(PassScope&&) = delete;
    auto operator=(const PassScope&) -> PassScope& = delete;
    auto operator=(PassScope&&) -> PassScope& = delete;

private:
    profiler::GpuTimer* m_timer;
    ComputeRecorder* m_recorder;
    profiler::GpuScopeToken m_token;
};

/// What the passes of a component are timed through (the provider of PROFILE_GPU_SCOPE): the step's GpuTimer (each scope
/// timed while a profiler records the GPU category with the timer added), or nothing (a component used alone).
class PassTimer
{
public:
    void set(profiler::GpuTimer* timer) noexcept
    {
        m_timer = timer;
    }

    [[nodiscard]] auto timer() const noexcept -> profiler::GpuTimer*
    {
        return m_timer;
    }

    /// Opens a GPU scope of @p site in @p recorder's commands, closed when the returned object is destroyed.
    [[nodiscard]] auto scope(ComputeRecorder& recorder,
                             const profiler::ProfileSite& site) const -> PassScope
    {
        if (m_timer == nullptr)
        {
            return PassScope{nullptr, recorder, {}};
        }
        return PassScope{m_timer, recorder, m_timer->begin_scope(recorder, site)};
    }

private:
    profiler::GpuTimer* m_timer = nullptr;
};

// ===================================================================================================== pipelines

/// A specialization constant of a shader: its id, its value (a float's bits).
using SpecializationValue = std::pair<std::uint32_t, std::uint32_t>;

/// The constants of the shared includes: the invalid bindless index (gpu_common.glsl), the kinds of shapes (shape_table.glsl).
inline constexpr std::array<SpecializationValue, 10> SHARED_CONSTANTS{{
    {6, INVALID_BINDLESS_INDEX},
    {16, std::to_underlying(ShapeKind::SPHERE)},
    {17, std::to_underlying(ShapeKind::CAPSULE)},
    {18, std::to_underlying(ShapeKind::CYLINDER)},
    {19, std::to_underlying(ShapeKind::CONE)},
    {20, std::to_underlying(ShapeKind::BOX)},
    {21, std::to_underlying(ShapeKind::CONVEX_HULL)},
    {39, std::to_underlying(ShapeKind::TRIANGLE_MESH)},
    {40, std::to_underlying(ShapeKind::HEIGHT_FIELD)},
    {41, std::to_underlying(ShapeKind::COMPOUND)},
}};

/// The shared constants, then a library's @p own (ids the shared includes do not use).
template<std::size_t COUNT>
[[nodiscard]] constexpr auto
with_shared_constants(const std::array<SpecializationValue, COUNT>& own) noexcept -> std::array<SpecializationValue, SHARED_CONSTANTS.size() + COUNT>
{
    std::array<SpecializationValue, SHARED_CONSTANTS.size() + COUNT> all{};
    std::ranges::copy(own, std::ranges::copy(SHARED_CONSTANTS, all.begin()).out);
    return all;
}

/// A compute pipeline of @p description's shader with those of @p constants it declares (the module kept in @p modules: it
/// lives as long as the pipeline) — or, while a PipelineLibraryScope of @p device's library is open on this thread, the
/// library's (made once per device, @p modules untouched).
[[nodiscard]] auto make_pipeline(Device& device,
                                 const ShaderModuleDescription& description,
                                 std::span<const SpecializationValue> constants,
                                 std::vector<std::unique_ptr<ShaderModule>>& modules) -> std::shared_ptr<ComputePipeline>;

/// @brief What the GPU worlds of a device share with SHARED_PIPELINES (shared_pipeline_statistics()).
struct SharedPipelineStatistics
{
    std::uint32_t worlds = 0;       ///< Worlds holding the device's pipelines (0: none, the rest is zero too).
    std::uint32_t pipelines = 0;    ///< Compute pipelines made.
    bool cache_file_loaded = false; ///< The cache file was read and its driver accepted it.
    std::uint32_t cache_writes = 0; ///< Times the cache file was written (after pipelines were made).
};

/// The compute pipelines of a device and their shader modules, shared by the GPU worlds made on it with SHARED_PIPELINES and the waters stepped on it
/// (each pipeline made at its first request, through a pipeline cache read from and written to a file when one is named).
/// Kept while one of them holds it; thread-safe.
class GpuPipelineLibrary
{
public:
    /// The library of @p device: the one a holder on the device has, else a new one (its cache read from
    /// @p cache_path when given and readable: a file another driver wrote leaves the cache empty).
    [[nodiscard]] static auto of(Device& device,
                                 const std::filesystem::path& cache_path) -> std::shared_ptr<GpuPipelineLibrary>;

    /// What the library of @p device holds now (zeros when there is none).
    [[nodiscard]] static auto statistics(const Device& device) -> SharedPipelineStatistics;

    GpuPipelineLibrary(Device& device,
                       std::filesystem::path cache_path);

    /// Writes the cache file (save()), then releases the pipelines (the device's deleter frees what the GPU may use).
    ~GpuPipelineLibrary();

    GpuPipelineLibrary(const GpuPipelineLibrary&) = delete;
    auto operator=(const GpuPipelineLibrary&) -> GpuPipelineLibrary& = delete;

    [[nodiscard]] auto device() const noexcept -> const Device&
    {
        return m_device;
    }

    /// The pipeline of @p description's shader, with those of @p constants it declares (made at the first request).
    [[nodiscard]] auto pipeline(const ShaderModuleDescription& description,
                                std::span<const SpecializationValue> constants) -> std::shared_ptr<ComputePipeline>;

    /// Writes the cache to its file when pipelines were made since it was read or written (a failure is ignored: the
    /// file only saves time).
    void save() noexcept;

private:
    /// A pipeline made, by its shader's description (the generated description objects live as long as the program).
    struct Made
    {
        const ShaderModuleDescription* description = nullptr;
        std::shared_ptr<ComputePipeline> pipeline{};
    };

    Device& m_device;
    std::filesystem::path m_cache_path{};
    std::unique_ptr<PipelineCache> m_cache{};
    bool m_cache_file_loaded = false;
    std::mutex m_mutex{};
    std::vector<std::unique_ptr<ShaderModule>> m_modules{};
    std::vector<Made> m_made{};
    bool m_unsaved = false;
    std::uint32_t m_cache_writes = 0;
};

/// While it lives (or until end()), make_pipeline() on this thread takes the pipelines of @p library's device from it
/// (null: makes them, as without a library). Scopes nest: end() restores the enclosing one.
class PipelineLibraryScope
{
public:
    explicit PipelineLibraryScope(GpuPipelineLibrary* library) noexcept;
    ~PipelineLibraryScope();

    PipelineLibraryScope(const PipelineLibraryScope&) = delete;
    auto operator=(const PipelineLibraryScope&) -> PipelineLibraryScope& = delete;

    /// Closes it (once).
    void end() noexcept;

private:
    GpuPipelineLibrary* m_enclosing = nullptr;
    bool m_open = false;
};

/// The library make_pipeline() takes the pipelines of @p device from on this thread (PipelineLibraryScope), or null.
[[nodiscard]] auto current_pipeline_library(const Device& device) noexcept -> GpuPipelineLibrary*;

// ===================================================================================================== barriers

/// The barrier between two passes of the step: every shader write before is visible to every shader read and write after.
inline constexpr GlobalMemoryBarrier COMPUTE_TO_COMPUTE{.source_stages = PipelineStage::COMPUTE_SHADER,
                                                         .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                                         .destination_stages = PipelineStage::COMPUTE_SHADER,
                                                         .destination_access = MemoryAccess::SHADER_STORAGE_READ | MemoryAccess::SHADER_STORAGE_WRITE};

/// The step's first barrier: whatever earlier submissions and this step's copies and fills wrote, before its passes.
inline constexpr GlobalMemoryBarrier BEFORE_PASSES{.source_stages = PipelineStage::ALL_COMMANDS,
                                                    .source_access = MemoryAccess::TRANSFER_WRITE | MemoryAccess::SHADER_STORAGE_WRITE,
                                                    .destination_stages = PipelineStage::COMPUTE_SHADER | PipelineStage::TRANSFER,
                                                    .destination_access = MemoryAccess::SHADER_STORAGE_READ | MemoryAccess::SHADER_STORAGE_WRITE |
                                                                          MemoryAccess::TRANSFER_READ | MemoryAccess::TRANSFER_WRITE};

/// The copies and fills of arrays that grew (GpuArray::reserve()), before other copies and fills write the same arrays
/// (the step's cleared forces, the colliders' upload): transfers write in no particular order without it.
inline constexpr GlobalMemoryBarrier TRANSFER_TO_TRANSFER{.source_stages = PipelineStage::TRANSFER,
                                                           .source_access = MemoryAccess::TRANSFER_WRITE,
                                                           .destination_stages = PipelineStage::TRANSFER,
                                                           .destination_access = MemoryAccess::TRANSFER_READ | MemoryAccess::TRANSFER_WRITE};

/// The passes' writes, before the copies into the readback buffer and the fills that clear this step's forces.
inline constexpr GlobalMemoryBarrier COMPUTE_TO_TRANSFER{.source_stages = PipelineStage::COMPUTE_SHADER,
                                                          .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                                          .destination_stages = PipelineStage::TRANSFER,
                                                          .destination_access = MemoryAccess::TRANSFER_READ | MemoryAccess::TRANSFER_WRITE};

/// The copies into the readback buffer, before the CPU reads it.
inline constexpr GlobalMemoryBarrier TRANSFER_TO_HOST{.source_stages = PipelineStage::TRANSFER,
                                                       .source_access = MemoryAccess::TRANSFER_WRITE,
                                                       .destination_stages = PipelineStage::HOST,
                                                       .destination_access = MemoryAccess::HOST_READ};

/// A pass's writes, before indirect dispatches read their arguments (and later compute passes everything).
inline constexpr GlobalMemoryBarrier COMPUTE_TO_INDIRECT{.source_stages = PipelineStage::COMPUTE_SHADER,
                                                          .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                                          .destination_stages = PipelineStage::DRAW_INDIRECT | PipelineStage::COMPUTE_SHADER,
                                                          .destination_access = MemoryAccess::INDIRECT_COMMAND_READ | MemoryAccess::SHADER_STORAGE_READ |
                                                                                MemoryAccess::SHADER_STORAGE_WRITE};

/// Records a pass: its pipeline, its push constants, @p workgroup_count workgroups, then the barrier to the next pass.
template<class Push>
void
record_pass(ComputeRecorder& recorder,
            const ComputePipeline& pipeline,
            const Push& push,
            std::uint32_t workgroup_count,
            const GlobalMemoryBarrier& barrier = COMPUTE_TO_COMPUTE)
{
    recorder.bind_pipeline(pipeline.handle());
    recorder.push_constants(push);
    recorder.dispatch(workgroup_count);
    recorder.barrier({.memory_barriers = std::span{&barrier, 1}});
}

// ===================================================================================================== the shape table

/// Collision shapes where compute passes read them (shape_table.glsl): convex shapes, hulls with their faces, triangle meshes
/// and height fields with their active edges and static hierarchies, compounds with their children. Shapes are added on the CPU,
/// the whole table is uploaded when some were (they are few), and a table buffer names its arrays: the passes get its index.
class GpuShapeTable
{
public:
    /// @param device The device (it outlives the table).
    /// @param name   Names its GPU objects.
    GpuShapeTable(Device& device,
                  std::string_view name);
    ~GpuShapeTable();

    GpuShapeTable(const GpuShapeTable&) = delete;
    auto operator=(const GpuShapeTable&) -> GpuShapeTable& = delete;

    /// Adds @p shape (a copy; each child of a compound is added too, one shared by several once).
    /// @return Its index.
    auto add(const Shape& shape) -> std::uint32_t;

    /// The index of child @p child of the compound @p compound (an index add() returned for it, or this).
    [[nodiscard]] auto child(std::uint32_t compound,
                             std::uint32_t child) const noexcept -> std::uint32_t;

    /// Shapes in the table (a compound's children count).
    [[nodiscard]] auto count() const noexcept -> std::uint32_t;

    /// Records the upload of the table when shapes were added since the last (before the commands that read it).
    void upload(ComputeRecorder& recorder,
                const PassTimer& passes);

    /// Whether the table on the GPU holds every shape added.
    [[nodiscard]] auto uploaded() const noexcept -> bool;

    /// The table's bindless index (load_tables() of shape_table.glsl; the same whatever is added).
    [[nodiscard]] auto index() const noexcept -> std::uint32_t;

    /// Records a copy of @p shape's record over the one of index @p index (a shape an application's query brings) — a sphere,
    /// capsule, cylinder, cone or box, whose records need nothing else of the table — through @p staging (its mapped bytes
    /// @p mapped, record_bytes() at @p offset written here).
    /// @return Whether @p shape is such a shape (nothing recorded otherwise).
    auto write_primitive(ComputeRecorder& recorder,
                         std::uint32_t index,
                         const Shape& shape,
                         const Buffer& staging,
                         std::span<std::byte> mapped,
                         std::uint64_t offset) -> bool;

    /// Bytes of a shape's record.
    [[nodiscard]] static auto record_bytes() noexcept -> std::uint32_t;

private:
    struct State;
    std::unique_ptr<State> m_state{};
};

} // namespace gfx::physics::gpu_common
