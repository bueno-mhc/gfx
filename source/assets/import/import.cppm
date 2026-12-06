/// @file import.cppm
/// @brief `import gfx.assets.import;` — the asset libraries' import side (tools only, never linked into applications): the
///        importer interface and its context, the intermediate representations, the registry choosing importers, the
///        adapters over permissively licensed libraries, cooking into the runtime's formats (docs/asset-manager-design.md
///        §5) including virtual textures cooked row band by row band and virtualized geometry (cluster hierarchies streamed in pages), and hot reload for development builds (FileWatcher, AssetHotReloader). Re-exports the asset runtime (its types are what cooking produces).
export module gfx.assets.import;

export import gfx.assets;
export import :context;
export import :imported;
export import :importer;
export import :registry;
export import :adapters;
export import :cook;
export import :meta;
export import :cache;
export import :cooker;
export import :watcher;
export import :hot_reload;
export import :virtual_texture;
export import :geometry;
