// The registry: plugins tried by their probes (newest first), then by extension; files read whole.
module gfx.animation.import;

import std;

namespace gfx::animation
{

auto
ImporterRegistry::with_builtins() -> ImporterRegistry
{
    ImporterRegistry registry;
    registry.register_plugin(make_assimp_importer());
    registry.register_plugin(make_fbx_importer());
    registry.register_plugin(make_gltf_importer());
    return registry;
}

void
ImporterRegistry::register_plugin(std::unique_ptr<ImporterPlugin> plugin)
{
    m_plugins.insert(m_plugins.begin(), std::move(plugin));
}

auto
ImporterRegistry::find(const std::filesystem::path& path,
                       std::span<const std::byte> head) const noexcept -> const ImporterPlugin*
{
    // A probe that recognizes the bytes wins; else the extension.
    for (const std::unique_ptr<ImporterPlugin>& plugin : m_plugins)
    {
        if (plugin->probe(head))
        {
            return plugin.get();
        }
    }
    std::string extension = path.extension().string();
    std::ranges::transform(extension, extension.begin(), [](char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
    for (const std::unique_ptr<ImporterPlugin>& plugin : m_plugins)
    {
        if (std::ranges::contains(plugin->extensions(), std::string_view{extension}))
        {
            return plugin.get();
        }
    }
    return nullptr;
}

auto
ImporterRegistry::find_named(std::string_view name) const noexcept -> const ImporterPlugin*
{
    for (const std::unique_ptr<ImporterPlugin>& plugin : m_plugins)
    {
        if (plugin->name() == name)
        {
            return plugin.get();
        }
    }
    return nullptr;
}

auto
ImporterRegistry::plugins() const noexcept -> std::span<const std::unique_ptr<ImporterPlugin>>
{
    return m_plugins;
}

auto
import_scene(const ImporterRegistry& registry,
             const ImportSource& source) -> std::expected<ImportedScene, ImportError>
{
    const ImporterPlugin* plugin = registry.find(source.path, source.bytes.first(std::min<std::size_t>(source.bytes.size(), 4096)));
    if (plugin == nullptr)
    {
        return std::unexpected{ImportError{.source = source.path.string(),
                                           .problem = "no importer reads this file",
                                           .suggestion = "use glTF 2.0, FBX, OBJ, BVH, Collada or another format assimp reads, or register a plugin for its format"}};
    }
    return plugin->import(source);
}

auto
import_file(const ImporterRegistry& registry,
            const std::filesystem::path& path) -> std::expected<ImportedScene, ImportError>
{
    std::ifstream file{path, std::ios::binary};
    if (!file)
    {
        return std::unexpected{ImportError{.source = path.string(), .problem = "the file cannot be opened"}};
    }
    std::vector<char> characters{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    const std::span<const std::byte> bytes = std::as_bytes(std::span{characters});
    return import_scene(registry, {.path = path, .bytes = bytes});
}

} // namespace gfx::animation
