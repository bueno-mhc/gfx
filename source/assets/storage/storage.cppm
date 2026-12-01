/// @file storage.cppm
/// @brief The storage layer of the asset libraries (layer 2 of docs/asset-manager-design.md): checksums and compression,
///        paths, the pack format (`.gfxpack`: docs/asset-formats.md), IO backends and the read planner, the virtual
///        filesystem, and PackAssetSource (the asset manager's source over it).
export module gfx.assets.storage;

export import :codecs;
export import :paths;
export import :pack;
export import :io;
export import :filesystem;
export import :pack_source;
