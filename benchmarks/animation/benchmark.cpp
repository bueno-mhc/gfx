// The animation benchmark (docs/animation-design.md §6): characters of 100 joints, each frame sampling three quantized clips
// of every joint, blending two override layers and an additive one masked to the upper body, computing model space and a
// palette (and, when asked, skinning vertices on the CPU), split over a job scheduler. Prints the mean and median frame
// times and the time per character for each character count and thread count. Later phases add their stages (graphs, GPU
// skinning, IK, probes, ragdolls) and A10 adds baselines and a gate.
//
//   gfx_animation_benchmark [--characters 100,500] [--threads 1,6,0] [--frames 200] [--warm-up 20] [--vertices 0]
//   (--threads 0: every hardware thread)
import std;
import gfx.animation;

namespace
{

using namespace gfx;
using namespace gfx::animation;

/// Options of the command line.
struct Options
{
    std::vector<std::uint32_t> characters{100, 500};
    std::vector<std::uint32_t> threads{1, 6, 0};
    std::uint32_t frames = 200;
    std::uint32_t warm_up = 20;
    std::uint32_t vertices = 0;
};

auto
parse_list(std::string_view text) -> std::vector<std::uint32_t>
{
    std::vector<std::uint32_t> values;
    for (const auto part : std::views::split(text, ','))
    {
        std::uint32_t value = 0;
        const std::string_view piece{part.begin(), part.end()};
        if (std::from_chars(piece.data(), piece.data() + piece.size(), value).ec != std::errc{})
        {
            throw std::invalid_argument{std::format("not a list of numbers: '{}'", text)};
        }
        values.push_back(value);
    }
    return values;
}

auto
parse(std::span<char*> arguments) -> Options
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        const auto value = [&]() -> std::string_view {
            if (index + 1 >= arguments.size())
            {
                throw std::invalid_argument{std::format("{} needs a value", argument)};
            }
            return arguments[++index];
        };
        if (argument == "--characters")
        {
            options.characters = parse_list(value());
        }
        else if (argument == "--threads")
        {
            options.threads = parse_list(value());
        }
        else if (argument == "--frames")
        {
            options.frames = parse_list(value()).at(0);
        }
        else if (argument == "--warm-up")
        {
            options.warm_up = parse_list(value()).at(0);
        }
        else if (argument == "--vertices")
        {
            options.vertices = parse_list(value()).at(0);
        }
        else
        {
            throw std::invalid_argument{std::format("unknown option '{}'", argument)};
        }
    }
    return options;
}

/// 100 joints: a spine of 10, and nine chains of 10 hanging from its joints.
auto
make_skeleton() -> Skeleton
{
    static std::vector<std::string> names;
    std::vector<JointDescription> joints;
    for (std::uint32_t joint = 0; joint < 100; ++joint)
    {
        names.push_back(std::format("joint_{}", joint));
    }
    for (std::uint32_t joint = 0; joint < 100; ++joint)
    {
        const std::uint32_t chain = joint / 10;
        const std::uint32_t link = joint % 10;
        const JointIndex parent = joint == 0 ? NO_PARENT_JOINT : link != 0 ? static_cast<JointIndex>(joint - 1) : static_cast<JointIndex>(chain);
        joints.push_back({.name = names[joint], .parent = parent, .rest = {.translation = {.x = 0.05F * static_cast<float>(chain), .y = 0.1F}}});
    }
    return Skeleton{"benchmark", joints};
}

/// A clip of 1 s: every joint's rotation keyed at 30 Hz (a swing about an axis of its own), the root's translation.
auto
make_clip(const SkeletonView& skeleton,
          float phase) -> AnimationClip
{
    static std::vector<std::vector<float>> storage;
    std::vector<float> times;
    for (int key = 0; key <= 30; ++key)
    {
        times.push_back(static_cast<float>(key) / 30.0F);
    }
    storage.push_back(times);
    const std::span<const float> key_times = storage.back();
    std::vector<ClipTrackDescription> tracks;
    storage.reserve(storage.size() + skeleton.joint_count() + 2);
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        std::vector<float> values;
        const Vector3 axis = normalized(Vector3{.x = std::sin(static_cast<float>(joint)), .y = 1.0F, .z = std::cos(static_cast<float>(joint))});
        for (const float time : key_times)
        {
            const Quaternion rotation = Quaternion::from_axis_angle(axis, 0.4F * std::sin(6.2831853F * time + phase + static_cast<float>(joint)));
            values.insert(values.end(), {rotation.x, rotation.y, rotation.z, rotation.w});
        }
        storage.push_back(std::move(values));
        tracks.push_back({.target = TrackTarget::ROTATION, .target_index = joint, .times = key_times, .values = storage.back()});
    }
    std::vector<float> translations;
    for (const float time : key_times)
    {
        translations.insert(translations.end(), {0.0F, 1.0F + 0.05F * std::sin(12.566F * time + phase), time});
    }
    storage.push_back(std::move(translations));
    tracks.push_back({.target = TrackTarget::TRANSLATION, .target_index = 0, .times = key_times, .values = storage.back()});
    return AnimationClip{skeleton, {.name = "benchmark", .duration = 1.0F, .tracks = tracks}};
}

/// One character's storage.
struct Character
{
    std::array<std::vector<std::uint32_t>, 3> cursors{};
    std::array<std::vector<SoaJointTransform>, 3> sampled{};
    std::vector<SoaJointTransform> blended{};
    std::vector<AffineMatrix> model{};
    std::vector<AffineMatrix> palette{};
    std::vector<SkinnedVertex> vertices{};
    std::array<float, 3> times{};
};

/// Median and mean of @p values (milliseconds).
struct Summary
{
    double mean = 0;
    double median = 0;
};

auto
summarize(std::vector<double> values) -> Summary
{
    std::ranges::sort(values);
    const double total = std::accumulate(values.begin(), values.end(), 0.0);
    return {.mean = total / static_cast<double>(values.size()), .median = values[values.size() / 2]};
}

} // namespace

auto
main(int count,
     char** arguments) -> int
{
    try
    {
        const Options options = parse({arguments, static_cast<std::size_t>(count)});

        // The assets: a skeleton, three clips (the third made additive), an upper-body mask, a skin, a mesh.
        const Skeleton skeleton = make_skeleton();
        const std::array clips{make_clip(skeleton, 0.0F), make_clip(skeleton, 1.0F), make_clip(skeleton, 2.0F)};
        const AnimationClip additive = make_additive_clip(clips[2], skeleton, skeleton.view().rest_pose());
        const std::array<ClipView, 3> views{clips[0].view(), clips[1].view(), additive.view()};
        const JointMask upper = JointMask::from_joints(skeleton, std::array{JointName::from_name("joint_10"), JointName::from_name("joint_20"),
                                                                            JointName::from_name("joint_30"), JointName::from_name("joint_40")});
        std::vector<SkinJoint> skin_joints;
        for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
        {
            skin_joints.push_back({.joint = static_cast<JointIndex>(joint)});
        }
        const Skin skin{skeleton, "benchmark", skin_joints};
        const std::uint32_t vertex_count = std::max(1U, options.vertices);
        std::vector<Vector3> positions(vertex_count, Vector3{.y = 1.0F});
        std::vector<Vector3> normals(vertex_count, Vector3{.z = 1.0F});
        std::vector<std::uint8_t> vertex_joints(std::size_t{vertex_count} * 4);
        std::vector<float> weights(std::size_t{vertex_count} * 4, 0.25F);
        for (std::size_t slot = 0; slot < vertex_joints.size(); ++slot)
        {
            vertex_joints[slot] = static_cast<std::uint8_t>((slot * 7) % 100);
        }
        const SkinnedMesh mesh{{.name = "benchmark", .palette_size = 100, .positions = positions, .normals = normals, .joints = vertex_joints, .weights = weights}};

        std::println("gfx_animation_benchmark: {} joints, 3 clips sampled (quantized), 2 override layers + 1 additive masked, model space, palette{}",
                     skeleton.joint_count(), options.vertices > 0 ? std::format(", {} vertices skinned on the CPU", options.vertices) : std::string{});
        std::println("{:>10} {:>8} {:>12} {:>12} {:>16}", "characters", "threads", "mean (ms)", "median (ms)", "per character (µs)");
        for (const std::uint32_t character_count : options.characters)
        {
            std::vector<Character> characters(character_count);
            for (std::uint32_t index = 0; index < character_count; ++index)
            {
                Character& character = characters[index];
                for (std::size_t clip = 0; clip < 3; ++clip)
                {
                    character.cursors[clip].resize(views[clip].track_count());
                    character.sampled[clip].resize(soa_group_count(skeleton.joint_count()));
                    character.times[clip] = static_cast<float>(index % 97) / 97.0F;
                }
                character.blended.resize(soa_group_count(skeleton.joint_count()));
                character.model.resize(skeleton.joint_count());
                character.palette.resize(skin.view().size());
                character.vertices.resize(options.vertices);
            }
            for (const std::uint32_t thread_option : options.threads)
            {
                const std::uint32_t threads = thread_option == 0 ? std::max(1U, std::thread::hardware_concurrency()) : thread_option;
                ThreadJobScheduler scheduler{threads};
                std::vector<double> frame_times;
                for (std::uint32_t frame = 0; frame < options.warm_up + options.frames; ++frame)
                {
                    const auto start = std::chrono::steady_clock::now();
                    for_each_range(&scheduler, characters.size(), 4, [&](std::uint32_t begin, std::uint32_t end) {
                        for (std::uint32_t index = begin; index < end; ++index)
                        {
                            Character& character = characters[index];
                            for (std::size_t clip = 0; clip < 3; ++clip)
                            {
                                character.times[clip] = advance_time(views[clip], character.times[clip], 1.0F / 60.0F).time;
                                sample_clip(views[clip], skeleton, character.times[clip], character.cursors[clip], character.sampled[clip]);
                            }
                            const std::array layers{BlendLayer{.pose = character.sampled[0], .weight = 0.6F}, BlendLayer{.pose = character.sampled[1], .weight = 0.4F},
                                                    BlendLayer{.pose = character.sampled[2], .weight = 0.5F, .mask = &upper, .mode = LayerBlendMode::ADDITIVE}};
                            blend_poses(skeleton, layers, character.blended);
                            local_to_model(skeleton, character.blended, character.model);
                            skinning_matrices(character.model, skin, character.palette);
                            if (!character.vertices.empty())
                            {
                                skin_vertices(mesh, character.palette, {}, 0, character.vertices);
                            }
                        }
                    });
                    const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
                    if (frame >= options.warm_up)
                    {
                        frame_times.push_back(elapsed.count());
                    }
                }
                const Summary summary = summarize(frame_times);
                std::println("{:>10} {:>8} {:>12.3f} {:>12.3f} {:>16.2f}", character_count, threads, summary.mean, summary.median,
                             summary.median * 1000.0 / character_count);
            }
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_animation_benchmark: {}", error.what());
        return 1;
    }
}
