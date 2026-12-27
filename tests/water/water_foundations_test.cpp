// The water library's foundations: its enumerations' names, its handles, its errors, and what a device that cannot simulate water
// is told.
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.tests.fake_backend;
import gfx.water;

namespace
{

using namespace gfx::water;

TEST(WaterEnumerationsTest, EveryEnumeratorIsSpelledAndParsed)
{
    const auto check = []<class Enumeration>(Enumeration) {
        for (const auto& [value, name] : gfx::EnumerationTraits<Enumeration>::NAMES)
        {
            EXPECT_EQ(gfx::to_string(value), name);
            EXPECT_EQ(gfx::from_string<Enumeration>(name), value) << name;
        }
    };
    check(WaterSubsystem{});
    check(WaterRegionMode{});
    check(WaterBoundaryKind{});
    check(WaterFlux{});
    check(WaterDebugView{});
    check(WaterCellClass{});
    EXPECT_EQ(std::format("{}", WaterRegionMode::RIVER), "RIVER");
}

TEST(WaterHandlesTest, HandlesOfDifferentKindsDifferAndNameTheirKind)
{
    static_assert(!std::is_same_v<WaterRegionHandle, WaterBoundaryHandle> && !std::is_same_v<WaterBoundaryHandle, WaterObstacleHandle>);
    EXPECT_FALSE(WaterObstacleHandle{}.is_valid());
    EXPECT_NE(std::format("{}", WaterObstacleHandle{}).find("WaterObstacle"), std::string::npos) << std::format("{}", WaterObstacleHandle{});
}

TEST(WaterErrorsTest, ErrorsNameTheSubsystemTheOperationTheProblemAndWhatToDo)
{
    const WaterError error{{.operation = "Water::fill", .problem = "a level of nan m", .suggestion = "give finite values"}};
    const std::string_view message = error.what();
    EXPECT_TRUE(message.starts_with("[gfx::water::SIMULATION] Water::fill: a level of nan m")) << message;
    EXPECT_NE(message.find("Suggestion: give finite values"), std::string_view::npos) << message;
    EXPECT_NE(message.find("water_foundations_test.cpp"), std::string_view::npos) << message;
    EXPECT_EQ(error.subsystem(), WaterSubsystem::SIMULATION);
    EXPECT_EQ(error.problem(), "a level of nan m");
    EXPECT_EQ(error.suggestion(), "give finite values");
    EXPECT_NE(dynamic_cast<const gfx::Error*>(&error), nullptr);
}

TEST(WaterCapabilityTest, ADeviceThatDoesNotComputeIsRefused)
{
    gfx::tests::FakePhysicalDevice physical_device{gfx::PhysicalDeviceType::DISCRETE_GPU};
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({});
    try
    {
        const WaterSimulation simulation{*device};
        ADD_FAILURE() << "a device without compute was accepted";
    }
    catch (const gfx::BackendCapabilityError& error)
    {
        const std::string_view message = error.what();
        EXPECT_NE(message.find("[gfx::water::SIMULATION]"), std::string_view::npos) << message;
        EXPECT_NE(message.find("the device made on 'fake DISCRETE_GPU' has no queue that computes"), std::string_view::npos) << message;
        EXPECT_NE(message.find("request a COMPUTE queue"), std::string_view::npos) << message;
    }
}

} // namespace
