// Helpers of the bridge tests (physics data, .gfxanim, .uiatlas): sources cooked into a pack, a manager over it. No #include:
// include it after <gtest/gtest.h> and the imports of std, gfx.assets.import and gfx.tests.assets_support.
#pragma once

namespace gfx::tests
{

using namespace gfx::assets;

/// Cooks @p sources (paths inside @p directory, each with its sidecar beside it) into the pack @p pack (inside it too).
inline auto
cook_into_pack(const ScratchDirectory& directory,
               std::initializer_list<std::string_view> sources,
               std::string_view pack) -> std::vector<CookedAsset>
{
    AssetCooker cooker{CookerDescription{.root = directory.file("")}};
    std::vector<CookedAsset> cooked;
    for (const std::string_view source : sources)
    {
        std::expected<std::vector<CookedAsset>, ImportError> assets = cooker.cook(directory.file(source));
        EXPECT_TRUE(assets) << source << ": " << (assets ? std::string{} : assets.error().message);
        if (assets)
        {
            std::ranges::move(*assets, std::back_inserter(cooked));
        }
    }
    const std::expected<void, ImportError> written = write_asset_pack(cooked, directory.file(pack));
    EXPECT_TRUE(written);
    return cooked;
}

/// Writes @p meta as the sidecar of @p source inside @p directory.
inline void
write_sidecar(const ScratchDirectory& directory,
              std::string_view source,
              const AssetMeta& meta)
{
    write_file(directory.file(std::string{source} + ".meta"), text_bytes(format_meta(meta)));
}

/// A manager over one pack on disk (read through a thread pool, decoded on the manager's own thread).
class PackManager
{
public:
    explicit PackManager(const std::string& pack)
        : m_filesystem{m_io}
    {
        EXPECT_TRUE(m_filesystem.mount({.path = pack, .unbuffered = false}));
        m_source.emplace(m_filesystem);
        m_manager.emplace(AssetManagerDescription{.source = &*m_source});
    }

    PackManager(const PackManager&) = delete;
    auto operator=(const PackManager&) -> PackManager& = delete;

    ~PackManager()
    {
        m_manager.reset();
        m_source.reset();
    }

    [[nodiscard]] auto manager() -> AssetManager&
    {
        return *m_manager;
    }

    /// Mounts another pack at @p priority (above the first: its entries win, as a hot reloader's patch).
    void mount(const std::string& pack,
               std::int32_t priority)
    {
        EXPECT_TRUE(m_filesystem.mount({.path = pack, .priority = priority, .unbuffered = false}));
    }

    /// One pump of the manager.
    void pump()
    {
        m_manager->pump(++m_frame);
    }

    /// Pumps until @p reference is READY or LOAD_FAILED (or a frame limit).
    template<class Type>
    auto settle(const AssetReference<Type>& reference) -> AssetState
    {
        for (std::uint32_t pumped = 0; pumped < 100000; ++pumped)
        {
            const AssetState state = m_manager->state(reference);
            if (state == AssetState::READY || state == AssetState::LOAD_FAILED)
            {
                return state;
            }
            m_manager->pump(++m_frame);
        }
        return m_manager->state(reference);
    }

private:
    ThreadPoolIoBackend m_io{2};
    VirtualFilesystem m_filesystem;
    std::optional<PackAssetSource> m_source{};
    std::optional<AssetManager> m_manager{};
    std::uint64_t m_frame = 0;
};

} // namespace gfx::tests
