// The water examples' shared user interface (water_interface.cppm).
module physics_sandbox.water_interface;

import std;
import gfx;
import gfx.ui;
import gfx.physics.gpu_xpbd;
import physics_sandbox.scene;

namespace physics_sandbox
{

namespace physics = gfx::physics;
namespace gpu = gfx::physics::gpu_xpbd;

auto
upper(std::string_view name) -> std::string
{
    std::string result{name};
    std::ranges::transform(result, result.begin(), [](char character) { return static_cast<char>(std::toupper(static_cast<unsigned char>(character))); });
    return result;
}

auto
parse_views(std::string_view list) -> std::optional<WaterDebugView>
{
    if (list == "all")
    {
        return every_view();
    }
    WaterDebugView views = WaterDebugView::NONE;
    for (const auto part : list | std::views::split(','))
    {
        const std::optional<WaterDebugView> view = gfx::from_string<WaterDebugView>(upper(std::string_view{part.begin(), part.end()}));
        if (!view)
        {
            std::println(std::cerr, "unknown view '{}' (the names of WaterDebugView, separated by commas, or all)", std::string_view{part.begin(), part.end()});
            return std::nullopt;
        }
        views |= *view;
    }
    return views;
}

auto
choose_format(const gfx::SurfaceSupport& support) -> gfx::Format
{
    constexpr gfx::SurfaceFormat PREFERRED{.format = gfx::Format::B8G8R8A8_SRGB, .color_space = gfx::ColorSpace::SRGB_NONLINEAR};
    if (std::ranges::contains(support.formats, PREFERRED))
    {
        return PREFERRED.format;
    }
    const auto found = std::ranges::find(support.formats, gfx::ColorSpace::SRGB_NONLINEAR, &gfx::SurfaceFormat::color_space);
    return found != support.formats.end() ? found->format : gfx::Format::B8G8R8A8_SRGB;
}

void
write_capture(const std::string& path,
              std::span<const std::uint32_t> pixels,
              gfx::Extent extent,
              bool blue_first)
{
    std::ofstream file{path, std::ios::binary};
    file << "P6\n" << extent.width << ' ' << extent.height << "\n255\n";
    std::vector<char> row(std::size_t{extent.width} * 3);
    for (std::uint32_t y = 0; y < extent.height; ++y)
    {
        for (std::uint32_t x = 0; x < extent.width; ++x)
        {
            const std::uint32_t pixel = pixels[std::size_t{y} * extent.width + x];
            const auto first = static_cast<char>(pixel & 0xFFU);
            const auto second = static_cast<char>((pixel >> 8U) & 0xFFU);
            const auto third = static_cast<char>((pixel >> 16U) & 0xFFU);
            row[std::size_t{x} * 3] = blue_first ? third : first;
            row[std::size_t{x} * 3 + 1] = second;
            row[std::size_t{x} * 3 + 2] = blue_first ? first : third;
        }
        file.write(row.data(), static_cast<std::streamsize>(row.size()));
    }
}

auto
bodies_stirring(const Scene& scene,
                const gfx::water::Water& water) -> std::vector<physics::RigidBodyHandle>
{
    constexpr float STIRRING = 0.25F; // m/s
    std::vector<physics::RigidBodyHandle> found;
    for (const gfx::water::WaterBodyState& in_water : water.bodies())
    {
        if (const SceneBody* body = scene.find(in_water.body); body != nullptr)
        {
            const gfx::Vector3 velocity = body->body->state().linear_velocity;
            if (gfx::length(velocity - gfx::Vector3{in_water.water_velocity.x, 0.0F, in_water.water_velocity.z}) > STIRRING)
            {
                found.push_back(in_water.body);
            }
        }
    }
    return found;
}

auto
middle_and_high(std::vector<float> values) -> std::pair<float, float>
{
    if (values.empty())
    {
        return {};
    }
    std::ranges::sort(values);
    return {values[values.size() / 2], values[values.size() * 95 / 100]};
}

void
water_figures(gfx::ui::UiFrame& frame,
              const Scene& scene,
              const gfx::water::Water& water,
              const WaterRecord& record,
              double frame_seconds,
              std::string_view device)
{
    const gfx::water::WaterStatistics figures = water.statistics();
    const physics::StepStatistics step = scene.statistics();
    const std::array<float, PLOTTED_STEPS> milliseconds = record.water_milliseconds();
    frame.text_unformatted(device);
    frame.text("frame {:.2f} ms ({:.0f} a second), {} steps dropped", frame_seconds * 1000.0, frame_seconds > 0.0 ? 1.0 / frame_seconds : 0.0, scene.dropped_steps());
    const std::string overlay = std::format("{:.2f} ms of the GPU's, {:.2f} at most", milliseconds.back(), std::ranges::max(milliseconds));
    frame.plot_lines("water", milliseconds, {.overlay = overlay, .minimum = 0.0F, .size = {.x = 260, .y = 34}});
    frame.text("{} tiles ({} / {} / {} / {} by level), {} wet cells", figures.active_tiles, figures.level_tiles[0], figures.level_tiles[1], figures.level_tiles[2], figures.level_tiles[3],
               figures.wet_cells);
    frame.text("{} updates a substep of {:.2f} ms, CFL number {:.2f}, {:.1f} m/s at most", figures.updates_per_substep, figures.update_seconds * 1000.0F, figures.cfl, figures.maximum_speed);
    frame.text("{:.1f} m3, {} bodies displace {:.2f} m3; {} obstacles", figures.volume, figures.bodies, figures.displaced_volume, figures.obstacles);
    frame.text("bodies {} ({} awake), contact points {}", step.rigid_bodies, step.awake_bodies, step.contacts);
    const double missing = figures.volume > 0.0 ? record.unexplained() / figures.volume : 0.0;
    if (std::abs(missing) > TOLD_DRIFT || figures.non_finite_cells > 0)
    {
        frame.text_colored({.red = 1.0F, .green = 0.35F, .blue = 0.3F}, "the water is not kept: {:+.3f} % unexplained, {} cells are not numbers", missing * 100.0, figures.non_finite_cells);
    }
}

void
debug_views_section(gfx::ui::UiFrame& frame,
                    const gfx::water::Water& water,
                    const WaterRecord& record,
                    bool& shows_views,
                    WaterDebugView& views)
{
    const gfx::water::WaterStatistics figures = water.statistics();
    const gfx::water::WaterDebugData debug = water.debug_data();
    if (frame.collapsing_header("Debug views", shows_views ? gfx::ui::TreeNodeFlag::DEFAULT_OPEN : gfx::ui::TreeNodeFlag::NONE))
    {
        static_cast<void>(frame.checkbox("show the views (V)", shows_views));
        frame.same_line();
        if (frame.button("none"))
        {
            views = WaterDebugView::NONE;
        }
        for (const ViewGroup& group : VIEW_GROUPS)
        {
            frame.separator_text(group.name);
            for (std::size_t index = 0; index < group.views.size(); ++index)
            {
                const auto& [view, name] = group.views[index];
                if (index % 3 != 0)
                {
                    frame.same_line(static_cast<float>(index % 3) * 130.0F);
                }
                bool shown = (views & view) != WaterDebugView::NONE;
                if (frame.checkbox(name, shown))
                {
                    views = shown ? views | view : views & ~view;
                }
            }
        }
        frame.text_unformatted("* colors the surface: the first of them that is on");
        if (debug.heatmap != WaterDebugView::NONE)
        {
            frame.text("{}: {:.4g} to {:.4g}", debug.heatmap, debug.heat_minimum, debug.heat_maximum);
        }
        if ((debug.views & WaterDebugView::WELL_BALANCED_RESIDUAL) != WaterDebugView::NONE)
        {
            frame.text("the depth of water at rest changes by {:.2g} m/s at most", debug.rest_residual);
        }
        if ((debug.views & WaterDebugView::LEVEL_SEAM_FLUX) != WaterDebugView::NONE)
        {
            frame.text("the two sides of a seam differ by {:.2g} m2/s at most", debug.seam_imbalance);
        }
        if ((debug.views & WaterDebugView::MASS_CONSERVATION) != WaterDebugView::NONE)
        {
            const std::array<float, PLOTTED_STEPS> changes = record.volume_changes();
            const std::string last = std::format("{:+.1f} l in the last step", changes.back());
            frame.plot_lines("volume", changes, {.overlay = last, .size = {.x = 260, .y = 34}});
            frame.text("through the boundaries {:+.1f} l; unexplained so far {:+.3f} l", figures.boundary_volume * 1000.0, record.unexplained() * 1000.0);
        }
        if ((debug.views & (WaterDebugView::SUBMERGED_VOLUME | WaterDebugView::ADDED_MASS | WaterDebugView::BUOYANCY_FORCES)) != WaterDebugView::NONE)
        {
            for (const gfx::water::WaterBodyState& body : water.bodies() | std::views::take(8))
            {
                frame.text("{}: {:3.0f} % under water, {:7.0f} N, {:5.0f} kg of water with it", body.body, body.submerged_share * 100.0F, gfx::length(body.force), body.added_mass);
            }
        }
    }
}

void
coupling_section(gfx::ui::UiFrame& frame,
                 gfx::water::WaterCoupling& coupling,
                 float& time_scale)
{
    if (frame.collapsing_header("Bodies in the water"))
    {
                static_cast<void>(frame.slider("water's density", coupling.density, 300.0F, 3000.0F, "{:.0f} kg/m3"));
        static_cast<void>(frame.slider("lift", coupling.buoyancy, 0.0F, 2.0F, "{:.2f}"));
        static_cast<void>(frame.slider("drag", coupling.drag, 0.0F, 4.0F, "{:.2f}"));
        static_cast<void>(frame.slider("added mass", coupling.added_mass, 0.0F, 4.0F, "{:.2f}"));
        static_cast<void>(frame.slider("damping", coupling.damping, 0.0F, 1.0F, "{:.2f}"));
        static_cast<void>(frame.slider("time", time_scale, 0.05F, 2.0F, "{:.2f}x", gfx::ui::SliderFlag::LOGARITHMIC));
    }
}

} // namespace physics_sandbox
