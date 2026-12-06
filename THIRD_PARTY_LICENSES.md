# Third-party software and fonts

gfx itself is under the [MIT license](LICENSE). It builds on the software and fonts below, none of which is
committed to this repository. CMake finds each dependency on the system or downloads it at the pinned version
shown, checked against its hash (`cmake/GfxDependencies.cmake`), and the license texts come with each download
(`<build>/_deps/<name>-src`). License identifiers are [SPDX](https://spdx.org/licenses/) identifiers.

A program that links a gfx library contains the libraries listed for it below; distributing that program in
binary form means giving their copyright notices and license texts with it. The build-time tools, the tests and
the fonts are listed separately.

The same components are listed, machine-readably, in [cmake/third_party.json](cmake/third_party.json); every build writes
the SPDX software bill of materials `<build>/gfx.spdx.json` from it (target `gfx_sbom`), and the CTest license audit
(`LicenseAudit.*`) checks that every license is a permissive one, that the list matches what the build downloads (and that
every download is pinned by its SHA-256) and that this page names every component.

## In programs

### The core library (`gfx::core`, linked by every gfx library)

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [cglm](https://github.com/recp/cglm) | 0.9.6 | MIT | 2015 Recep Aslantas | Header only: the run-time SIMD paths of `gfx.core.math` (4×4 and 3×3 matrices, quaternions, 4-component vectors), compiled into each program that calls them |
| [SIMDe](https://github.com/simd-everywhere/simde) (amalgamated headers) | 0.8.2 | MIT | 2017-2020 Evan Nemerson, 2015-2017 John W. Ratcliff, 2015 Brandon Rowlett, 2015 Ken Fast and the SIMDe contributors | Header only: the batch kernels of `gfx.core.math` and the physics primitives (SSE intrinsics, native on x86-64, translated elsewhere) |

### The physics library (`gfx::physics`)

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [Box3D](https://github.com/erincatto/box3d) | main f36d061b (2026-10-20, after 0.1.0) | MIT | 2026 Erin Catto | The BOX3D backend (option `GFX_PHYSICS_BACKEND_BOX3D`), linked statically; alpha ("the API will change") |

### The graphics library (`gfx`)

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [volk](https://github.com/zeux/volk) | vulkan-sdk-1.4.350.0 | MIT | 2018-2026 Arseny Kapoulkine | Vulkan backend: loads the system's Vulkan loader at run time (the loader is not linked) |
| [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) | 3.4.0 | MIT | 2017-2026 Advanced Micro Devices, Inc. | Vulkan backend |
| [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) | vulkan-sdk-1.4.350.0 | Apache-2.0 | the SPIRV-Cross authors | Shader reflection |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) | vulkan-sdk-1.4.350.0 | Apache-2.0 OR MIT | 2015-2023 The Khronos Group Inc. | Headers only |
| [RenderDoc in-application API header](https://github.com/baldurk/renderdoc) | v1.45 | MIT | 2015-2026 Baldur Karlsson | Header only; RenderDoc is used only when it is installed |
| [glslang](https://github.com/KhronosGroup/glslang) | vulkan-sdk-1.4.350.0 | BSD-3-Clause, BSD-2-Clause, MIT, Apache-2.0 (its `LICENSE.txt` lists which files use which) | the glslang authors | **Debug builds only** (run-time GLSL and HLSL compilation, hot reload); Release builds do not link it |
| [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) | the system's (with glslang) | Apache-2.0 | the SPIRV-Tools authors | Debug builds only, as glslang's dependency |

On this machine, MSYS2 provides Vulkan-Headers, Vulkan Memory Allocator, SPIRV-Cross, glslang and SPIRV-Tools
(the same projects, licensed the same way); volk and the RenderDoc header are always fetched.

### The asset libraries (`gfx::assets`)

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [zstd](https://github.com/facebook/zstd) | 1.5.7 | BSD-3-Clause (dual-licensed with GPL-2.0; gfx uses the BSD license) | Meta Platforms, Inc. and affiliates | Pack chunks (cold data) |
| [LZ4](https://github.com/lz4/lz4) (the library, `lib/`) | 1.10.0 | BSD-2-Clause | 2011-2024 Yann Collet | Pack chunks (latency-critical data); the GPL-2.0 command-line program is not built |
| [xxHash](https://github.com/Cyan4973/xxHash) (the library) | 0.8.3 | BSD-2-Clause | 2012-2024 Yann Collet | XXH3 checksums and path hashes; the GPL-2.0 command-line program is not built |
| [libktx](https://github.com/KhronosGroup/KTX-Software) (KTX-Software, `lib/` and `external/dfdutils/` only) | 4.4.0 | Apache-2.0; `uthash.h`: BSD-1-Clause; its miniz (from Basis Universal): Apache-2.0 | 2010-2025 The Khronos Group Inc., Mark Callow; 2003-2010 Troy D. Hanson; 2019-2021 Binomial LLC | KTX2 textures: read by TextureAsset, written by the cooker; Basis Universal, astcenc and the tools are not built |
| [meshoptimizer](https://github.com/zeux/meshoptimizer) (the library, `src/`) | 1.1.1 | MIT | 2016-2026 Arseny Kapoulkine | MeshAsset's vertex and index codecs; the cooker's vertex cache and overdraw optimization and EXT_meshopt_compression decoding |
| [DGF SDK](https://github.com/GPUOpen-LibrariesAndSDKs/DGF-SDK) (AMD's Dense Geometry Format: `DGFLib` only) | 1.2.0 | MIT | 2025 Advanced Micro Devices, Inc. | Decoding virtualized-geometry pages cooked with the DGF codec; the SDK's samples, tester and bundled third-party code are not built |
| [libogg](https://xiph.org/ogg/) | 1.3.6 | BSD-3-Clause | 2002 Xiph.org Foundation | The Ogg container of cooked Opus and Vorbis sounds |
| [Opus](https://opus-codec.org) (libopus) | 1.6.1 | BSD-3-Clause | 2001-2023 Xiph.Org, Skype Limited, Octasic, Jean-Marc Valin, Timothy B. Terriberry, CSIRO, Gregory Maxwell, Mark Borgerding, Erik de Castro Lopo, Mozilla, Amazon | Opus decoding (and the cooker's encoding); built without programs, tests, DRED or OSCE |
| [opusfile](https://opus-codec.org) | 0.12 | BSD-3-Clause | 1994-2013 Xiph.Org Foundation and contributors | Ogg Opus decoding and seeking from memory; built without its HTTP stream |
| [stb_vorbis](https://github.com/nothings/stb) | 1.22 (commit f1c79c0) | MIT OR Unlicense (public domain) | 2017 Sean Barrett | Ogg Vorbis decoding and seeking from memory |

### The platform library (`gfx::platform`)

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [SDL](https://github.com/libsdl-org/SDL) | 3.4.10 (or the system's 3.4) | Zlib | 1997-2026 Sam Lantinga | SDL3 backend, linked statically when fetched |
| [GLFW](https://github.com/glfw/glfw) | 3.4 | Zlib | 2002-2006 Marcus Geelnard, 2006-2019 Camilla Löwy | GLFW backend, linked statically when fetched |
| [stb_image](https://github.com/nothings/stb) | 2.30 (commit f1c79c0) | MIT OR Unlicense (public domain) | 2017 Sean Barrett | Window icons and clipboard images (PNG) |
| [nlohmann/json](https://github.com/nlohmann/json) | 3.12.0 (or the system's) | MIT | 2013-2025 Niels Lohmann | Reading saved input bindings |

### The UI library (`gfx::ui`)

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [HarfBuzz](https://github.com/harfbuzz/harfbuzz) | 14.2.1 | MIT-Modern-Variant ("Old MIT"); `src/ms-use`: MIT | the HarfBuzz authors; Microsoft (Universal Shaping Engine tables) | Text shaping |
| [zstd](https://github.com/facebook/zstd) | 1.5.7 | BSD-3-Clause (dual-licensed with GPL-2.0; gfx uses the BSD license) | Meta Platforms, Inc. and affiliates | Decompresses atlas pages |
| [SheenBidi](https://github.com/Tehreer/SheenBidi) | 3.0.0 (or the system's) | Apache-2.0 | 2014-2026 Muhammad Tayyab Akram | Bidirectional text, script runs |
| [libunibreak](https://github.com/adah1972/libunibreak) | 7.0 (or the system's) | Zlib | Wu Yongwei, Tom Hacohen, Petr Filipsky, Andreas Röver and contributors | Line, word and grapheme boundaries |
| nlohmann/json | as above | MIT | as above | Reading saved dock layouts |

### The UI's platform adapter (`gfx::ui_platform`, Windows)

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [AccessKit C bindings](https://github.com/AccessKit/accesskit-c) | 0.23.1 | MIT OR Apache-2.0; code derived from Chromium: BSD-3-Clause (`LICENSE.chromium`) | the AccessKit authors; 2015 The Chromium Authors | `UiAccessibilityAdapter`: the accessibility tree to UI Automation |

AccessKit's C bindings are published as prebuilt static libraries, which contain AccessKit's Rust crates
(accesskit 0.25.1, accesskit_consumer 0.39.1, accesskit_windows 0.35.1: MIT OR Apache-2.0), the crates.io crates
they depend on (among them windows 0.62.2 and windows-core 0.62.2, MIT OR Apache-2.0, and hashbrown 0.17.1) and
Rust's standard library (MIT OR Apache-2.0). The archive does not include those crates' license texts; its
`Cargo.lock` lists every crate, and a tool such as [cargo-about](https://github.com/EmbarkStudios/cargo-about) run
on it produces the notices a binary distribution needs.

### The runtime of the toolchain (Windows)

`gfx_deploy_runtime_dependencies()` copies the DLLs an executable needs next to it:

| Component | License | Notes |
|---|---|---|
| libstdc++ and libgcc (the GCC 16.1 runtime): `libstdc++-6.dll`, `libgcc_s_seh-1.dll` | GPL-3.0-or-later WITH GCC-exception-3.1 | The GCC Runtime Library Exception allows them in programs under any license |
| `libwinpthread-1.dll` (mingw-w64 winpthreads) | MIT | 2011 mingw-w64 project |
| `glslang.dll`, `libglslang-default-resource-limits.dll`, `libSPIRV-Tools*.dll` | as above | Debug builds only (MSYS2's shared glslang) |

## Build-time tools

The atlas tool (`gfx_ui_atlas_builder`, the library `gfx::ui_atlas_tools`, run by `gfx_add_ui_atlas()`) turns
fonts into `.uiatlas` files at build time. Programs contain the atlases it writes (data derived from the fonts:
see [Fonts](#fonts)), not its code, unless they link `gfx::ui_atlas_tools` themselves.

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [FreeType](https://freetype.org) | 2.14.3 | FTL (FreeType is dual-licensed FTL or GPL-2.0; gfx uses the FTL) | The FreeType Project | Font decoding; its own copy of zlib (Zlib) reads WOFF fonts |
| [Brotli](https://github.com/google/brotli) (decoder) | 1.2.0 | MIT | 2009, 2010, 2013-2016 the Brotli authors | WOFF2 fonts, through FreeType |
| [msdfgen](https://github.com/Chlumsky/msdfgen) | 1.13 | MIT | 2014-2025 Viktor Chlumsky | Distance fields (core and FreeType extension; no Skia, SVG or PNG) |
| [msdf-atlas-gen](https://github.com/Chlumsky/msdf-atlas-gen) | 1.4 | MIT | 2020-2026 Viktor Chlumsky | Atlas packing |
| HarfBuzz (subset library) | 14.2.1 | as above | as above | Font subsetting |
| [stb_truetype](https://github.com/nothings/stb) | 1.26 (commit f1c79c0) | MIT OR Unlicense (public domain) | 2017 Sean Barrett | The second font decoder |
| zstd | 1.5.7 | as above | as above | Compresses atlas pages |

The FreeType License asks products that use FreeType to credit it in their documentation; for the atlas tool:

> Portions of this software are copyright © 2026 The FreeType Project (https://freetype.org). All rights reserved.

The animation importer (`gfx_animation_importer`, the library `gfx::animation_import`, run by
`gfx_add_animation_assets()`; option `GFX_BUILD_ANIMATION_IMPORT`) turns glTF, FBX, OBJ, BVH, Collada and the other
formats below into `.gfxanim` files at build time. Programs contain the assets it writes, not its code, unless they link
`gfx::animation_import` themselves (an editor, or a Debug build that imports at run time).

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [cgltf](https://github.com/jkuhlmann/cgltf) | 1.15 (commit 360db1a9) | MIT | 2018-2021 Johannes Kuhlmann; its JSON tokenizer jsmn: 2010 Serge A. Zaitsev (MIT) | glTF 2.0 (.gltf, .glb) |
| [ufbx](https://github.com/ufbx/ufbx) | 0.23.1 (commit 26a482ae) | MIT OR Unlicense (public domain) | 2020 Samuli Raivio | FBX (binary and ASCII) and OBJ |
| [assimp](https://github.com/assimp/assimp) (Open Asset Import Library) | 6.0.6 | BSD-3-Clause | 2006-2026 the assimp team | BVH, Collada, DirectX X, MD5, SMD, IQM, 3DS, PLY, STL (and glTF, FBX, OBJ on request); built without exporters |
| zlib (in assimp) | 1.3 | Zlib | 1995-2022 Jean-loup Gailly and Mark Adler | assimp's own copy (compressed FBX, X) |
| minizip (in assimp) | 1.1 | Zlib | 1998-2010 Gilles Vollant | Archives |
| [pugixml](https://pugixml.org) (in assimp) | 1.15 | MIT | 2006-2026 Arseny Kapoulkine | Collada's XML |
| [RapidJSON](https://rapidjson.org) (in assimp) | 1.1 | MIT | 2015 THL A29 Limited, a Tencent company, and Milo Yip | Header only: assimp's glTF reader |
| [utfcpp](https://github.com/nemtrif/utfcpp) (in assimp) | 3.2 | BSL-1.0 | 2006 Nemanja Trifunovic | Header only |
| [stb_image](https://github.com/nothings/stb) (in assimp) | 2.x | MIT OR Unlicense (public domain) | 2017 Sean Barrett | Header only: embedded textures |
| OpenDDL-Parser (in assimp) | 0.5 | MIT | 2014 Kim Kulling | Compiled with assimp, unused by the formats built |
| poly2tri (in assimp) | 0.3 | BSD-3-Clause | 2009-2018 the Poly2Tri contributors | Compiled with assimp (polygon triangulation) |
| Clipper (in assimp) | 6.4 | BSL-1.0 | 2010-2017 Angus Johnson | Compiled with assimp, unused by the formats built |
| Open3DGC (in assimp) | — | MIT | 2013 Khaled Mammou, Advanced Micro Devices, Inc. | Compiled with assimp (compressed glTF 1 meshes) |

The asset cooker's library (`gfx::asset_import`, option `GFX_BUILD_ASSET_IMPORT`) imports images, shaders, data, scenes and
sounds and cooks them into the runtime's formats. Programs contain what it cooks, not its code, unless they link it themselves.

| Component | Version | License | Copyright | Notes |
|---|---|---|---|---|
| [DirectXTex](https://github.com/microsoft/DirectXTex) | may2026 | MIT | Microsoft Corporation | DDS, TGA and HDR reading, mip levels, BC1–BC7 encoding (built without OpenMP, Direct3D or WIC use) |
| [DirectXMath](https://github.com/microsoft/DirectXMath) | jun2026 | MIT | Microsoft Corporation | Headers DirectXTex needs |
| [OpenEXR](https://github.com/AcademySoftwareFoundation/openexr) | 3.4.19 | BSD-3-Clause | Contributors to the OpenEXR Project | EXR reading (built without tools, examples or tests) |
| [Imath](https://github.com/AcademySoftwareFoundation/Imath) | 3.2.2 | BSD-3-Clause | Contributors to the OpenEXR Project | OpenEXR's math and half floats |
| [libdeflate](https://github.com/ebiggers/libdeflate) (in OpenEXR) | 1.25 | MIT | 2016 Eric Biggers, 2024 Google LLC | OpenEXR's ZIP compression |
| [OpenJPH](https://github.com/aous72/OpenJPH) (in OpenEXR) | 0.31 | BSD-2-Clause | 2019 Aous Naman, Kakadu Software Pty Ltd, The University of New South Wales | OpenEXR's HTJ2K compression |
| stb_image | 2.30 | as above | as above | PNG, JPEG, TGA, BMP, HDR |
| glslang, SPIRV-Cross | as above | as above | as above | GLSL and HLSL to SPIR-V, reflection |
| nlohmann/json | as above | as above | as above | Canonical JSON blobs |
| libktx | as above | as above | as above | KTX2 writing |
| cgltf | as above | as above | as above | glTF 2.0 scenes (.gltf, .glb): meshes, materials, images, nodes |
| [Draco](https://github.com/google/draco) (the decoder and encoder library, `src/draco`) | 1.5.9 | Apache-2.0 | 2016 The Draco Authors | KHR_draco_mesh_compression decoding (built without its tools, transcoder, glTF support, JavaScript or Unity plug-ins) |
| meshoptimizer | as above | as above | as above | Vertex cache and overdraw optimization, EXT_meshopt_compression |
| DGF SDK (`DGFLib` and `DGFBaker`) | as above | as above | as above | Packing virtualized geometry's clusters into DGF blocks (`GeometryCodec::DGF`) |
| [dr_libs](https://github.com/mackron/dr_libs) (dr_wav, dr_flac, dr_mp3) | dr_wav 0.14.6, dr_flac 0.13.4, dr_mp3 0.7.4 | Unlicense OR MIT-0 (public domain or MIT No Attribution) | 2023 David Reid | WAV, FLAC and MP3 decoding |
| libogg, Opus, opusfile, stb_vorbis | as above | as above | as above | Ogg Opus encoding (libopus' encoder, Ogg pages by libogg); Ogg Opus and Vorbis importing |

## Tests

| Component | Version | License | Copyright |
|---|---|---|---|
| [GoogleTest](https://github.com/google/googletest) | 1.17.0 (or the system's) | BSD-3-Clause | 2008 Google Inc. |
| [Google Benchmark](https://github.com/google/benchmark) | 1.9.5 | Apache-2.0 | 2015 Google Inc. |
| [libvorbis](https://xiph.org/vorbis/) (with its encoder) | 1.3.7 | BSD-3-Clause | 2002-2020 Xiph.org Foundation |

## Fonts

The tests and the examples build atlases from fonts downloaded when CMake configures (`gfx_require_ui_test_fonts()`,
into `<build>/ui-test-fonts`, next to their license texts: `NotoSans-OFL.txt`, `NotoSansHebrew-OFL.txt`,
`NotoSansArabic-OFL.txt`, `SourceSans3-LICENSE.md`).

| Font | Source | License | Copyright | Used by |
|---|---|---|---|---|
| Noto Sans (Latin, Greek, Cyrillic) | [google/fonts](https://github.com/google/fonts) commit 47d54ca1 | OFL-1.1, no Reserved Font Name | 2022 The Noto Project Authors | tests; atlases embedded in `gfx_windowed_example`, `gfx_ui_editor_example` and `gfx_physics_sandbox` |
| Noto Sans Hebrew | google/fonts commit 47d54ca1 | OFL-1.1, no Reserved Font Name | 2022 The Noto Project Authors | tests; an atlas embedded in `gfx_ui_editor_example` |
| Noto Sans Arabic | google/fonts commit 47d54ca1 | OFL-1.1, no Reserved Font Name | 2022 The Noto Project Authors | tests; an atlas embedded in `gfx_ui_editor_example` |
| Source Sans 3 (OpenType CFF, CFF2 variable, WOFF, WOFF2) | [adobe-fonts/source-sans](https://github.com/adobe-fonts/source-sans) commit 87b37a2d | OFL-1.1, Reserved Font Name "Source" | 2010-2024 Adobe | tests only |

An atlas holds the glyphs of a subset of its font, converted to distance fields, with the font's metrics, kerning
and (for shaping) the subset font itself; gfx treats it as a modified version of the font under the OFL. A program
that embeds atlases therefore comes with the OFL's conditions for each font: the font's copyright notice and the
license accompany the program, the font (or its atlas) is not sold by itself, and an atlas made from a font with a
Reserved Font Name does not use that name.

## Acknowledgements

No code of these projects is included; parts of the UI library follow their design.

- [Dear ImGui](https://github.com/ocornut/imgui) (MIT, 2014-2026 Omar Cornut): the immediate-mode API, the dark,
  light and classic themes' colors, the scoring of directional navigation, the submenu's "moving toward" triangle,
  the layout of tab bars and docking.
- [AccessKit](https://accesskit.dev): the shape of the accessibility tree and its updates.
