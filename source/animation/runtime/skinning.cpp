// Skins, meshes and CPU skinning. skin_vertices() fixes the order of every operation on positions (morph deltas in list
// order, then each influence's matrix applied as transform_point() does and weighted in influence order), the order the
// GPU's skinning shader follows.
module gfx.animation.runtime;

import std;
import gfx.core.log;
import gfx.core.math;
import gfx.core.types;
import gfx.animation.enums;
import gfx.animation.errors;

namespace gfx::animation
{

namespace
{

/// Stops the program when a precondition of a per-frame function is broken (they cannot throw).
void
require(bool condition,
        std::string_view operation,
        std::string_view problem) noexcept
{
    if (!condition) [[unlikely]]
    {
        log_message(LogSeverity::CRITICAL, "gfx::animation::SAMPLING", "{}: {}", operation, problem);
        std::terminate();
    }
}

/// Whether every element of @p matrix is finite.
auto
is_finite_matrix(const AffineMatrix& matrix) noexcept -> bool
{
    return std::ranges::all_of(matrix.rows, [](const Vector4& row) { return is_finite(row.x) && is_finite(row.y) && is_finite(row.z) && is_finite(row.w); });
}

/// The linear part of @p matrix applied to @p vector, in transform_point()'s order without the translation.
auto
apply_linear(const AffineMatrix& matrix,
             Vector3 vector) noexcept -> Vector3
{
    return transform_vector(matrix, vector);
}

} // namespace

// ================================================================================================= Skins

Skin::Skin(const SkeletonView& skeleton,
           std::string_view name,
           std::span<const SkinJoint> joints)
    : m_name{name.begin(), name.end()}
    , m_skeleton_hash{skeleton.hash()}
{
    std::vector<std::string> problems;
    if (joints.empty() || joints.size() > MAXIMUM_JOINTS)
    {
        problems.push_back(std::format("{} palette entries: a skin has 1 to {}", joints.size(), MAXIMUM_JOINTS));
    }
    for (std::size_t index = 0; index < joints.size(); ++index)
    {
        if (joints[index].joint >= skeleton.joint_count())
        {
            problems.push_back(std::format("entry {}: joint {} is not a joint of skeleton '{}'", index, joints[index].joint, skeleton.name()));
        }
        if (!is_finite_matrix(joints[index].inverse_bind) || std::abs(determinant(joints[index].inverse_bind)) < 1.0e-12F)
        {
            problems.push_back(std::format("entry {}: the inverse bind matrix is not finite or not invertible", index));
        }
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::SAMPLING,
                              .operation = "Skin::Skin",
                              .problems = std::move(problems),
                              .suggestion = "bind joints of the skeleton with invertible matrices"});
    }
    for (const SkinJoint& joint : joints)
    {
        m_joints.push_back(joint.joint);
        m_inverse_bind.push_back(joint.inverse_bind);
    }
}

auto
Skin::view() const noexcept -> SkinView
{
    return SkinView{SkinView::Parts{.name = std::string_view{m_name.data(), m_name.size()},
                                    .skeleton_hash = m_skeleton_hash,
                                    .joints = m_joints,
                                    .inverse_bind = m_inverse_bind}};
}

Skin::operator SkinView() const noexcept
{
    return view();
}

void
skinning_matrices(std::span<const AffineMatrix> model,
                  const SkinView& skin,
                  std::span<AffineMatrix> palette) noexcept
{
    const SkinView::Parts& parts = skin.parts();
    require(palette.size() >= parts.joints.size(), "skinning_matrices", "the palette has fewer entries than the skin");
    for (std::size_t index = 0; index < parts.joints.size(); ++index)
    {
        palette[index] = multiply(model[parts.joints[index]], parts.inverse_bind[index]);
    }
}

// ================================================================================================= Meshes

auto
quantize_weights(std::span<const float> weights,
                 std::span<std::uint16_t> words) noexcept -> bool
{
    // Normalized, rounded, the rounding error given to the largest.
    float sum = 0.0F;
    for (const float weight : weights)
    {
        if (!is_finite(weight) || weight < 0.0F)
        {
            return false;
        }
        sum += weight;
    }
    if (sum <= 0.0F)
    {
        return false;
    }
    std::int32_t total = 0;
    std::size_t largest = 0;
    for (std::size_t index = 0; index < weights.size(); ++index)
    {
        words[index] = static_cast<std::uint16_t>(weights[index] / sum * 65535.0F + 0.5F);
        total += words[index];
        largest = weights[index] > weights[largest] ? index : largest;
    }
    words[largest] = static_cast<std::uint16_t>(words[largest] + (65535 - total));
    return true;
}

SkinnedMesh::SkinnedMesh(const SkinnedMeshDescription& description)
    : m_name{description.name.begin(), description.name.end()}
{
    // Every problem at once.
    const auto vertices = static_cast<std::uint32_t>(description.positions.size());
    const std::uint32_t influences = description.influences;
    std::vector<std::string> problems;
    if (description.name.empty())
    {
        problems.emplace_back("the mesh has no name");
    }
    if (influences != 0 && influences != 4 && influences != 8)
    {
        problems.push_back(std::format("{} influences: a mesh has 0 (static), 4 or 8", influences));
    }
    const auto count_matches = [&](std::size_t count, std::size_t per_vertex, bool optional, std::string_view what) {
        if (!(optional && count == 0) && count != std::size_t{vertices} * per_vertex)
        {
            problems.push_back(std::format("{} {} for {} vertices", count, what, vertices));
        }
    };
    count_matches(description.normals.size(), 1, false, "normals");
    count_matches(description.tangents.size(), 1, true, "tangents");
    count_matches(description.uvs.size(), 1, true, "UVs");
    count_matches(description.joints.size(), influences, influences == 0, "joint indices");
    count_matches(description.weights.size(), influences, influences == 0, "weights");
    if (description.indices.size() % 3 != 0 || std::ranges::any_of(description.indices, [&](std::uint32_t index) { return index >= vertices; }))
    {
        problems.emplace_back("the indices are not whole triangles of the vertices");
    }
    if (std::ranges::any_of(description.joints, [&](std::uint8_t joint) { return joint >= description.palette_size; }))
    {
        problems.push_back(std::format("a joint index is not below the palette size {}", description.palette_size));
    }
    for (std::size_t target = 0; target < description.morph_targets.size(); ++target)
    {
        const MorphTargetDescription& morph = description.morph_targets[target];
        if (morph.positions.size() != vertices || (!morph.normals.empty() && morph.normals.size() != vertices)
            || (!morph.tangents.empty() && morph.tangents.size() != vertices))
        {
            problems.push_back(std::format("morph target {}: its deltas do not match the {} vertices", target, vertices));
        }
    }
    std::vector<std::uint16_t> words(description.weights.size());
    for (std::uint32_t vertex = 0; vertex < vertices && influences != 0 && description.weights.size() == std::size_t{vertices} * influences; ++vertex)
    {
        const std::size_t first = std::size_t{vertex} * influences;
        if (!quantize_weights(description.weights.subspan(first, influences), std::span{words}.subspan(first, influences)))
        {
            problems.push_back(std::format("vertex {}: its weights are negative, not finite or all 0", vertex));
            break;
        }
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::SAMPLING,
                              .operation = "SkinnedMesh::SkinnedMesh",
                              .problems = std::move(problems),
                              .suggestion = "give every stream one entry per vertex (influences per vertex for joints and weights)"});
    }

    // The streams, encoded.
    m_positions.assign(description.positions.begin(), description.positions.end());
    for (std::uint32_t vertex = 0; vertex < vertices; ++vertex)
    {
        m_normals.push_back(encode_direction(description.normals[vertex]));
        const Vector4 tangent = description.tangents.empty() ? Vector4{.x = 1.0F, .w = 1.0F} : description.tangents[vertex];
        m_tangents.push_back(encode_tangent({.x = tangent.x, .y = tangent.y, .z = tangent.z}, tangent.w));
    }
    m_uvs.assign(description.uvs.begin(), description.uvs.end());
    m_joints.assign(description.joints.begin(), description.joints.end());
    m_weights = std::move(words);
    m_indices.assign(description.indices.begin(), description.indices.end());

    // Morph targets as each vertex's list of non-zero deltas, in target order.
    if (!description.morph_targets.empty())
    {
        m_morph_offsets.push_back(0);
        for (std::uint32_t vertex = 0; vertex < vertices; ++vertex)
        {
            for (std::size_t target = 0; target < description.morph_targets.size(); ++target)
            {
                const MorphTargetDescription& morph = description.morph_targets[target];
                const MorphDelta delta{.target = static_cast<std::uint32_t>(target),
                                       .position = morph.positions[vertex],
                                       .normal = morph.normals.empty() ? Vector3{} : morph.normals[vertex],
                                       .tangent = morph.tangents.empty() ? Vector3{} : morph.tangents[vertex]};
                if (delta.position != Vector3{} || delta.normal != Vector3{} || delta.tangent != Vector3{})
                {
                    m_morph_deltas.push_back(delta);
                }
            }
            m_morph_offsets.push_back(static_cast<std::uint32_t>(m_morph_deltas.size()));
        }
    }
    m_scalars = {.vertex_count = vertices,
                 .influences = influences,
                 .palette_size = description.palette_size,
                 .morph_target_count = static_cast<std::uint32_t>(description.morph_targets.size())};
}

auto
SkinnedMesh::view() const noexcept -> SkinnedMeshView
{
    SkinnedMeshView::Parts parts = m_scalars;
    parts.name = std::string_view{m_name.data(), m_name.size()};
    parts.positions = m_positions;
    parts.normals = m_normals;
    parts.tangents = m_tangents;
    parts.uvs = m_uvs;
    parts.joints = m_joints;
    parts.weights = m_weights;
    parts.indices = m_indices;
    parts.morph_offsets = m_morph_offsets;
    parts.morph_deltas = m_morph_deltas;
    return SkinnedMeshView{parts};
}

SkinnedMesh::operator SkinnedMeshView() const noexcept
{
    return view();
}

void
skin_vertices(const SkinnedMeshView& mesh,
              std::span<const AffineMatrix> palette,
              std::span<const float> morph_weights,
              std::uint32_t first,
              std::span<SkinnedVertex> output) noexcept
{
    const SkinnedMeshView::Parts& parts = mesh.parts();
    require(first + output.size() <= parts.vertex_count, "skin_vertices", "the vertices asked for are past the mesh's");
    require(parts.influences == 0 || palette.size() >= parts.palette_size, "skin_vertices", "the palette is smaller than the mesh's skin");
    const bool weighted = !morph_weights.empty() && !parts.morph_offsets.empty();
    require(!weighted || morph_weights.size() >= parts.morph_target_count, "skin_vertices", "fewer morph weights than the mesh's targets");
    // Weights all 0 morph nothing (skipped, as by the GPU's pass: the same bits either way).
    const bool morphing = weighted && std::ranges::any_of(morph_weights.first(parts.morph_target_count), [](float weight) { return weight != 0.0F; });
    constexpr float WEIGHT_SCALE = 1.0F / 65535.0F;
    for (std::size_t item = 0; item < output.size(); ++item)
    {
        const std::uint32_t vertex = first + static_cast<std::uint32_t>(item);

        // Morph deltas first, in list order.
        Vector3 position = parts.positions[vertex];
        Vector3 normal = decode_direction(parts.normals[vertex]);
        const Vector4 tangent_bits = decode_tangent(parts.tangents[vertex]);
        Vector3 tangent{.x = tangent_bits.x, .y = tangent_bits.y, .z = tangent_bits.z};
        if (morphing)
        {
            for (std::uint32_t entry = parts.morph_offsets[vertex]; entry < parts.morph_offsets[vertex + 1]; ++entry)
            {
                const MorphDelta& delta = parts.morph_deltas[entry];
                const float weight = morph_weights[delta.target];
                position = {.x = position.x + delta.position.x * weight, .y = position.y + delta.position.y * weight, .z = position.z + delta.position.z * weight};
                normal = {.x = normal.x + delta.normal.x * weight, .y = normal.y + delta.normal.y * weight, .z = normal.z + delta.normal.z * weight};
                tangent = {.x = tangent.x + delta.tangent.x * weight, .y = tangent.y + delta.tangent.y * weight, .z = tangent.z + delta.tangent.z * weight};
            }
        }

        // Linear blend skinning in influence order (a static mesh keeps its vertices).
        Vector3 skinned_position = position;
        Vector3 skinned_normal = normal;
        Vector3 skinned_tangent = tangent;
        if (parts.influences != 0)
        {
            skinned_position = {};
            skinned_normal = {};
            skinned_tangent = {};
            for (std::uint32_t influence = 0; influence < parts.influences; ++influence)
            {
                const std::size_t slot = std::size_t{vertex} * parts.influences + influence;
                const AffineMatrix& matrix = palette[parts.joints[slot]];
                const float weight = static_cast<float>(parts.weights[slot]) * WEIGHT_SCALE;
                const Vector3 moved = transform_point(matrix, position);
                const Vector3 turned_normal = apply_linear(matrix, normal);
                const Vector3 turned_tangent = apply_linear(matrix, tangent);
                skinned_position = {.x = skinned_position.x + weight * moved.x, .y = skinned_position.y + weight * moved.y,
                                    .z = skinned_position.z + weight * moved.z};
                skinned_normal = {.x = skinned_normal.x + weight * turned_normal.x, .y = skinned_normal.y + weight * turned_normal.y,
                                  .z = skinned_normal.z + weight * turned_normal.z};
                skinned_tangent = {.x = skinned_tangent.x + weight * turned_tangent.x, .y = skinned_tangent.y + weight * turned_tangent.y,
                                   .z = skinned_tangent.z + weight * turned_tangent.z};
            }
        }
        output[item] = {.position = skinned_position,
                        .normal = encode_direction(normalized(skinned_normal)),
                        .tangent = encode_tangent(normalized(skinned_tangent), tangent_bits.w)};
    }
}

} // namespace gfx::animation
