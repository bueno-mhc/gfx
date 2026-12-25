#include "vulkan_test.hpp"

import gfx.tests.vulkan_shaders;

namespace
{

using namespace gfx;
using gfx::tests::VulkanDeviceTest;
using gfx::tests::VulkanInstanceTest;
using namespace std::chrono_literals;
namespace shaders = gfx::tests::vulkan_shaders;

auto
contains(std::string_view text,
         std::string_view part) -> bool
{
    return text.find(part) != std::string_view::npos;
}

/// @brief A batch waiting for @p semaphore to reach @p value.
auto
wait_for(const TimelineSemaphore& semaphore,
         std::uint64_t value) -> std::array<TimelineSemaphoreWait, 1>
{
    return {TimelineSemaphoreWait{.semaphore = semaphore.handle(), .value = value}};
}

/// @brief A batch signaling @p value on @p semaphore.
auto
signal_of(const TimelineSemaphore& semaphore,
          std::uint64_t value) -> std::array<TimelineSemaphoreSignal, 1>
{
    return {TimelineSemaphoreSignal{.semaphore = semaphore.handle(), .value = value}};
}

/// @brief A device whose validation layers also check synchronization.
class VulkanSynchronizationValidationTest : public VulkanDeviceTest
{
protected:
    [[nodiscard]] auto validation_features() const -> ValidationFeature override
    {
        return ValidationFeature::SYNCHRONIZATION;
    }

    /// Fills a buffer then copies it into another, with or without the barrier between them.
    void fill_then_copy(bool with_barrier)
    {
        const std::unique_ptr<Buffer> source = m_device->create_buffer(
            {.size = 256, .usage = BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION, .debug_name = "source"});
        const std::unique_ptr<Buffer> destination =
            m_device->create_buffer({.size = 256, .usage = BufferUsage::TRANSFER_DESTINATION, .debug_name = "destination"});
        run([&](GraphicsRecorder& recorder) {
            recorder.fill_buffer(source->handle(), 0, 256, 7);
            if (with_barrier)
            {
                const std::array barriers{buffer_barrier(source->handle(), ResourceState::TRANSFER_DESTINATION,
                                                         ResourceState::TRANSFER_SOURCE)};
                recorder.barrier({.buffer_barriers = barriers});
            }
            const std::array regions{BufferCopyRegion{.size = 256}};
            recorder.copy_buffer(source->handle(), destination->handle(), regions);
        });
    }
};

TEST_F(VulkanSynchronizationValidationTest, AMissingBarrierIsReportedAsAHazard)
{
    if (!m_validation_enabled)
    {
        GTEST_SKIP() << "the validation layers were not found";
    }
    ASSERT_EQ(m_validation_features, ValidationFeature::SYNCHRONIZATION);

    // With the barrier: nothing to report.
    fill_then_copy(true);
    EXPECT_TRUE(take_validation_messages().empty());

    // Without it the copy reads what the fill may still be writing. The ucrt64 layer names the hazard by its identifier in the
    // message, the clang64 one (1.4.350, the tests' layer when installed) in words.
    fill_then_copy(false);
    const std::vector<std::string> messages = take_validation_messages();
    EXPECT_TRUE(std::ranges::any_of(messages,
                                    [](const std::string& message)
                                    {
                                        return contains(message, "SYNC-HAZARD-READ-AFTER-WRITE") ||
                                               contains(message, "READ_AFTER_WRITE hazard detected");
                                    }))
        << (messages.empty() ? std::string{"no message"} : messages.front());
}

/// @brief A device on each GPU of the machine.
class VulkanEveryDeviceTest : public VulkanDeviceTest,
                              public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }
};

struct PatternPush
{
    std::uint32_t image = 0;
    std::uint32_t round = 0;
    std::uint32_t size = 0;
};

struct SampledCopyPush
{
    std::uint32_t image = 0;
    std::uint32_t sampler = 0;
    std::uint32_t target = 0;
    std::uint32_t round = 0;
    std::uint32_t size = 0;
};

TEST_P(VulkanEveryDeviceTest, SampledReadsSeeStorageWritesAfterABarrier)
{
    // Rounds of: a compute pass writes a new pattern into a storage image, a barrier (storage write → sampled read), a compute pass
    // reads the image through the sampler path into the round's part of a buffer, a barrier back (the sampled reads complete
    // before the next write). Every round must read its own pattern, not the previous round's from a cache. Intel's Windows driver
    // read stale texels with the synchronization2 bits VK_ACCESS_2_SHADER_SAMPLED_READ_BIT / SHADER_STORAGE_READ_BIT in the
    // destination (the backend names VK_ACCESS_2_SHADER_READ_BIT instead; render-design.md §E R3).
    constexpr std::uint32_t SIZE = 64;
    constexpr std::uint32_t ROUNDS = 32;
    std::unique_ptr<ShaderModule> pattern_shader = m_device->create_shader_module(shaders::storage_pattern_comp);
    std::unique_ptr<ShaderModule> copy_shader = m_device->create_shader_module(shaders::sampled_copy_comp);
    std::unique_ptr<ComputePipeline> pattern = m_device->create_compute_pipeline({.shader = pattern_shader->handle(), .debug_name = "pattern"});
    std::unique_ptr<ComputePipeline> copy = m_device->create_compute_pipeline({.shader = copy_shader->handle(), .debug_name = "sampled copy"});
    std::unique_ptr<Image> image = m_device->create_image({.format = Format::R8G8B8A8_UNORM,
                                                           .extent = {.width = SIZE, .height = SIZE, .depth = 1},
                                                           .usage = ImageUsage::STORAGE | ImageUsage::SAMPLED,
                                                           .debug_name = "patterns"});
    std::unique_ptr<ImageView> view = m_device->create_image_view({.image = image->handle(), .debug_name = "patterns view"});
    std::unique_ptr<Sampler> sampler = m_device->create_sampler({.magnification_filter = Filter::NEAREST,
                                                                 .minification_filter = Filter::NEAREST,
                                                                 .mipmap_mode = SamplerMipmapMode::NEAREST,
                                                                 .debug_name = "nearest"});
    std::unique_ptr<Buffer> words = m_device->create_buffer({.size = std::uint64_t{ROUNDS} * SIZE * SIZE * sizeof(std::uint32_t),
                                                             .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE,
                                                             .debug_name = "read patterns"});

    run<QueueType::COMPUTE>([&](ComputeRecorder& recorder)
    {
        for (std::uint32_t round = 0; round < ROUNDS; ++round)
        {
            const std::array to_write{image_barrier(image->handle(), round == 0 ? ResourceState::UNDEFINED : ResourceState::COMPUTE_SHADER_SAMPLED_READ,
                                                    ResourceState::COMPUTE_SHADER_STORAGE_WRITE)};
            recorder.barrier({.image_barriers = to_write});
            recorder.bind_pipeline(pattern->handle());
            recorder.push_constants(PatternPush{.image = view->storage_index().value(), .round = round, .size = SIZE});
            recorder.dispatch(SIZE / 8, SIZE / 8);
            const std::array to_read{
                image_barrier(image->handle(), ResourceState::COMPUTE_SHADER_STORAGE_WRITE, ResourceState::COMPUTE_SHADER_SAMPLED_READ)};
            recorder.barrier({.image_barriers = to_read});
            recorder.bind_pipeline(copy->handle());
            recorder.push_constants(SampledCopyPush{.image = view->sampled_index().value(),
                                                    .sampler = sampler->bindless_index().value(),
                                                    .target = words->bindless_index().value(),
                                                    .round = round,
                                                    .size = SIZE});
            recorder.dispatch(SIZE / 8, SIZE / 8);
        }
    });

    const std::vector<std::uint32_t> result =
        read_buffer<std::uint32_t>(*words, std::size_t{ROUNDS} * SIZE * SIZE, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    std::uint32_t wrong = 0;
    std::string first;
    for (std::uint32_t round = 0; round < ROUNDS; ++round)
    {
        for (std::uint32_t y = 0; y < SIZE; ++y)
        {
            for (std::uint32_t x = 0; x < SIZE; ++x)
            {
                std::uint32_t expected = 0;
                for (std::uint32_t component = 0; component < 4; ++component)
                {
                    expected |= ((round * 37 + x * 3 + y * 5 + component * 11) & 255U) << (component * 8);
                }
                const std::uint32_t found = result[(std::size_t{round} * SIZE + y) * SIZE + x];
                if (found != expected)
                {
                    if (wrong == 0)
                    {
                        first = std::format("round {} texel ({}, {}): {:#010x} instead of {:#010x}", round, x, y, found, expected);
                    }
                    ++wrong;
                }
            }
        }
    }
    EXPECT_EQ(wrong, 0U) << "first: " << first;
}

/// @brief A device on each GPU of the machine with synchronization validation.
class VulkanEveryDeviceSynchronizationTest : public VulkanEveryDeviceTest
{
protected:
    [[nodiscard]] auto validation_features() const -> ValidationFeature override
    {
        return ValidationFeature::SYNCHRONIZATION;
    }
};

TEST_P(VulkanEveryDeviceSynchronizationTest, ImagesReusingMemoryAtOtherTimesKeepTheirOwnLayouts)
{
    // Two images of identical descriptions placed in the same memory (ImageCreationOption::ALIASED), used one after the other as a
    // render graph's transients are: each starts UNDEFINED, is written as a storage image, written again as a storage image read
    // and written, then read through the sampler, and is left in its last state when the other starts; each round reads its own
    // contents. (The backend once gave such images VK_IMAGE_CREATE_ALIAS_BIT, which makes them one image with one layout; this
    // sequence did not make validation report it, the renderer's two views did: RendererTest.ViewsOfEveryCullingModeShareAFrame,
    // render-design.md §E R5.)
    constexpr std::uint32_t SIZE = 64;
    constexpr std::uint32_t ROUNDS = 6;
    std::unique_ptr<ShaderModule> pattern_shader = m_device->create_shader_module(shaders::storage_pattern_comp);
    std::unique_ptr<ShaderModule> copy_shader = m_device->create_shader_module(shaders::sampled_copy_comp);
    std::unique_ptr<ComputePipeline> pattern = m_device->create_compute_pipeline({.shader = pattern_shader->handle(), .debug_name = "pattern"});
    std::unique_ptr<ComputePipeline> copy = m_device->create_compute_pipeline({.shader = copy_shader->handle(), .debug_name = "sampled copy"});
    const ImageDescription description{.format = Format::R8G8B8A8_UNORM,
                                       .extent = {.width = SIZE, .height = SIZE, .depth = 1},
                                       .usage = ImageUsage::STORAGE | ImageUsage::SAMPLED,
                                       .options = ImageCreationOption::ALIASED};
    const MemoryRequirements requirements = m_device->memory_requirements(description);
    std::unique_ptr<DeviceMemory> memory =
        m_device->allocate_memory({.size = requirements.size, .memory_type_bits = requirements.memory_type_bits, .debug_name = "shared memory"});
    std::array<std::unique_ptr<Image>, 2> images{};
    std::array<std::unique_ptr<ImageView>, 2> views{};
    for (std::size_t index = 0; index < images.size(); ++index)
    {
        ImageDescription placed = description;
        placed.placement = MemoryPlacement{.memory = memory->handle(), .offset = 0};
        placed.debug_name = index == 0 ? "first image" : "second image";
        images[index] = m_device->create_image(placed);
        views[index] = m_device->create_image_view({.image = images[index]->handle(), .debug_name = placed.debug_name});
    }
    std::unique_ptr<Sampler> sampler = m_device->create_sampler({.magnification_filter = Filter::NEAREST,
                                                                 .minification_filter = Filter::NEAREST,
                                                                 .mipmap_mode = SamplerMipmapMode::NEAREST,
                                                                 .debug_name = "nearest"});
    std::unique_ptr<Buffer> words = m_device->create_buffer({.size = std::uint64_t{ROUNDS} * SIZE * SIZE * sizeof(std::uint32_t),
                                                             .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE,
                                                             .debug_name = "read patterns"});
    // Rounds alternate between the images in one command buffer, as a graph's chunk records them: written, written again as a
    // storage image read and written (GENERAL to GENERAL), then sampled.
    const auto record_rounds = [&](ComputeRecorder& recorder)
    {
        for (std::uint32_t round = 0; round < ROUNDS; ++round)
        {
            const std::size_t index = round % 2;
            const ImageHandle image = images[index]->handle();
            const std::array to_write{image_barrier(image, ResourceState::UNDEFINED, ResourceState::COMPUTE_SHADER_STORAGE_WRITE)};
            recorder.barrier({.image_barriers = to_write});
            recorder.bind_pipeline(pattern->handle());
            recorder.push_constants(PatternPush{.image = views[index]->storage_index().value(), .round = round + 100, .size = SIZE});
            recorder.dispatch(SIZE / 8, SIZE / 8);
            const std::array to_rewrite{
                image_barrier(image, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE)};
            recorder.barrier({.image_barriers = to_rewrite});
            recorder.push_constants(PatternPush{.image = views[index]->storage_index().value(), .round = round, .size = SIZE});
            recorder.dispatch(SIZE / 8, SIZE / 8);
            const std::array to_read{
                image_barrier(image, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE, ResourceState::COMPUTE_SHADER_SAMPLED_READ)};
            recorder.barrier({.image_barriers = to_read});
            recorder.bind_pipeline(copy->handle());
            recorder.push_constants(SampledCopyPush{.image = views[index]->sampled_index().value(),
                                                    .sampler = sampler->bindless_index().value(),
                                                    .target = words->bindless_index().value(),
                                                    .round = round,
                                                    .size = SIZE});
            recorder.dispatch(SIZE / 8, SIZE / 8);
            // The sampled reads end before the next round writes the shared memory.
            const std::array done{GlobalMemoryBarrier{.source_stages = PipelineStage::COMPUTE_SHADER,
                                                      .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                                      .destination_stages = PipelineStage::COMPUTE_SHADER,
                                                      .destination_access = MemoryAccess::SHADER_STORAGE_WRITE | MemoryAccess::SHADER_SAMPLED_READ}};
            recorder.barrier({.memory_barriers = done});
        }
    };
    // Twice, as a graph's frames repeat (the images keep their last layouts in between).
    run<QueueType::COMPUTE>(record_rounds);
    run<QueueType::COMPUTE>(record_rounds);

    const std::vector<std::uint32_t> result =
        read_buffer<std::uint32_t>(*words, std::size_t{ROUNDS} * SIZE * SIZE, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    std::uint32_t wrong = 0;
    for (std::uint32_t round = 0; round < ROUNDS; ++round)
    {
        for (std::uint32_t texel = 0; texel < SIZE * SIZE; ++texel)
        {
            const std::uint32_t x = texel % SIZE;
            const std::uint32_t y = texel / SIZE;
            std::uint32_t expected = 0;
            for (std::uint32_t component = 0; component < 4; ++component)
            {
                expected |= ((round * 37 + x * 3 + y * 5 + component * 11) & 255U) << (component * 8);
            }
            wrong += result[std::size_t{round} * SIZE * SIZE + texel] != expected ? 1U : 0U;
        }
    }
    EXPECT_EQ(wrong, 0U);
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         VulkanEveryDeviceTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(VulkanEveryDeviceTest);
INSTANTIATE_TEST_SUITE_P(Gpu,
                         VulkanEveryDeviceSynchronizationTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(VulkanEveryDeviceSynchronizationTest);

TEST_F(VulkanInstanceTest, ValidationFeaturesNeedTheValidation)
{
    try
    {
        (void)create_instance(BackendKind::VULKAN, {.enable_validation = false, .validation_features = ValidationFeature::SYNCHRONIZATION});
        FAIL() << "validation features without the validation were accepted";
    }
    catch (const InvalidUsageError& error)
    {
        EXPECT_TRUE(contains(error.what(), "validation_features (SYNCHRONIZATION) are set without enable_validation")) << error.what();
    }
}

TEST_F(VulkanDeviceTest, FencesAreSignaledBySubmissionsAndReset)
{
    std::unique_ptr<Fence> signaled = m_device->create_fence({.signaled = true, .debug_name = "signaled"});
    EXPECT_TRUE(signaled->is_signaled());
    EXPECT_EQ(signaled->wait(0ns), WaitStatus::SIGNALED);
    signaled->reset();
    EXPECT_FALSE(signaled->is_signaled());
    EXPECT_EQ(signaled->wait(0ns), WaitStatus::TIMEOUT);

    // A submission signals it when it completes.
    m_device->queue(QueueType::GRAPHICS).submit({}, signaled->handle());
    EXPECT_EQ(signaled->wait(), WaitStatus::SIGNALED);
    EXPECT_TRUE(signaled->is_signaled());
}

TEST_F(VulkanDeviceTest, TimelineSemaphoresAreSignaledByTheCpuAndByQueues)
{
    std::unique_ptr<TimelineSemaphore> timeline = m_device->create_timeline_semaphore({.initial_value = 5, .debug_name = "timeline"});
    EXPECT_EQ(timeline->value(), 5U);
    timeline->signal(6);
    EXPECT_EQ(timeline->value(), 6U);
    EXPECT_THROW(timeline->signal(6), InvalidUsageError);
    EXPECT_EQ(timeline->wait(6), WaitStatus::SIGNALED);
    EXPECT_EQ(timeline->wait(7, 1ms), WaitStatus::TIMEOUT);

    // A queue signals it.
    const std::array signals{TimelineSemaphoreSignal{.semaphore = timeline->handle(), .value = 10}};
    const std::array batches{SubmitDescription{.timeline_signals = signals}};
    m_device->queue(QueueType::GRAPHICS).submit(batches);
    EXPECT_EQ(timeline->wait(10, 5s), WaitStatus::SIGNALED);
}

TEST_F(VulkanDeviceTest, QueuesWaitOnTimelineValuesSignaledElsewhere)
{
    // The compute queue waits for value 20 (signaled by the CPU later), then signals 21.
    std::unique_ptr<TimelineSemaphore> timeline = m_device->create_timeline_semaphore({.debug_name = "cross queue"});
    const std::array waits{TimelineSemaphoreWait{.semaphore = timeline->handle(), .value = 20}};
    const std::array signals{TimelineSemaphoreSignal{.semaphore = timeline->handle(), .value = 21}};
    const std::array batches{SubmitDescription{.timeline_waits = waits, .timeline_signals = signals}};
    m_device->queue(QueueType::COMPUTE).submit(batches);
    EXPECT_EQ(timeline->wait(21, 10ms), WaitStatus::TIMEOUT);

    // The GPU proceeds once the value is reached.
    timeline->signal(20);
    EXPECT_EQ(timeline->wait(21, 5s), WaitStatus::SIGNALED);
}

TEST_F(VulkanDeviceTest, BinarySemaphoresChainSubmissionsAcrossQueues)
{
    std::unique_ptr<Semaphore> semaphore = m_device->create_semaphore({.debug_name = "graphics to compute"});
    std::unique_ptr<Fence> fence = m_device->create_fence({});
    const std::array signal{SemaphoreSignal{.semaphore = semaphore->handle()}};
    const std::array first{SubmitDescription{.signals = signal}};
    m_device->queue(QueueType::GRAPHICS).submit(first);
    const std::array wait{SemaphoreWait{.semaphore = semaphore->handle(), .stages = PipelineStage::COMPUTE_SHADER}};
    const std::array second{SubmitDescription{.waits = wait}};
    m_device->queue(QueueType::COMPUTE).submit(second, fence->handle());
    EXPECT_EQ(fence->wait(5s), WaitStatus::SIGNALED);
}

TEST_F(VulkanDeviceTest, DeletionsWaitForEveryQueue)
{
    // Needs two native queues (with one, the blocked submission would hold the graphics work back too).
    if (queues_share_hardware(QueueType::COMPUTE, QueueType::GRAPHICS))
    {
        GTEST_SKIP() << "the graphics and compute queues share one native queue on this device";
    }

    // The compute queue is held back by a timeline value the CPU has not signaled yet.
    std::unique_ptr<TimelineSemaphore> gate = m_device->create_timeline_semaphore({.debug_name = "gate"});
    const std::array waits{TimelineSemaphoreWait{.semaphore = gate->handle(), .value = 1}};
    const std::array batches{SubmitDescription{.timeline_waits = waits}};
    m_device->queue(QueueType::COMPUTE).submit(batches);
    m_device->queue(QueueType::GRAPHICS).submit({});

    // A deletion enqueued now waits for both queues.
    bool deleted = false;
    m_device->deleter().enqueue([&deleted] { deleted = true; });
    m_device->queue(QueueType::GRAPHICS).wait_idle();
    m_device->deleter().collect();
    EXPECT_FALSE(deleted) << "the compute queue has not completed its submission";
    EXPECT_EQ(m_device->deleter().pending_count(), 1U);

    gate->signal(1);
    m_device->queue(QueueType::COMPUTE).wait_idle();
    m_device->deleter().collect();
    EXPECT_TRUE(deleted);
}

TEST_F(VulkanDeviceTest, SignalsQueuedBehindTheirOwnWaitAreRefused)
{
    // The queue stalls on a value nothing has signaled yet.
    std::unique_ptr<TimelineSemaphore> gate = m_device->create_timeline_semaphore({.debug_name = "gate"});
    Queue& queue = m_device->queue(QueueType::GRAPHICS);
    const auto waits = wait_for(*gate, 1);
    queue.submit(std::array{SubmitDescription{.timeline_waits = waits}});

    // A signal submitted behind that wait could never run.
    const auto signals = signal_of(*gate, 1);
    try
    {
        queue.submit(std::array{SubmitDescription{.timeline_signals = signals}});
        FAIL() << "submit must throw";
    }
    catch (const InvalidUsageError& error)
    {
        EXPECT_TRUE(contains(error.what(), "timeline semaphore 'gate' to reach 1")) << error.what();
        EXPECT_TRUE(contains(error.what(), "GPU deadlock")) << error.what();
    }

    // Once the CPU reached the value, the queue runs again and later signals are accepted.
    gate->signal(1);
    const auto later = signal_of(*gate, 2);
    queue.submit(std::array{SubmitDescription{.timeline_signals = later}});
    EXPECT_EQ(gate->wait(2, 5s), WaitStatus::SIGNALED);
}

TEST_F(VulkanDeviceTest, WaitsAndSignalsInOneSubmissionAreCheckedInBatchOrder)
{
    // A later batch waiting for an earlier batch's signal is fine; the reverse order is refused.
    std::unique_ptr<TimelineSemaphore> timeline = m_device->create_timeline_semaphore({.debug_name = "batches"});
    Queue& queue = m_device->queue(QueueType::GRAPHICS);
    const auto signal_one = signal_of(*timeline, 1);
    const auto wait_one = wait_for(*timeline, 1);
    queue.submit(std::array{SubmitDescription{.timeline_signals = signal_one}, SubmitDescription{.timeline_waits = wait_one}});
    EXPECT_EQ(timeline->wait(1, 5s), WaitStatus::SIGNALED);

    const auto wait_two = wait_for(*timeline, 2);
    const auto signal_two = signal_of(*timeline, 2);
    EXPECT_THROW(queue.submit(std::array{SubmitDescription{.timeline_waits = wait_two}, SubmitDescription{.timeline_signals = signal_two}}),
                 InvalidUsageError);

    // Nothing of the refused submission reached the GPU: the queue still runs.
    queue.submit(std::array{SubmitDescription{.timeline_signals = signal_two}});
    EXPECT_EQ(timeline->wait(2, 5s), WaitStatus::SIGNALED);
}

TEST_F(VulkanInstanceTest, QueuesSharingAHardwareQueueRefuseWaitsSubmittedBeforeTheirSignals)
{
    // One more graphics queue than the family has: the last one runs on the first one's hardware queue.
    PhysicalDevice& device = physical_device();
    const std::array queues{QueueRequest{.type = QueueType::GRAPHICS, .count = 40}};
    std::unique_ptr<Device> logical = device.create_device({.queues = queues});
    Queue& first = logical->queue(QueueType::GRAPHICS, 0);
    Queue& sharing = logical->queue(QueueType::GRAPHICS, device.queue_families()[first.family_index()].queue_count);
    std::unique_ptr<TimelineSemaphore> handoff = logical->create_timeline_semaphore({.debug_name = "handoff"});

    // The first queue waits for a value the other is to signal: refused, both run on one hardware queue.
    const auto wait_one = wait_for(*handoff, 1);
    first.submit(std::array{SubmitDescription{.timeline_waits = wait_one}});
    const auto signal_one = signal_of(*handoff, 1);
    try
    {
        sharing.submit(std::array{SubmitDescription{.timeline_signals = signal_one}});
        FAIL() << "submit must throw";
    }
    catch (const BackendCapabilityError& error)
    {
        EXPECT_TRUE(contains(error.what(), std::format("'{}' waits", first.debug_name()))) << error.what();
        EXPECT_TRUE(contains(error.what(), "same hardware queue")) << error.what();
    }

    // Signaling first is always safe.
    handoff->signal(1);
    const auto signal_two = signal_of(*handoff, 2);
    const auto wait_two = wait_for(*handoff, 2);
    sharing.submit(std::array{SubmitDescription{.timeline_signals = signal_two}});
    first.submit(std::array{SubmitDescription{.timeline_waits = wait_two}});
    first.wait_idle();
    EXPECT_EQ(handoff->value(), 2U);
}

TEST_F(VulkanDeviceTest, EventsAreSetAndResetByTheCpu)
{
    std::unique_ptr<Event> event = m_device->create_event({.debug_name = "event"});
    EXPECT_FALSE(event->is_set());
    event->set();
    EXPECT_TRUE(event->is_set());
    event->reset();
    EXPECT_FALSE(event->is_set());
}

TEST_F(VulkanDeviceTest, QueryPoolsReportUnwrittenQueriesAsUnavailable)
{
    std::unique_ptr<QueryPool> timestamps = m_device->create_query_pool({.type = QueryType::TIMESTAMP, .count = 4, .debug_name = "times"});
    EXPECT_EQ(timestamps->type(), QueryType::TIMESTAMP);
    EXPECT_EQ(timestamps->count(), 4U);
    std::array<std::uint64_t, 4> values{};
    EXPECT_FALSE(timestamps->results(0, values, false));
    std::array<std::uint64_t, 2> too_many{};
    EXPECT_THROW((void)timestamps->results(3, too_many, false), InvalidUsageError);

    if (m_device->physical_device().supports(DeviceFeature::PIPELINE_STATISTICS_QUERY))
    {
        std::unique_ptr<QueryPool> statistics = m_device->create_query_pool({
            .type = QueryType::PIPELINE_STATISTICS,
            .count = 2,
            .statistics = PipelineStatistic::VERTEX_SHADER_INVOCATIONS | PipelineStatistic::FRAGMENT_SHADER_INVOCATIONS,
        });
        std::array<std::uint64_t, 3> odd{};
        EXPECT_THROW((void)statistics->results(0, odd, false), InvalidUsageError);
        std::array<std::uint64_t, 4> two_queries{};
        EXPECT_FALSE(statistics->results(0, two_queries, false));
    }
    EXPECT_THROW((void)m_device->create_query_pool({.type = QueryType::OCCLUSION, .count = 0}), InvalidUsageError);
}

TEST_F(VulkanDeviceTest, SubmittingStaleHandlesIsAnError)
{
    std::unique_ptr<Fence> fence = m_device->create_fence({});
    const FenceHandle stale = fence->handle();
    fence.reset();
    EXPECT_THROW(m_device->queue(QueueType::GRAPHICS).submit({}, stale), InvalidHandleError);
}

} // namespace
