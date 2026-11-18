// The animation library's foundations: enumerations spelled and parsed by the core machinery, handles and identifiers
// (literals hashed as names are, kinds kept apart), errors in the core hierarchy listing every problem, and the log
// records the library writes.
#include <gtest/gtest.h>

import std;
import gfx.animation;

namespace
{

using namespace gfx::animation;
using namespace gfx::animation::literals;

TEST(AnimationFoundationsTest, EnumerationsAreSpelledAndParsed)
{
    EXPECT_EQ(gfx::to_string(AnimationSubsystem::INVERSE_KINEMATICS), "INVERSE_KINEMATICS");
    EXPECT_EQ(gfx::from_string<AssetProblem>("MALFORMED_SECTION"), AssetProblem::MALFORMED_SECTION);
    EXPECT_EQ(gfx::ENUMERATOR_COUNT<AnimationAssetSection>, 5U);
    EXPECT_EQ(std::to_underlying(AnimationAssetSection::SKELETONS), 1U) << "values stored in files never change";
    EXPECT_EQ(std::format("{}", AssetVerification::CHECKSUMS), "CHECKSUMS");
}

TEST(AnimationFoundationsTest, IdentifiersHashNamesAsTheFormatStoresThem)
{
    static_assert("foot_l"_joint == JointName::from_name("foot_l"));
    static_assert("foot_l"_joint != "foot_r"_joint);
    static_assert("foot_l"_joint.value() == gfx::name_hash("foot_l"));
    static_assert(!std::equality_comparable_with<JointName, ParameterName>, "identifier kinds do not mix");
    static_assert(AnimationHandle<SkeletonHandle> && !AnimationHandle<int>);
    static_assert(AnimationIdentifier<CurveName>);
    EXPECT_EQ(std::format("{}", "speed"_parameter).substr(0, 10), "Parameter(");
}

TEST(AnimationFoundationsTest, ErrorsNameTheSubsystemAndListEveryProblem)
{
    try
    {
        throw AnimationError({.subsystem = AnimationSubsystem::GRAPH,
                              .operation = "make_animation_graph",
                              .problems = {"state 'jump' is unreachable", "parameter 'speed' is unknown"},
                              .suggestion = "add a transition into 'jump'"});
    }
    catch (const AnimationError& error)
    {
        const std::string_view message = error.what();
        EXPECT_TRUE(message.starts_with("[gfx::animation::GRAPH] make_animation_graph: the description has 2 problems:")) << message;
        EXPECT_NE(message.find("\n    state 'jump' is unreachable\n    parameter 'speed' is unknown"), std::string_view::npos) << message;
        EXPECT_NE(message.find("\n  Suggestion: add a transition into 'jump'"), std::string_view::npos) << message;
        EXPECT_EQ(error.subsystem(), AnimationSubsystem::GRAPH);
        EXPECT_EQ(error.problems().size(), 2U);
        EXPECT_TRUE(error.backend() == AnimationSubsystem::GRAPH);
    }
}

TEST(AnimationFoundationsTest, CapabilityGapsAreTheCoreBackendCapabilityError)
{
    try
    {
        throw_unsupported(AnimationSubsystem::GPU_RESOLVER, "GpuAnimationResolver::GpuAnimationResolver", "storage buffer range",
                          "the device's storage buffers are smaller than the vertex pool", "lower maximum_skinned_vertices");
    }
    catch (const gfx::BackendCapabilityError& error)
    {
        const std::string_view message = error.what();
        EXPECT_TRUE(message.starts_with("[gfx::animation::GPU_RESOLVER]")) << message;
        EXPECT_NE(message.find("storage buffer range"), std::string_view::npos) << message;
    }
}

} // namespace
