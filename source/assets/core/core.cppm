/// @file core.cppm
/// @brief The core of the asset libraries (layer 3 of docs/asset-manager-design.md): asset types and their registration,
///        sources of cooked bytes and GUID redirects, and the AssetManager (asset table, entry words, requests, references,
///        bundles, coroutine loads, the pump).
export module gfx.assets.core;

export import :gpu;
export import :gpu_records;
export import :types;
export import :source;
export import :residency;
export import :manager;
