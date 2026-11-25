// The asset compiler (compiler.cppm tells what it does). Library errors (a skeleton, skin, mesh or clip the runtime refuses)
// are caught and returned as ImportErrors naming what was being compiled.
module gfx.animation.import;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation;

namespace gfx::animation
{

namespace
{

/// Floats per key value of a channel's target (morph weights: the channel's components).
auto
value_size(const ImportedChannel& channel) -> std::uint32_t
{
    return channel.components;
}

/// A track being compiled: one joint's (or morph target's) keys.
struct WorkTrack
{
    TrackTarget target = TrackTarget::TRANSLATION;
    std::uint32_t index = 0;
    Interpolation interpolation = Interpolation::LINEAR;
    std::uint32_t components = 3;
    std::vector<float> times{};
    std::vector<float> values{}; ///< components per key (×3 for cubic: in-tangent, value, out-tangent).
};

/// The value of key @p key of @p track (its value part).
auto
key_value(const WorkTrack& track,
          std::size_t key) -> std::span<const float>
{
    const std::size_t stride = track.components * (track.interpolation == Interpolation::CUBIC_SPLINE ? 3U : 1U);
    const std::size_t offset = track.interpolation == Interpolation::CUBIC_SPLINE ? track.components : 0U;
    return std::span<const float>{track.values}.subspan(key * stride + offset, track.components);
}

auto
as_quaternion(std::span<const float> value) -> Quaternion
{
    return {.x = value[0], .y = value[1], .z = value[2], .w = value[3]};
}

/// The angle between two rotations (radians).
auto
angle_between(const Quaternion& first,
              const Quaternion& second) -> float
{
    return 2.0F * std::acos(std::min(1.0F, std::abs(dot(first, second))));
}

/// Inserts rotation keys (spherically interpolated) where two keys are more than @p step apart, so that the runtime's
/// normalized linear interpolation follows the source's spherical one.
void
insert_rotation_keys(WorkTrack& track,
                     float step)
{
    if (track.target != TrackTarget::ROTATION || track.interpolation != Interpolation::LINEAR || track.times.size() < 2)
    {
        return;
    }
    std::vector<float> times;
    std::vector<float> values;
    for (std::size_t key = 0; key + 1 < track.times.size(); ++key)
    {
        const Quaternion first = as_quaternion(key_value(track, key));
        Quaternion second = as_quaternion(key_value(track, key + 1));
        if (dot(first, second) < 0.0F)
        {
            second = {.x = -second.x, .y = -second.y, .z = -second.z, .w = -second.w};
        }
        const auto segments = std::max(1, static_cast<int>(std::ceil(angle_between(first, second) / step)));
        for (int segment = 0; segment < segments; ++segment)
        {
            const float fraction = static_cast<float>(segment) / static_cast<float>(segments);
            const Quaternion value = segment == 0 ? first : interpolate(first, second, fraction);
            times.push_back(track.times[key] + (track.times[key + 1] - track.times[key]) * fraction);
            values.insert(values.end(), {value.x, value.y, value.z, value.w});
        }
    }
    const std::span<const float> last = key_value(track, track.times.size() - 1);
    times.push_back(track.times.back());
    values.insert(values.end(), last.begin(), last.end());
    track.times = std::move(times);
    track.values = std::move(values);
}

/// The error of key @p middle against the interpolation of keys @p first and @p last at its time, as the distance it moves
/// a point @p reach from the joint (rotations, scales) or its own distance (translations, weights).
auto
reduction_error(const WorkTrack& track,
                std::size_t first,
                std::size_t middle,
                std::size_t last,
                float reach) -> float
{
    const float fraction = (track.times[middle] - track.times[first]) / (track.times[last] - track.times[first]);
    const std::span<const float> a = key_value(track, first);
    const std::span<const float> b = key_value(track, last);
    const std::span<const float> actual = key_value(track, middle);
    if (track.target == TrackTarget::ROTATION)
    {
        Quaternion end = as_quaternion(b);
        const Quaternion start = as_quaternion(a);
        if (dot(start, end) < 0.0F)
        {
            end = {.x = -end.x, .y = -end.y, .z = -end.z, .w = -end.w};
        }
        const Quaternion interpolated = normalized(Quaternion{.x = start.x + (end.x - start.x) * fraction, .y = start.y + (end.y - start.y) * fraction,
                                                              .z = start.z + (end.z - start.z) * fraction, .w = start.w + (end.w - start.w) * fraction});
        return angle_between(interpolated, as_quaternion(actual)) * reach;
    }
    float largest = 0.0F;
    for (std::uint32_t component = 0; component < track.components; ++component)
    {
        const float interpolated = a[component] + (b[component] - a[component]) * fraction;
        largest = std::max(largest, std::abs(interpolated - actual[component]));
    }
    return track.target == TrackTarget::SCALE ? largest * reach : largest;
}

/// Removes keys of a LINEAR or STEP track while every removed key stays within @p tolerance of what remains.
void
reduce_keys(WorkTrack& track,
            float tolerance,
            float reach)
{
    if (tolerance <= 0.0F || track.interpolation == Interpolation::CUBIC_SPLINE || track.times.size() < 2)
    {
        return;
    }
    // A constant track: one key.
    const auto within = [&](std::size_t key) {
        const std::span<const float> a = key_value(track, 0);
        const std::span<const float> b = key_value(track, key);
        if (track.target == TrackTarget::ROTATION)
        {
            return angle_between(as_quaternion(a), as_quaternion(b)) * reach <= tolerance;
        }
        float largest = 0.0F;
        for (std::uint32_t component = 0; component < track.components; ++component)
        {
            largest = std::max(largest, std::abs(a[component] - b[component]));
        }
        return (track.target == TrackTarget::SCALE ? largest * reach : largest) <= tolerance;
    };
    std::vector<std::size_t> kept{0};
    bool constant = true;
    for (std::size_t key = 1; key < track.times.size() && constant; ++key)
    {
        constant = within(key);
    }
    if (!constant)
    {
        // Greedy: extend the segment from the last kept key while every key inside stays within the tolerance.
        std::size_t anchor = 0;
        for (std::size_t end = 2; end < track.times.size(); ++end)
        {
            bool fits = track.interpolation == Interpolation::LINEAR;
            for (std::size_t middle = anchor + 1; middle < end && fits; ++middle)
            {
                fits = reduction_error(track, anchor, middle, end, reach) <= tolerance;
            }
            if (!fits)
            {
                kept.push_back(end - 1);
                anchor = end - 1;
            }
        }
        kept.push_back(track.times.size() - 1);
    }
    std::vector<float> times;
    std::vector<float> values;
    for (const std::size_t key : kept)
    {
        times.push_back(track.times[key]);
        const std::span<const float> value = key_value(track, key);
        values.insert(values.end(), value.begin(), value.end());
    }
    track.times = std::move(times);
    track.values = std::move(values);
}

/// The skeleton chosen from a scene: nodes in order (parents first) and the joint of each node.
struct ChosenSkeleton
{
    std::vector<std::uint32_t> nodes{};          ///< Joint → node.
    std::vector<std::uint32_t> node_to_joint{};  ///< Node → joint, or NO_IMPORTED_INDEX.
    std::vector<std::string> names{};            ///< Joint names (unique).
};

auto
choose_skeleton(const ImportedScene& scene,
                std::vector<std::string>& warnings) -> ChosenSkeleton
{
    // Joints: the skins' nodes and their ancestors, or every node when there is no skin.
    const std::size_t count = scene.nodes.size();
    std::vector<bool> chosen(count, scene.skins.empty());
    for (const ImportedSkin& skin : scene.skins)
    {
        for (const std::uint32_t node : skin.joints)
        {
            for (std::uint32_t current = node; current < count && !chosen[current]; current = scene.nodes[current].parent)
            {
                chosen[current] = true;
            }
        }
    }

    // Parents first: a depth-first walk from the roots, children in source order.
    std::vector<std::vector<std::uint32_t>> children(count);
    std::vector<std::uint32_t> roots;
    for (std::uint32_t node = 0; node < count; ++node)
    {
        const std::uint32_t parent = scene.nodes[node].parent;
        (parent < count ? children[parent] : roots).push_back(node);
    }
    ChosenSkeleton result{.node_to_joint = std::vector<std::uint32_t>(count, NO_IMPORTED_INDEX)};
    std::vector<std::uint32_t> stack(roots.rbegin(), roots.rend());
    std::vector<bool> visited(count, false);
    while (!stack.empty())
    {
        const std::uint32_t node = stack.back();
        stack.pop_back();
        if (visited[node])
        {
            continue; // a cycle in a malformed source
        }
        visited[node] = true;
        if (chosen[node])
        {
            result.node_to_joint[node] = static_cast<std::uint32_t>(result.nodes.size());
            result.nodes.push_back(node);
        }
        stack.insert(stack.end(), children[node].rbegin(), children[node].rend());
    }

    // Names: present and unique.
    std::set<std::string> taken;
    for (const std::uint32_t node : result.nodes)
    {
        std::string name = scene.nodes[node].name.empty() ? std::format("node_{}", node) : scene.nodes[node].name;
        if (taken.contains(name))
        {
            std::string unique;
            for (int suffix = 2; taken.contains(unique = std::format("{}_{}", name, suffix)); ++suffix)
            {
            }
            warnings.push_back(std::format("joint name '{}' repeated: renamed '{}'", name, unique));
            name = unique;
        }
        taken.insert(name);
        result.names.push_back(std::move(name));
    }
    return result;
}

/// @p transform with its translation scaled.
auto
scaled(JointTransform transform,
       float scale) -> JointTransform
{
    transform.translation = transform.translation * scale;
    return transform;
}

/// The rest model matrix of node @p node (its parents' transforms composed), translations scaled.
auto
node_model(const ImportedScene& scene,
           std::uint32_t node,
           float scale) -> AffineMatrix
{
    AffineMatrix model{};
    for (std::uint32_t current = node; current < scene.nodes.size(); current = scene.nodes[current].parent)
    {
        model = multiply(to_affine(scaled(scene.nodes[current].local, scale)), model);
    }
    return model;
}

/// Smooth normals of a primitive's triangles (area-weighted per vertex).
auto
computed_normals(const ImportedPrimitive& primitive) -> std::vector<Vector3>
{
    std::vector<Vector3> normals(primitive.positions.size());
    for (std::size_t corner = 0; corner + 2 < primitive.indices.size(); corner += 3)
    {
        const std::array corners{primitive.indices[corner], primitive.indices[corner + 1], primitive.indices[corner + 2]};
        if (std::ranges::any_of(corners, [&](std::uint32_t index) { return index >= primitive.positions.size(); }))
        {
            continue;
        }
        const Vector3 face = cross(primitive.positions[corners[1]] - primitive.positions[corners[0]], primitive.positions[corners[2]] - primitive.positions[corners[0]]);
        for (const std::uint32_t index : corners)
        {
            normals[index] = normals[index] + face;
        }
    }
    for (Vector3& normal : normals)
    {
        normal = dot(normal, normal) > 0.0F ? normalized(normal) : Vector3{.y = 1.0F};
    }
    return normals;
}

/// An ImportError of the compilation of @p what.
auto
compile_failure(std::string_view source,
                std::string location,
                std::string problem) -> std::unexpected<ImportError>
{
    return std::unexpected{ImportError{.source = std::string{source}, .location = std::move(location), .problem = std::move(problem)}};
}

} // namespace

auto
compile_asset(std::span<const ImportedScene> scenes,
              const AssetSettings& settings,
              AnimationAssetWriter& writer,
              std::uint64_t source_hash) -> std::expected<CompileReport, ImportError>
{
    if (scenes.empty())
    {
        return compile_failure("asset", {}, "no source");
    }
    CompileReport report;
    for (const ImportedScene& scene : scenes)
    {
        for (const std::string& warning : scene.warnings)
        {
            report.warnings.push_back(std::format("{}: {}", scene.source, warning));
        }
    }

    // ------------------------------------------------------------------------------------------------ skeleton
    const auto main_scene = std::ranges::find_if(scenes, [](const ImportedScene& scene) { return !scene.skins.empty(); });
    const ImportedScene& main = main_scene != scenes.end() ? *main_scene : scenes.front();
    const ChosenSkeleton chosen = choose_skeleton(main, report.warnings);
    if (chosen.nodes.empty() || chosen.nodes.size() > MAXIMUM_JOINTS)
    {
        return compile_failure(main.source, "skeleton", std::format("{} joints: a skeleton has 1 to {}", chosen.nodes.size(), MAXIMUM_JOINTS));
    }
    const float scale = settings.scale * main.unit_scale;
    std::vector<JointDescription> descriptions;
    for (std::size_t joint = 0; joint < chosen.nodes.size(); ++joint)
    {
        const ImportedNode& node = main.nodes[chosen.nodes[joint]];
        const std::uint32_t parent = node.parent < main.nodes.size() ? chosen.node_to_joint[node.parent] : NO_IMPORTED_INDEX;
        JointTransform rest = scaled(node.local, scale);
        if (!is_valid_joint_transform(rest))
        {
            rest.rotation = normalized(rest.rotation);
        }
        descriptions.push_back({.name = chosen.names[joint], .parent = parent == NO_IMPORTED_INDEX ? NO_PARENT_JOINT : static_cast<JointIndex>(parent),
                                .rest = rest});
    }
    const std::string skeleton_name = !settings.skeleton.empty() ? settings.skeleton : std::filesystem::path{main.source}.stem().string();
    std::optional<Skeleton> built;
    try
    {
        built.emplace(skeleton_name.empty() ? std::string_view{"skeleton"} : std::string_view{skeleton_name}, descriptions);
    }
    catch (const AnimationError& error)
    {
        return compile_failure(main.source, "skeleton", error.what());
    }
    const Skeleton& skeleton = *built;
    const SkeletonView skeleton_view = skeleton;
    writer.add_skeleton(skeleton_view);
    report.joints = skeleton.joint_count();

    // How far each joint's descendants reach (rotations and scales are judged there).
    std::vector<AffineMatrix> rest_model(skeleton.joint_count());
    local_to_model(skeleton_view, skeleton_view.rest_pose(), rest_model);
    std::vector<float> reach(skeleton.joint_count(), settings.tolerance_distance);
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        for (JointIndex ancestor = skeleton_view.parents()[joint]; ancestor != NO_PARENT_JOINT; ancestor = skeleton_view.parents()[ancestor])
        {
            reach[ancestor] = std::max(reach[ancestor], length(translation_of(rest_model[joint]) - translation_of(rest_model[ancestor])));
        }
    }

    // ------------------------------------------------------------------------------------------------ skins and meshes
    std::uint32_t morph_targets = 0;
    for (std::uint32_t node_index = 0; node_index < main.nodes.size() && settings.meshes; ++node_index)
    {
        const ImportedNode& node = main.nodes[node_index];
        if (node.mesh >= main.meshes.size())
        {
            continue;
        }
        const ImportedMesh& mesh = main.meshes[node.mesh];
        const bool skinned = node.skin < main.skins.size();
        std::uint32_t skin_index = NO_SKIN;
        std::uint32_t palette_size = 0;
        if (skinned)
        {
            // The palette's joints and inverse binds (translations scaled).
            const ImportedSkin& source_skin = main.skins[node.skin];
            std::vector<SkinJoint> joints;
            for (std::size_t entry = 0; entry < source_skin.joints.size(); ++entry)
            {
                const std::uint32_t joint = source_skin.joints[entry] < main.nodes.size() ? chosen.node_to_joint[source_skin.joints[entry]] : NO_IMPORTED_INDEX;
                AffineMatrix inverse_bind = entry < source_skin.inverse_bind.size() ? source_skin.inverse_bind[entry] : AffineMatrix{};
                for (Vector4& row : inverse_bind.rows)
                {
                    row.w *= scale;
                }
                joints.push_back({.joint = joint == NO_IMPORTED_INDEX ? JointIndex{0} : static_cast<JointIndex>(joint), .inverse_bind = inverse_bind});
            }
            try
            {
                const Skin skin{skeleton_view, source_skin.name.empty() ? std::string_view{mesh.name} : std::string_view{source_skin.name}, joints};
                skin_index = writer.add_skin(0, skin);
                palette_size = static_cast<std::uint32_t>(joints.size());
                ++report.skins;
            }
            catch (const AnimationError& error)
            {
                return compile_failure(main.source, std::format("skin of node '{}'", node.name), error.what());
            }
        }
        const AffineMatrix bake = skinned ? AffineMatrix{} : node_model(main, node_index, scale);
        for (std::size_t primitive_index = 0; primitive_index < mesh.primitives.size(); ++primitive_index)
        {
            const ImportedPrimitive& primitive = mesh.primitives[primitive_index];
            const std::size_t vertices = primitive.positions.size();
            // Named after the source's mesh, else its node, else its index (OBJ meshes have no name of their own).
            const std::string base = !mesh.name.empty() ? mesh.name : !node.name.empty() ? node.name : std::format("mesh_{}", node.mesh);
            const std::string name = mesh.primitives.size() > 1 ? std::format("{}_{}", base, primitive_index) : base;

            // Positions and normals (scaled, or baked into the node's rest transform for static meshes).
            std::vector<Vector3> positions(vertices);
            std::vector<Vector3> normals = primitive.normals.size() == vertices ? primitive.normals : computed_normals(primitive);
            for (std::size_t vertex = 0; vertex < vertices; ++vertex)
            {
                positions[vertex] = skinned ? primitive.positions[vertex] * scale : transform_point(bake, primitive.positions[vertex] * scale);
                if (!skinned)
                {
                    normals[vertex] = normalized(transform_vector(bake, normals[vertex]));
                }
            }

            // Influences: the largest kept, renormalized by the mesh.
            const std::uint32_t source_influences = skinned ? primitive.influences : 0U;
            const std::uint32_t influences = source_influences == 0 ? 0U : source_influences <= 4 ? 4U : settings.maximum_influences;
            std::vector<std::uint8_t> joints;
            std::vector<float> weights;
            std::size_t unbound = 0;
            for (std::size_t vertex = 0; vertex < vertices && influences != 0; ++vertex)
            {
                std::vector<std::pair<float, std::uint32_t>> pairs;
                for (std::uint32_t slot = 0; slot < source_influences; ++slot)
                {
                    const std::size_t item = vertex * source_influences + slot;
                    if (item < primitive.weights.size() && primitive.weights[item] > 0.0F && std::isfinite(primitive.weights[item]))
                    {
                        if (primitive.joints[item] >= palette_size)
                        {
                            return compile_failure(main.source, name, std::format("vertex {}: joint {} is not in its skin of {}", vertex, primitive.joints[item], palette_size));
                        }
                        pairs.emplace_back(primitive.weights[item], primitive.joints[item]);
                    }
                }
                std::ranges::stable_sort(pairs, std::greater{}, &std::pair<float, std::uint32_t>::first);
                if (pairs.empty())
                {
                    pairs.emplace_back(1.0F, 0U);
                    ++unbound;
                }
                for (std::uint32_t slot = 0; slot < influences; ++slot)
                {
                    joints.push_back(slot < pairs.size() ? static_cast<std::uint8_t>(pairs[slot].second) : std::uint8_t{0});
                    weights.push_back(slot < pairs.size() ? pairs[slot].first : 0.0F);
                }
            }
            if (unbound > 0)
            {
                report.warnings.push_back(std::format("{}: {} vertices without weights bound to the skin's first joint", name, unbound));
            }

            // Morph targets (positions scaled).
            std::vector<std::vector<Vector3>> morph_positions;
            std::vector<MorphTargetDescription> morphs;
            for (const ImportedMorphTarget& target : primitive.morph_targets)
            {
                std::vector<Vector3> deltas(vertices);
                for (std::size_t vertex = 0; vertex < std::min(vertices, target.positions.size()); ++vertex)
                {
                    deltas[vertex] = target.positions[vertex] * scale;
                }
                morph_positions.push_back(std::move(deltas));
            }
            for (std::size_t target = 0; target < primitive.morph_targets.size(); ++target)
            {
                const ImportedMorphTarget& source_target = primitive.morph_targets[target];
                morphs.push_back({.positions = morph_positions[target],
                                  .normals = source_target.normals.size() == vertices ? std::span<const Vector3>{source_target.normals} : std::span<const Vector3>{},
                                  .tangents = source_target.tangents.size() == vertices ? std::span<const Vector3>{source_target.tangents} : std::span<const Vector3>{}});
            }
            morph_targets = std::max(morph_targets, static_cast<std::uint32_t>(morphs.size()));
            try
            {
                const SkinnedMesh compiled{{.name = name,
                                            .influences = influences,
                                            .palette_size = palette_size,
                                            .positions = positions,
                                            .normals = normals,
                                            .tangents = primitive.tangents.size() == vertices ? std::span<const Vector4>{primitive.tangents} : std::span<const Vector4>{},
                                            .uvs = primitive.uvs.size() == vertices ? std::span<const Vector2>{primitive.uvs} : std::span<const Vector2>{},
                                            .joints = joints,
                                            .weights = weights,
                                            .indices = primitive.indices,
                                            .morph_targets = morphs}};
                writer.add_mesh(skin_index, compiled);
                ++report.meshes;
            }
            catch (const AnimationError& error)
            {
                return compile_failure(main.source, name, error.what());
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ clips
    for (const ImportedScene& scene : scenes)
    {
        const bool is_main = &scene == &main;
        const float clip_scale = settings.scale * scene.unit_scale;
        for (const ImportedClip& clip : scene.clips)
        {
            if (!settings.clips)
            {
                break;
            }
            const ClipSettings* clip_settings = settings.find_clip(clip.name);
            if (clip_settings != nullptr && clip_settings->skip)
            {
                continue;
            }

            // Channels as tracks of the skeleton's joints (by node, or by name for other sources).
            std::vector<WorkTrack> tracks;
            std::uint32_t clip_morphs = 0;
            float last_time = 0.0F;
            for (const ImportedChannel& channel : clip.channels)
            {
                std::optional<JointIndex> joint;
                if (channel.node < scene.nodes.size())
                {
                    if (is_main)
                    {
                        if (chosen.node_to_joint[channel.node] != NO_IMPORTED_INDEX)
                        {
                            joint = static_cast<JointIndex>(chosen.node_to_joint[channel.node]);
                        }
                    }
                    else
                    {
                        joint = skeleton_view.find_joint(std::string_view{scene.nodes[channel.node].name});
                    }
                }
                if (channel.times.empty() || channel.components == 0)
                {
                    continue;
                }
                last_time = std::max(last_time, channel.times.back());
                if (channel.target == TrackTarget::MORPH_WEIGHT)
                {
                    // One track per morph target.
                    const bool cubic = channel.interpolation == Interpolation::CUBIC_SPLINE;
                    clip_morphs = std::max(clip_morphs, channel.components);
                    for (std::uint32_t target = 0; target < channel.components; ++target)
                    {
                        WorkTrack track{.target = TrackTarget::MORPH_WEIGHT, .index = target, .interpolation = channel.interpolation, .components = 1, .times = channel.times};
                        for (std::size_t key = 0; key < channel.times.size(); ++key)
                        {
                            for (std::uint32_t part = 0; part < (cubic ? 3U : 1U); ++part)
                            {
                                track.values.push_back(channel.values[(key * (cubic ? 3U : 1U) + part) * channel.components + target]);
                            }
                        }
                        tracks.push_back(std::move(track));
                    }
                    continue;
                }
                if (!joint)
                {
                    report.warnings.push_back(std::format("clip '{}': a channel of node '{}' animates no joint, skipped", clip.name,
                                                          channel.node < scene.nodes.size() ? scene.nodes[channel.node].name : std::string{"?"}));
                    continue;
                }
                if (std::ranges::any_of(tracks, [&](const WorkTrack& track) { return track.target == channel.target && track.index == *joint; }))
                {
                    report.warnings.push_back(std::format("clip '{}': joint {} has two {} channels, the first kept", clip.name, *joint, to_string(channel.target)));
                    continue;
                }
                WorkTrack track{.target = channel.target, .index = *joint, .interpolation = channel.interpolation, .components = value_size(channel),
                                .times = channel.times, .values = channel.values};
                if (track.target == TrackTarget::TRANSLATION)
                {
                    for (float& value : track.values)
                    {
                        value *= clip_scale;
                    }
                }
                if (track.target == TrackTarget::ROTATION)
                {
                    const std::size_t stride = track.interpolation == Interpolation::CUBIC_SPLINE ? 12U : 4U;
                    const std::size_t offset = track.interpolation == Interpolation::CUBIC_SPLINE ? 4U : 0U;
                    for (std::size_t key = 0; key < track.times.size(); ++key)
                    {
                        float* value = track.values.data() + key * stride + offset;
                        const Quaternion unit = normalized(Quaternion{.x = value[0], .y = value[1], .z = value[2], .w = value[3]});
                        value[0] = unit.x;
                        value[1] = unit.y;
                        value[2] = unit.z;
                        value[3] = unit.w;
                    }
                }
                insert_rotation_keys(track, settings.maximum_rotation_step);
                report.keys_before += track.times.size();
                reduce_keys(track, settings.tolerance, reach[*joint]);
                report.keys_after += track.times.size();
                tracks.push_back(std::move(track));
            }
            for (WorkTrack& track : tracks)
            {
                if (track.target == TrackTarget::MORPH_WEIGHT)
                {
                    reduce_keys(track, settings.tolerance * 10.0F, 1.0F);
                }
            }

            // The clip: duration, loop, root motion, events, curves.
            const std::string name = clip_settings != nullptr && !clip_settings->name.empty() ? clip_settings->name : clip.name;
            const float duration = std::max({clip_settings != nullptr && clip_settings->duration ? *clip_settings->duration : clip.duration, last_time, 1.0e-3F});
            std::vector<ClipTrackDescription> track_descriptions;
            for (const WorkTrack& track : tracks)
            {
                track_descriptions.push_back({.target = track.target, .target_index = track.index, .interpolation = track.interpolation, .times = track.times, .values = track.values});
            }
            std::vector<std::string_view> curve_names;
            std::vector<ClipEventDescription> events;
            RootMotionMode root_motion = RootMotionMode::NONE;
            JointIndex root_joint = 0;
            if (clip_settings != nullptr)
            {
                for (std::size_t curve = 0; curve < clip_settings->curves.size(); ++curve)
                {
                    const CurveSettings& source_curve = clip_settings->curves[curve];
                    curve_names.push_back(source_curve.name);
                    track_descriptions.push_back({.target = TrackTarget::CURVE, .target_index = static_cast<std::uint32_t>(curve), .interpolation = source_curve.interpolation,
                                            .times = source_curve.times, .values = source_curve.values});
                }
                for (const EventSettings& event : clip_settings->events)
                {
                    events.push_back({.time = std::min(event.time, duration), .name = event.name, .payload = event.payload});
                }
                root_motion = clip_settings->root_motion;
                if (!clip_settings->root_joint.empty())
                {
                    const std::optional<JointIndex> found = skeleton_view.find_joint(std::string_view{clip_settings->root_joint});
                    if (!found)
                    {
                        return compile_failure(scene.source, std::format("clip '{}'", clip.name), std::format("no joint '{}' for root motion", clip_settings->root_joint));
                    }
                    root_joint = *found;
                }
            }
            // A clip none of whose channels animates a joint, a curve or a morph target has nothing to play: skipped (the
            // reader refuses trackless clips; found by the importers' fuzzer on damaged FBX files).
            if (track_descriptions.empty())
            {
                report.warnings.push_back(std::format("clip '{}' animates nothing this asset holds: skipped", clip.name));
                continue;
            }
            try
            {
                const AnimationClip compiled{skeleton_view,
                                             {.name = name,
                                              .duration = duration,
                                              .loop = clip_settings != nullptr && clip_settings->loop ? *clip_settings->loop : settings.loop,
                                              .tracks = track_descriptions,
                                              .curve_names = curve_names,
                                              .events = events,
                                              .morph_target_count = std::max(clip_morphs, is_main ? morph_targets : 0U),
                                              .root_motion = root_motion,
                                              .root_joint = root_joint,
                                              .encoding = settings.encoding}};
                writer.add_clip(0, compiled);
                ++report.clips;
            }
            catch (const AnimationError& error)
            {
                return compile_failure(scene.source, std::format("clip '{}'", clip.name), error.what());
            }
        }
    }
    writer.set_source_hash(source_hash);
    writer.set_importer_version(ANIMATION_IMPORTER_VERSION);
    return report;
}

} // namespace gfx::animation
