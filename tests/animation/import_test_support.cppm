/// @file import_test_support.cppm
/// @brief Sources written by the tests, with known contents (no downloaded file, no license): a glTF 2.0 document with its
///        buffer embedded as a data URI (a three-joint chain skinned by a quad, a morph target, an animation of every
///        interpolation, morph weights), a BVH capture, an OBJ quad, an ASCII FBX 7.4 file (a two-joint skeleton, a
///        skinned triangle pair, a rotation animated over one second) and a Collada 1.4.1 document (the same skeleton
///        and rotation, joints as matrices).
export module gfx.tests.animation_import_support;

import std;
import gfx.core.binary;

export namespace gfx::tests
{

/// @p bytes in base64.
[[nodiscard]] auto base64(std::span<const std::byte> bytes) -> std::string
{
    static constexpr std::string_view ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string text;
    for (std::size_t index = 0; index < bytes.size(); index += 3)
    {
        std::uint32_t triple = std::to_integer<std::uint32_t>(bytes[index]) << 16U;
        if (index + 1 < bytes.size()) triple |= std::to_integer<std::uint32_t>(bytes[index + 1]) << 8U;
        if (index + 2 < bytes.size()) triple |= std::to_integer<std::uint32_t>(bytes[index + 2]);
        text += ALPHABET[(triple >> 18U) & 63U];
        text += ALPHABET[(triple >> 12U) & 63U];
        text += index + 1 < bytes.size() ? ALPHABET[(triple >> 6U) & 63U] : '=';
        text += index + 2 < bytes.size() ? ALPHABET[triple & 63U] : '=';
    }
    return text;
}

/// Builds a glTF buffer with its views and accessors.
class GltfBuffer
{
public:
    /// Appends @p values (floats) as an accessor of @p type ("SCALAR", "VEC3", ...) with @p count elements; returns its index.
    auto floats(std::span<const float> values, std::string_view type, std::size_t count) -> std::size_t
    {
        return add(std::as_bytes(values), 5126, type, count);
    }

    /// Appends unsigned bytes as an accessor.
    auto bytes(std::span<const std::uint8_t> values, std::string_view type, std::size_t count) -> std::size_t
    {
        return add(std::as_bytes(values), 5121, type, count);
    }

    /// Appends unsigned shorts as an accessor.
    auto shorts(std::span<const std::uint16_t> values, std::string_view type, std::size_t count) -> std::size_t
    {
        return add(std::as_bytes(values), 5123, type, count);
    }

    /// The "buffers", "bufferViews" and "accessors" members of the document.
    [[nodiscard]] auto json() const -> std::string
    {
        std::string views;
        std::string accessors;
        for (std::size_t index = 0; index < m_views.size(); ++index)
        {
            const View& view = m_views[index];
            views += std::format("{}{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{}}}", index == 0 ? "" : ",", view.offset, view.size);
            accessors += std::format("{}{{\"bufferView\":{},\"componentType\":{},\"count\":{},\"type\":\"{}\"}}", index == 0 ? "" : ",", index,
                                     view.component_type, view.count, view.type);
        }
        return std::format("\"buffers\":[{{\"byteLength\":{},\"uri\":\"data:application/octet-stream;base64,{}\"}}],\"bufferViews\":[{}],\"accessors\":[{}]",
                           m_data.size(), base64(m_data), views, accessors);
    }

private:
    struct View
    {
        std::size_t offset = 0;
        std::size_t size = 0;
        int component_type = 0;
        std::string type{};
        std::size_t count = 0;
    };

    auto add(std::span<const std::byte> bytes, int component_type, std::string_view type, std::size_t count) -> std::size_t
    {
        m_data.resize(align_up(m_data.size(), 4));
        m_views.push_back({.offset = m_data.size(), .size = bytes.size(), .component_type = component_type, .type = std::string{type}, .count = count});
        m_data.insert(m_data.end(), bytes.begin(), bytes.end());
        return m_views.size() - 1;
    }

    std::vector<std::byte> m_data{};
    std::vector<View> m_views{};
};

/// A glTF document: an armature node "rig" (scaled by 2), its chain "hip" → "knee" → "foot" (1 unit apart along +Y), a mesh
/// node "body" skinned to the chain with a quad (four vertices: two bound to "hip", two to "knee" and "foot" half each)
/// and a morph target "bulge" moving the quad's top +Z; animation "step": "knee" rotation LINEAR (a quarter turn about
/// +X over 1 s, three keys), "hip" translation STEP, "foot" scale CUBIC_SPLINE, morph weights LINEAR 0 → 1.
[[nodiscard]] auto test_gltf() -> std::string
{
    GltfBuffer buffer;
    const std::array<float, 12> positions{-0.5F, 0.0F, 0.0F, 0.5F, 0.0F, 0.0F, 0.5F, 1.5F, 0.0F, -0.5F, 1.5F, 0.0F};
    const std::array<float, 12> normals{0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F};
    const std::array<std::uint8_t, 16> joints{0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 0, 0, 1, 2, 0, 0};
    const std::array<float, 16> weights{1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F, 0.5F, 0.5F, 0.0F, 0.0F, 0.5F, 0.5F, 0.0F, 0.0F};
    const std::array<std::uint16_t, 6> indices{0, 1, 2, 0, 2, 3};
    const std::array<float, 12> bulge{0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.25F, 0.0F, 0.0F, 0.25F};
    // Inverse binds: the inverse of each joint's world transform (the rig scales by 2: hip at y 0, knee at 2, foot at 4), so
    // v -> v / 2 - (0, joint, 0) (column-major).
    std::array<float, 48> inverse_binds{};
    for (std::size_t joint = 0; joint < 3; ++joint)
    {
        float* matrix = inverse_binds.data() + joint * 16;
        matrix[0] = matrix[5] = matrix[10] = 0.5F;
        matrix[15] = 1.0F;
        matrix[13] = -static_cast<float>(joint);
    }
    const std::array<float, 3> times{0.0F, 0.5F, 1.0F};
    const float quarter = 0.70710678F;
    const float eighth_sine = 0.38268343F;
    const float eighth_cosine = 0.92387953F;
    const std::array<float, 12> rotations{0.0F, 0.0F, 0.0F, 1.0F, eighth_sine, 0.0F, 0.0F, eighth_cosine, quarter, 0.0F, 0.0F, quarter};
    const std::array<float, 9> translations{0.0F, 0.0F, 0.0F, 0.0F, 0.1F, 0.0F, 0.0F, 0.2F, 0.0F};
    // Cubic scale: (in-tangent, value, out-tangent) per key, values 1, 1.5, 1 with zero tangents.
    std::array<float, 27> scales{};
    for (std::size_t key = 0; key < 3; ++key)
    {
        const float value = key == 1 ? 1.5F : 1.0F;
        scales[key * 9 + 3] = scales[key * 9 + 4] = scales[key * 9 + 5] = value;
    }
    const std::array<float, 3> morph_weights{0.0F, 0.5F, 1.0F};
    const std::size_t position_accessor = buffer.floats(positions, "VEC3", 4);
    const std::size_t normal_accessor = buffer.floats(normals, "VEC3", 4);
    const std::size_t joint_accessor = buffer.bytes(joints, "VEC4", 4);
    const std::size_t weight_accessor = buffer.floats(weights, "VEC4", 4);
    const std::size_t index_accessor = buffer.shorts(indices, "SCALAR", 6);
    const std::size_t bulge_accessor = buffer.floats(bulge, "VEC3", 4);
    const std::size_t inverse_bind_accessor = buffer.floats(inverse_binds, "MAT4", 3);
    const std::size_t time_accessor = buffer.floats(times, "SCALAR", 3);
    const std::size_t rotation_accessor = buffer.floats(rotations, "VEC4", 3);
    const std::size_t translation_accessor = buffer.floats(translations, "VEC3", 3);
    const std::size_t scale_accessor = buffer.floats(scales, "VEC3", 9);
    const std::size_t weight_animation_accessor = buffer.floats(morph_weights, "SCALAR", 3);
    return std::format(
        R"json({{"asset":{{"version":"2.0","generator":"gfx tests"}},"scene":0,"scenes":[{{"nodes":[0,4]}}],
"nodes":[{{"name":"rig","children":[1],"scale":[2,2,2]}},{{"name":"hip","children":[2]}},{{"name":"knee","translation":[0,1,0],"children":[3]}},
{{"name":"foot","translation":[0,1,0]}},{{"name":"body","mesh":0,"skin":0}}],
"skins":[{{"name":"rig_skin","joints":[1,2,3],"inverseBindMatrices":{}}}],
"meshes":[{{"name":"quad","weights":[0],"extras":{{"targetNames":["bulge"]}},"primitives":[{{"attributes":{{"POSITION":{},"NORMAL":{},"JOINTS_0":{},"WEIGHTS_0":{}}},
"indices":{},"targets":[{{"POSITION":{}}}]}}]}}],
"animations":[{{"name":"step","channels":[{{"sampler":0,"target":{{"node":2,"path":"rotation"}}}},{{"sampler":1,"target":{{"node":1,"path":"translation"}}}},
{{"sampler":2,"target":{{"node":3,"path":"scale"}}}},{{"sampler":3,"target":{{"node":4,"path":"weights"}}}}],
"samplers":[{{"input":{},"output":{},"interpolation":"LINEAR"}},{{"input":{},"output":{},"interpolation":"STEP"}},
{{"input":{},"output":{},"interpolation":"CUBICSPLINE"}},{{"input":{},"output":{},"interpolation":"LINEAR"}}]}}],
{}}})json",
        inverse_bind_accessor, position_accessor, normal_accessor, joint_accessor, weight_accessor, index_accessor, bulge_accessor, time_accessor,
        rotation_accessor, time_accessor, translation_accessor, time_accessor, scale_accessor, time_accessor, weight_animation_accessor, buffer.json());
}

/// A BVH capture: "Hips" (positions and rotations Z X Y) → "Spine" (rotations Z X Y) → end site, offsets in centimeters, 3
/// frames at 30 Hz: the hips rise from 100 cm to 110 cm (positions absolute, as captures give them) and turn 90° about +Y;
/// the spine bends 30° about +X at the last frame.
[[nodiscard]] auto test_bvh() -> std::string
{
    return "HIERARCHY\nROOT Hips\n{\n\tOFFSET 0.0 100.0 0.0\n\tCHANNELS 6 Xposition Yposition Zposition Zrotation Xrotation Yrotation\n"
           "\tJOINT Spine\n\t{\n\t\tOFFSET 0.0 20.0 0.0\n\t\tCHANNELS 3 Zrotation Xrotation Yrotation\n"
           "\t\tEnd Site\n\t\t{\n\t\t\tOFFSET 0.0 30.0 0.0\n\t\t}\n\t}\n}\n"
           "MOTION\nFrames: 3\nFrame Time: 0.0333333\n"
           "0 100 0 0 0 0 0 0 0\n"
           "0 105 0 0 0 45 0 0 0\n"
           "0 110 0 0 0 90 0 30 0\n";
}

/// An OBJ quad of two triangles with normals, at y = 1.
[[nodiscard]] auto test_obj() -> std::string
{
    return "# a quad\nv -1 1 -1\nv 1 1 -1\nv 1 1 1\nv -1 1 1\nvn 0 1 0\nf 1//1 3//1 2//1\nf 1//1 4//1 3//1\n";
}

/// An ASCII FBX 7.4 file in meters, +Y up: limb nodes "root" (at y 0) → "tip" (y 1), a mesh "skin_mesh" of two triangles
/// bound to "root" (bottom vertices) and "tip" (top vertices), and an animation stack "bend" turning "tip" 90° about +Z
/// linearly over one second.
[[nodiscard]] auto test_fbx() -> std::string
{
    constexpr std::int64_t SECOND = 46186158000;
    return std::format(R"fbx(; FBX 7.4.0 project file
FBXHeaderExtension:  {{
	FBXHeaderVersion: 1003
	FBXVersion: 7400
}}
GlobalSettings:  {{
	Version: 1000
	Properties70:  {{
		P: "UpAxis", "int", "Integer", "",1
		P: "UpAxisSign", "int", "Integer", "",1
		P: "FrontAxis", "int", "Integer", "",2
		P: "FrontAxisSign", "int", "Integer", "",1
		P: "CoordAxis", "int", "Integer", "",0
		P: "CoordAxisSign", "int", "Integer", "",1
		P: "UnitScaleFactor", "double", "Number", "",100
	}}
}}
Objects:  {{
	NodeAttribute: 2001, "NodeAttribute::root", "LimbNode" {{
		TypeFlags: "Skeleton"
	}}
	NodeAttribute: 2002, "NodeAttribute::tip", "LimbNode" {{
		TypeFlags: "Skeleton"
	}}
	Model: 1001, "Model::root", "LimbNode" {{
		Version: 232
		Properties70:  {{
			P: "Lcl Translation", "Lcl Translation", "", "A",0,0,0
		}}
	}}
	Model: 1002, "Model::tip", "LimbNode" {{
		Version: 232
		Properties70:  {{
			P: "Lcl Translation", "Lcl Translation", "", "A",0,1,0
		}}
	}}
	Geometry: 3001, "Geometry::skin_mesh", "Mesh" {{
		Vertices: *12 {{
			a: -0.5,0,0,0.5,0,0,0.5,1,0,-0.5,1,0
		}}
		PolygonVertexIndex: *6 {{
			a: 0,1,-3,0,2,-4
		}}
		GeometryVersion: 124
		LayerElementNormal: 0 {{
			Version: 101
			Name: ""
			MappingInformationType: "ByVertice"
			ReferenceInformationType: "Direct"
			Normals: *12 {{
				a: 0,0,1,0,0,1,0,0,1,0,0,1
			}}
		}}
		Layer: 0 {{
			Version: 100
			LayerElement:  {{
				Type: "LayerElementNormal"
				TypedIndex: 0
			}}
		}}
	}}
	Model: 4001, "Model::skin_mesh", "Mesh" {{
		Version: 232
	}}
	Deformer: 5001, "Deformer::skin", "Skin" {{
		Version: 101
		Link_DeformAcuracy: 50
	}}
	Deformer: 5002, "SubDeformer::root", "Cluster" {{
		Version: 100
		Indexes: *2 {{
			a: 0,1
		}}
		Weights: *2 {{
			a: 1,1
		}}
		Transform: *16 {{
			a: 1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1
		}}
		TransformLink: *16 {{
			a: 1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1
		}}
	}}
	Deformer: 5003, "SubDeformer::tip", "Cluster" {{
		Version: 100
		Indexes: *2 {{
			a: 2,3
		}}
		Weights: *2 {{
			a: 1,1
		}}
		Transform: *16 {{
			a: 1,0,0,0,0,1,0,0,0,0,1,0,0,-1,0,1
		}}
		TransformLink: *16 {{
			a: 1,0,0,0,0,1,0,0,0,0,1,0,0,1,0,1
		}}
	}}
	AnimationStack: 6001, "AnimStack::bend", "" {{
		Properties70:  {{
			P: "LocalStart", "KTime", "Time", "",0
			P: "LocalStop", "KTime", "Time", "",{0}
		}}
	}}
	AnimationLayer: 6002, "AnimLayer::BaseLayer", "" {{
	}}
	AnimationCurveNode: 6003, "AnimCurveNode::R", "" {{
		Properties70:  {{
			P: "d|X", "Number", "", "A",0
			P: "d|Y", "Number", "", "A",0
			P: "d|Z", "Number", "", "A",0
		}}
	}}
	AnimationCurve: 6004, "AnimCurve::", "" {{
		Default: 0
		KeyVer: 4009
		KeyTime: *2 {{
			a: 0,{0}
		}}
		KeyValueFloat: *2 {{
			a: 0,90
		}}
		KeyAttrFlags: *1 {{
			a: 24836
		}}
		KeyAttrDataFloat: *4 {{
			a: 0,0,218434821,0
		}}
		KeyAttrRefCount: *1 {{
			a: 2
		}}
	}}
}}
Connections:  {{
	C: "OO",1001,0
	C: "OO",2001,1001
	C: "OO",1002,1001
	C: "OO",2002,1002
	C: "OO",4001,0
	C: "OO",3001,4001
	C: "OO",5001,3001
	C: "OO",5002,5001
	C: "OO",5003,5001
	C: "OO",1001,5002
	C: "OO",1002,5003
	C: "OO",6002,6001
	C: "OO",6003,6002
	C: "OP",6003,1002, "Lcl Rotation"
	C: "OP",6004,6003, "d|Z"
}}
)fbx",
                       SECOND);
}

/// A Collada 1.4.1 document in meters, +Y up: joints "root" (at the origin) → "tip" (y 1) as matrices, and an animation
/// "bend" of tip's matrix: a quarter turn about +Z, linearly over one second.
[[nodiscard]] auto test_collada() -> std::string
{
    return R"dae(<?xml version="1.0" encoding="utf-8"?>
<COLLADA xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1">
  <asset><unit name="meter" meter="1"/><up_axis>Y_UP</up_axis></asset>
  <library_animations>
    <animation id="bend" name="bend">
      <source id="bend-input">
        <float_array id="bend-input-array" count="2">0 1</float_array>
        <technique_common><accessor source="#bend-input-array" count="2" stride="1"><param name="TIME" type="float"/></accessor></technique_common>
      </source>
      <source id="bend-output">
        <float_array id="bend-output-array" count="32">1 0 0 0 0 1 0 1 0 0 1 0 0 0 0 1 0 -1 0 0 1 0 0 1 0 0 1 0 0 0 0 1</float_array>
        <technique_common><accessor source="#bend-output-array" count="2" stride="16"><param name="TRANSFORM" type="float4x4"/></accessor></technique_common>
      </source>
      <source id="bend-interpolation">
        <Name_array id="bend-interpolation-array" count="2">LINEAR LINEAR</Name_array>
        <technique_common><accessor source="#bend-interpolation-array" count="2" stride="1"><param name="INTERPOLATION" type="name"/></accessor></technique_common>
      </source>
      <sampler id="bend-sampler">
        <input semantic="INPUT" source="#bend-input"/>
        <input semantic="OUTPUT" source="#bend-output"/>
        <input semantic="INTERPOLATION" source="#bend-interpolation"/>
      </sampler>
      <channel source="#bend-sampler" target="tip/transform"/>
    </animation>
  </library_animations>
  <library_visual_scenes>
    <visual_scene id="scene" name="scene">
      <node id="root" name="root" sid="root" type="JOINT">
        <matrix sid="transform">1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1</matrix>
        <node id="tip" name="tip" sid="tip" type="JOINT">
          <matrix sid="transform">1 0 0 0 0 1 0 1 0 0 1 0 0 0 0 1</matrix>
        </node>
      </node>
    </visual_scene>
  </library_visual_scenes>
  <scene><instance_visual_scene url="#scene"/></scene>
</COLLADA>
)dae";
}

/// @p text as bytes.
[[nodiscard]] auto as_bytes(std::string_view text) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(text.size());
    std::ranges::transform(text, bytes.begin(), [](char character) { return static_cast<std::byte>(character); });
    return bytes;
}

} // namespace gfx::tests
