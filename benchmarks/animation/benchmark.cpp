// The animation benchmark (docs/animation-design.md §6): characters of 100 joints, split over a job scheduler, in two modes.
// "raw": each frame samples three quantized clips of every joint, blends two override layers and an additive one masked to
// the upper body, computes model space and a palette (and, when asked, skins vertices on the CPU) with the runtime's
// functions. "system": the same characters made by an AnimationSystem playing a graph — a state machine whose locomotion
// state is a 1D blend space of two synchronized clips under an additive layer masked to the upper body, and a ONCE jump
// entered by inertialization and left by a crossfade, a jump fired every 120 frames per character — every character
// evaluated every frame (the policy overridden). "adaptive": 100 humanoids walking over steps, each frame the adaptive layers'
// probes gathered and cast (an analytic ground: the casts are the game's), the feet placed by two-bone IK, the pelvis and the
// balance, and one character in five reaching with full-body IK (both hands, the spine) — the "IK + adaptive" budget.
// Prints the mean and median frame times and the time per character for each mode, character count and thread count, then
// the budgets of docs/animation-design.md §6.1 measured here (CPU 500 characters on 6 threads, CPU resolver 100 characters on
// 6 threads, IK + adaptive 100 characters on 6 threads) as PASS or OVER. With --baseline, each median is compared with the
// file's (same mode, characters and threads): more than 5 % slower is a regression, measured again (up to --confirmations
// times, the best kept); the exit code is 1 when one remains. --record-baseline writes the medians. The GPU and ragdoll
// budgets are measured by their tests (gfx_animation_gpu_tests, gfx_animation_physics_tests: printed).
//
//   gfx_animation_benchmark [--modes raw,system,adaptive] [--characters 100,500] [--threads 1,6,0] [--frames 200]
//                           [--warm-up 20] [--vertices 0] [--baseline <file>] [--record-baseline <file>] [--confirmations 2]
//                           (--threads 0: every hardware thread)
import std;
import gfx.animation;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// Options of the command line.
struct Options
{
    std::vector<std::uint32_t> characters{100, 500};
    std::vector<std::uint32_t> threads{1, 6, 0};
    std::uint32_t frames = 200;
    std::uint32_t warm_up = 20;
    std::uint32_t vertices = 0;
    bool raw = true;
    bool system = true;
    bool adaptive = true;
    std::optional<std::string> baseline{};
    std::optional<std::string> record_baseline{};
    std::uint32_t confirmations = 2;
};

/// One measurement: a mode's median frame time for a character and thread count.
struct Measurement
{
    std::string mode{};
    std::uint32_t characters = 0;
    std::uint32_t threads = 0;
    double median = 0.0;
};

/// The graph of the "system" mode.
constexpr AnimationGraphDefinition BENCHMARK_GRAPH = make_animation_graph([](GraphBuilder& graph) {
    const GraphIndex speed = graph.float_parameter("speed");
    const GraphIndex lean = graph.float_parameter("lean", 0.5F);
    const GraphIndex jump = graph.trigger_parameter("jump");
    const GraphIndex upper = graph.mask("upper", {{.joint = "joint_10"}, {.joint = "joint_20"}, {.joint = "joint_30"}, {.joint = "joint_40"}});
    const GraphIndex move = graph.blend_space_1d(speed, {{0.0F, graph.clip("first", {.sync_group = "feet"})}, {1.0F, graph.clip("second", {.sync_group = "feet"})}});
    const GraphIndex layered = graph.layers(move, {{.node = graph.clip("additive"), .parameter = lean, .mask = upper, .mode = LayerBlendMode::ADDITIVE}});
    const std::array to_jump{when_triggered(jump)};
    const std::array back{when_state_ends()};
    return graph.state_machine("root", {{"move", layered}, {"jump", graph.clip("jump", {.loop = LoopMode::ONCE})}},
                               {{.from = "move", .to = "jump", .conditions = to_jump, .duration = 0.15F, .blend = TransitionBlend::INERTIALIZATION},
                                {.from = "jump", .to = "move", .conditions = back, .duration = 0.25F}});
});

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
        if (argument == "--modes")
        {
            const std::string_view modes = value();
            options.raw = modes.contains("raw");
            options.system = modes.contains("system");
            options.adaptive = modes.contains("adaptive");
        }
        else if (argument == "--characters")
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
        else if (argument == "--baseline")
        {
            options.baseline = std::string{value()};
        }
        else if (argument == "--record-baseline")
        {
            options.record_baseline = std::string{value()};
        }
        else if (argument == "--confirmations")
        {
            options.confirmations = parse_list(value()).at(0);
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
struct RawCharacter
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

/// The humanoid of the adaptive mode (the tests' and the example's: legs of 87 cm to the ankles).
auto
make_humanoid() -> Skeleton
{
    const auto at = [](float x, float y, float z) { return JointTransform{.translation = {.x = x, .y = y, .z = z}}; };
    const std::array joints{
        JointDescription{.name = "pelvis", .parent = NO_PARENT_JOINT, .rest = at(0.0F, 1.0F, 0.0F)},
        JointDescription{.name = "spine_01", .parent = 0, .rest = at(0.0F, 0.1F, 0.0F)},
        JointDescription{.name = "spine_02", .parent = 1, .rest = at(0.0F, 0.15F, 0.0F)},
        JointDescription{.name = "spine_03", .parent = 2, .rest = at(0.0F, 0.15F, 0.0F)},
        JointDescription{.name = "neck", .parent = 3, .rest = at(0.0F, 0.15F, 0.0F)},
        JointDescription{.name = "head", .parent = 4, .rest = at(0.0F, 0.1F, 0.0F)},
        JointDescription{.name = "clavicle_l", .parent = 3, .rest = at(0.05F, 0.1F, 0.0F)},
        JointDescription{.name = "upper_arm_l", .parent = 6, .rest = at(0.15F, 0.0F, 0.0F)},
        JointDescription{.name = "lower_arm_l", .parent = 7, .rest = at(0.28F, 0.0F, 0.0F)},
        JointDescription{.name = "hand_l", .parent = 8, .rest = at(0.25F, 0.0F, 0.0F)},
        JointDescription{.name = "clavicle_r", .parent = 3, .rest = at(-0.05F, 0.1F, 0.0F)},
        JointDescription{.name = "upper_arm_r", .parent = 10, .rest = at(-0.15F, 0.0F, 0.0F)},
        JointDescription{.name = "lower_arm_r", .parent = 11, .rest = at(-0.28F, 0.0F, 0.0F)},
        JointDescription{.name = "hand_r", .parent = 12, .rest = at(-0.25F, 0.0F, 0.0F)},
        JointDescription{.name = "thigh_l", .parent = 0, .rest = at(0.1F, -0.05F, 0.0F)},
        JointDescription{.name = "calf_l", .parent = 14, .rest = at(0.0F, -0.45F, 0.0F)},
        JointDescription{.name = "foot_l", .parent = 15, .rest = at(0.0F, -0.42F, 0.0F)},
        JointDescription{.name = "thigh_r", .parent = 0, .rest = at(-0.1F, -0.05F, 0.0F)},
        JointDescription{.name = "calf_r", .parent = 17, .rest = at(0.0F, -0.45F, 0.0F)},
        JointDescription{.name = "foot_r", .parent = 18, .rest = at(0.0F, -0.42F, 0.0F)},
    };
    return Skeleton{"humanoid", joints};
}

/// Ground of steps (17 cm every 30 cm along z) on a slope along x, answered analytically (the game's collision stand-in).
class SteppedGround final : public GroundProbe
{
public:
    void cast(std::span<const ProbeRequest> requests,
              std::span<ProbeResult> results) const noexcept override
    {
        for (std::size_t index = 0; index < requests.size(); ++index)
        {
            const ProbeRequest& request = requests[index];
            results[index] = {};
            for (float travelled = 0.0F; travelled <= request.length; travelled += 0.01F)
            {
                const Vector3 point = request.origin + request.direction * travelled;
                const float ground = height(point.x, point.z);
                if (point.y - request.radius <= ground)
                {
                    results[index] = {.hit = true, .point = {.x = point.x, .y = ground, .z = point.z}, .normal = {.y = 1.0F}, .distance = travelled};
                    break;
                }
            }
        }
    }

    [[nodiscard]] static auto height(float x,
                                     float z) noexcept -> float
    {
        return 0.05F * x + 0.17F * std::floor(std::max(z, 0.0F) / 0.3F);
    }
};

/// The median of @p values.
auto
median_of(std::vector<double> values) -> double
{
    std::ranges::sort(values);
    return values.empty() ? 0.0 : values[values.size() / 2];
}

} // namespace

auto
main(int count,
     char** arguments) -> int
{
    try
    {
        const Options options = parse({arguments, static_cast<std::size_t>(count)});
        std::vector<Measurement> collected;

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
        for (const std::uint32_t character_count : options.raw ? options.characters : std::vector<std::uint32_t>{})
        {
            std::vector<RawCharacter> characters(character_count);
            for (std::uint32_t index = 0; index < character_count; ++index)
            {
                RawCharacter& character = characters[index];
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
                            RawCharacter& character = characters[index];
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
                collected.push_back({.mode = "raw", .characters = character_count, .threads = threads, .median = summary.median});
            }
        }

        // The system: a library of the same assets and the graph; every character evaluated every frame.
        if (options.system)
        {
            AnimationLibrary library;
            const SkeletonHandle skeleton_handle = library.add_skeleton(make_skeleton());
            const SkeletonView system_skeleton = library.skeleton(skeleton_handle);
            const std::array<std::string_view, 4> slots{"first", "second", "additive", "jump"};
            std::vector<ClipSlotBinding> bindings;
            for (std::size_t index = 0; index < slots.size(); ++index)
            {
                AnimationClip clip = make_clip(system_skeleton, static_cast<float>(index));
                if (slots[index] == "additive")
                {
                    clip = make_additive_clip(clip, system_skeleton, system_skeleton.rest_pose());
                }
                bindings.push_back({.slot = ClipSlotName::from_name(slots[index]), .clip = library.add_clip(std::move(clip))});
            }
            const SkinHandle skin_handle = library.add_skin(Skin{system_skeleton, "benchmark", skin_joints});
            const SkinnedMeshHandle mesh_handle = library.add_mesh(SkinnedMesh{{.name = "benchmark", .palette_size = 100, .positions = positions, .normals = normals,
                                                                                .joints = vertex_joints, .weights = weights}},
                                                                   skin_handle);
            const AnimationGraphHandle graph = library.add_graph(AnimationGraph{BENCHMARK_GRAPH});
            std::println("\nsystem: a state machine (a 1D blend space of 2 synchronized clips + an additive layer masked to the upper body; a jump "
                         "by inertialization, back by crossfade), model space, palette{}",
                         options.vertices > 0 ? std::format(", {} vertices skinned on the CPU", options.vertices) : std::string{});
            std::println("{:>10} {:>8} {:>12} {:>12} {:>16}", "characters", "threads", "mean (ms)", "median (ms)", "per character (µs)");
            for (const std::uint32_t character_count : options.characters)
            {
                for (const std::uint32_t thread_option : options.threads)
                {
                    const std::uint32_t threads = thread_option == 0 ? std::max(1U, std::thread::hardware_concurrency()) : thread_option;
                    ThreadJobScheduler scheduler{threads};
                    AnimationSystem system{library, {.scheduler = &scheduler, .characters_per_job = 4}};
                    system.set_global_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION,
                                                               .skinning = options.vertices > 0 ? SkinningPath::CPU : SkinningPath::NONE});
                    std::vector<Character> characters;
                    for (std::uint32_t index = 0; index < character_count; ++index)
                    {
                        characters.push_back(system.create_character({.graph = graph, .skeleton = skeleton_handle, .clips = bindings,
                                                                      .mesh = options.vertices > 0 ? mesh_handle : SkinnedMeshHandle{},
                                                                      .world = {.position = {.z = 2.0F}}}));
                        characters.back().set_parameter("speed"_parameter, static_cast<float>(index % 11) / 10.0F);
                    }
                    std::vector<double> frame_times;
                    for (std::uint32_t frame = 0; frame < options.warm_up + options.frames; ++frame)
                    {
                        for (std::uint32_t index = frame % 120; index < character_count; index += 120)
                        {
                            characters[index].fire("jump"_parameter);
                        }
                        const auto start = std::chrono::steady_clock::now();
                        system.update({.delta_seconds = 1.0F / 60.0F, .frame = frame});
                        const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
                        if (frame >= options.warm_up)
                        {
                            frame_times.push_back(elapsed.count());
                        }
                    }
                    const Summary summary = summarize(frame_times);
                    std::println("{:>10} {:>8} {:>12.3f} {:>12.3f} {:>16.2f}", character_count, threads, summary.mean, summary.median,
                                 summary.median * 1000.0 / character_count);
                    collected.push_back({.mode = "system", .characters = character_count, .threads = threads, .median = summary.median});
                }
            }
        }
        // Adaptive movement and IK: 100 walkers (each its pose set from the rest pose, as a graph would hand it over), their
        // probes gathered and cast, the adaptive layers with two-bone legs; one in five reaching with full-body IK.
        std::vector<Measurement> measurements;
        const auto adaptive_frame_times = [&](std::uint32_t character_count, std::uint32_t threads) {
            const Skeleton humanoid = make_humanoid();
            const SkeletonView view = humanoid.view();
            ProceduralRig rig{.pelvis = 0, .foot_count = 2, .lean = 2};
            rig.feet[0] = {.thigh = 14, .calf = 15, .foot = 16, .ankle_height = 0.08F};
            rig.feet[1] = {.thigh = 17, .calf = 18, .foot = 19, .ankle_height = 0.08F};
            const ProceduralPosePipeline pipeline{rig};
            FullBodyDescription body{.joint_count = 9, .effector_count = 2};
            body.joints = {1, 2, 3, 6, 7, 8, 10, 11, 12};
            body.effectors = {9, 13};
            const FullBodySolver reach{body};
            const SteppedGround ground;
            struct Walker
            {
                std::vector<SoaJointTransform> pose{};
                ProceduralState state{};
                Transform world{};
            };
            std::vector<Walker> walkers(character_count);
            ThreadJobScheduler scheduler{threads};
            std::vector<double> times;
            for (std::uint32_t frame = 0; frame < options.warm_up + options.frames; ++frame)
            {
                const auto start = std::chrono::steady_clock::now();
                for_each_range(&scheduler, walkers.size(), 4, [&](std::uint32_t begin, std::uint32_t end) {
                    for (std::uint32_t index = begin; index < end; ++index)
                    {
                        Walker& walker = walkers[index];
                        walker.pose.assign(view.rest_pose().begin(), view.rest_pose().end());
                        walker.world = {.position = {.x = static_cast<float>(index % 10), .z = static_cast<float>(frame) * 0.02F + static_cast<float>(index / 10)}};
                        walker.world.position.y = SteppedGround::height(walker.world.position.x, walker.world.position.z);
                        const CharacterMotion motion{.velocity = {.z = 1.2F}};
                        pipeline.gather_probes(walker.state, view, walker.pose, walker.world, motion, 1.0F / 60.0F);
                        ProceduralPosePipeline::cast_probes(walker.state, &ground);
                        static_cast<void>(pipeline.apply(walker.state, view, walker.pose, walker.world, motion, 1.0F / 60.0F));
                        if (index % 5 == 0)
                        {
                            const float phase = static_cast<float>(frame) * 0.05F;
                            const std::array hands{EffectorTarget{.position = {.x = 0.5F, .y = 1.3F + 0.1F * std::sin(phase), .z = 0.3F}},
                                                   EffectorTarget{.position = {.x = -0.5F, .y = 1.3F, .z = 0.3F + 0.1F * std::cos(phase)}}};
                            static_cast<void>(reach.solve(view, walker.pose, hands, 1.0F));
                        }
                    }
                });
                if (frame >= options.warm_up)
                {
                    times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
                }
            }
            return times;
        };
        if (options.adaptive)
        {
            std::println("\nadaptive: probes (an analytic ground of steps on a slope), feet by two-bone IK, pelvis, slope, stairs, balance; "
                         "one character in five reaching both hands with full-body IK");
            std::println("{:>10} {:>8} {:>12} {:>12} {:>16}", "characters", "threads", "mean (ms)", "median (ms)", "per character (µs)");
            for (const std::uint32_t thread_option : options.threads)
            {
                const std::uint32_t threads = thread_option == 0 ? std::max(1U, std::thread::hardware_concurrency()) : thread_option;
                const Summary summary = summarize(adaptive_frame_times(100, threads));
                std::println("{:>10} {:>8} {:>12.3f} {:>12.3f} {:>16.2f}", 100, threads, summary.mean, summary.median, summary.median * 1000.0 / 100.0);
                measurements.push_back({.mode = "adaptive", .characters = 100, .threads = threads, .median = summary.median});
            }
        }
        for (const Measurement& measurement : collected)
        {
            measurements.push_back(measurement);
        }

        // The budgets measured here.
        const auto find = [&](std::string_view mode, std::uint32_t characters, std::uint32_t threads) -> std::optional<double> {
            const auto found = std::ranges::find_if(measurements, [&](const Measurement& measurement) {
                return measurement.mode == mode && measurement.characters == characters && measurement.threads == threads;
            });
            return found == measurements.end() ? std::nullopt : std::optional{found->median};
        };
        std::println("\nbudgets (docs/animation-design.md §6.1; medians):");
        const auto budget = [&](std::string_view name, std::optional<double> value, double limit) {
            if (value)
            {
                std::println("  {:<44} {:>8.3f} ms of {:>5.2f} ms  {}", name, *value, limit, *value <= limit ? "PASS" : "OVER");
            }
            else
            {
                std::println("  {:<44} not measured (run its character and thread counts)", name);
            }
        };
        budget("CPU animation, 500 characters, 6 threads", find("system", 500, 6), 2.0);
        budget("CPU resolver, 100 characters, 6 threads", find("system", 100, 6), 1.0);
        budget("IK + adaptive, 100 characters, 6 threads", find("adaptive", 100, 6), 1.5);

        // The baseline: written, or compared (5 %), slower medians measured again before they count.
        if (options.record_baseline)
        {
            std::ofstream file{*options.record_baseline};
            for (const Measurement& measurement : measurements)
            {
                file << std::format("{}\t{}\t{}\t{:.6f}\n", measurement.mode, measurement.characters, measurement.threads, measurement.median);
            }
            std::println("baseline written to {}", *options.record_baseline);
        }
        if (options.baseline)
        {
            std::ifstream file{*options.baseline};
            if (!file)
            {
                throw std::invalid_argument{std::format("no baseline file '{}'", *options.baseline)};
            }
            std::uint32_t regressions = 0;
            std::string mode;
            std::uint32_t characters = 0;
            std::uint32_t threads = 0;
            double median = 0.0;
            while (file >> mode >> characters >> threads >> median)
            {
                const std::optional<double> now = find(mode, characters, threads);
                if (!now)
                {
                    continue;
                }
                double best = *now;
                for (std::uint32_t attempt = 0; attempt < options.confirmations && best > median * 1.05; ++attempt)
                {
                    // Measured again: only the adaptive mode is cheap to repeat here; the others keep their first median.
                    if (mode == "adaptive")
                    {
                        best = std::min(best, median_of(adaptive_frame_times(characters, threads)));
                    }
                }
                const double change = (best / median - 1.0) * 100.0;
                std::println("  {:<9} {:>4} characters {:>3} threads: {:.3f} ms against {:.3f} ms ({:+.1f} %) {}", mode, characters, threads, best, median, change,
                             change > 5.0 ? "REGRESSION" : "ok");
                regressions += change > 5.0 ? 1U : 0U;
            }
            if (regressions > 0)
            {
                std::println("{} regression(s) past 5 %", regressions);
                return 1;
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
