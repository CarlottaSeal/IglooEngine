#include "Engine/Core/GLTFLoader.h"

#include <cstring>
#include <map>

#include "ThirdParty/cgltf/cgltf.h"
#include "ThirdParty/stb/stb_image.h"

#include "Engine/Core/EngineCommon.hpp"
#include "Engine/Core/ErrorWarningAssert.hpp"
#include "Engine/Core/Image.hpp"
#include "Engine/Core/StaticMesh.h"
#include "Engine/Core/StaticMeshUtils.h"
#include "Engine/Math/MathUtils.hpp"
#include "Engine/Renderer/Renderer.hpp"
#include "Engine/Renderer/DX12Renderer.hpp"

namespace
{
	cgltf_data* ParseGLTF(std::string const& path)
	{
		cgltf_options options = {};
		cgltf_data* data = nullptr;
		if (cgltf_parse_file(&options, path.c_str(), &data) != cgltf_result_success)
			return nullptr;
		if (cgltf_load_buffers(&options, data, path.c_str()) != cgltf_result_success)
		{
			cgltf_free(data);
			return nullptr;
		}
		return data;
	}

	// World matrix of a node, plus the matrix that carries normals (inverse transpose of the upper 3x3).
	struct NodeXform
	{
		float m[16] = {};   // column-major, as cgltf returns it
		float n[9] = {};    // row-major
		bool mirrored = false;

		Vec3 Point(float const* p) const
		{
			return Vec3(m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12],
			            m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13],
			            m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14]);
		}
		Vec3 Dir(Vec3 const& d) const
		{
			return Vec3(m[0] * d.x + m[4] * d.y + m[8] * d.z,
			            m[1] * d.x + m[5] * d.y + m[9] * d.z,
			            m[2] * d.x + m[6] * d.y + m[10] * d.z);
		}
		Vec3 Normal(Vec3 const& d) const
		{
			return Vec3(n[0] * d.x + n[1] * d.y + n[2] * d.z,
			            n[3] * d.x + n[4] * d.y + n[5] * d.z,
			            n[6] * d.x + n[7] * d.y + n[8] * d.z).GetNormalized();
		}
	};

	NodeXform MakeXform(cgltf_node const* node)
	{
		NodeXform x;
		cgltf_node_transform_world(node, x.m);
		float const* m = x.m;
		auto a = [m](int r, int c) { return m[c * 4 + r]; };

		// Cofactor matrix C; inverse transpose = C / det
		float c[9] = {
			a(1,1) * a(2,2) - a(1,2) * a(2,1), a(1,2) * a(2,0) - a(1,0) * a(2,2), a(1,0) * a(2,1) - a(1,1) * a(2,0),
			a(0,2) * a(2,1) - a(0,1) * a(2,2), a(0,0) * a(2,2) - a(0,2) * a(2,0), a(0,1) * a(2,0) - a(0,0) * a(2,1),
			a(0,1) * a(1,2) - a(0,2) * a(1,1), a(0,2) * a(1,0) - a(0,0) * a(1,2), a(0,0) * a(1,1) - a(0,1) * a(1,0),
		};
		float det = a(0,0) * c[0] + a(0,1) * c[1] + a(0,2) * c[2];
		x.mirrored = det < 0.f;
		float sign = x.mirrored ? -1.f : 1.f;
		for (int i = 0; i < 9; ++i)
			x.n[i] = c[i] * sign;
		return x;
	}

	struct GeometryBuilder
	{
		cgltf_data const* data = nullptr;
		bool flipUV = false;
		std::vector<Vertex_PCUTBN>* verts = nullptr;
		std::vector<unsigned int>* indices = nullptr;
		std::vector<SubMesh>* subMeshes = nullptr;
		unsigned int indexTotal = 0;
	};

	// Untextured or degenerate-UV meshes come out of tangent generation with zero tangents,
	// which the shader would normalize into NaN
	void OrthonormalizeTangentFrame(Vertex_PCUTBN& v)
	{
		Vec3 const& n = v.m_normal;
		Vec3 t = v.m_tangent - n * DotProduct3D(n, v.m_tangent);
		if (t.GetLengthSquared() < 1e-12f)
		{
			Vec3 axis = fabsf(n.z) < 0.999f ? Vec3(0.f, 0.f, 1.f) : Vec3(1.f, 0.f, 0.f);
			t = CrossProduct3D(axis, n);
		}
		t = t.GetNormalized();
		Vec3 bitangent = CrossProduct3D(n, t);
		if (DotProduct3D(bitangent, v.m_bitangent) < 0.f)
			bitangent = -bitangent;
		v.m_tangent = t;
		v.m_bitangent = bitangent;
	}

	void AppendPrimitive(GeometryBuilder& b, cgltf_primitive const& prim, NodeXform const& x)
	{
		if (prim.type != cgltf_primitive_type_triangles)
			return;

		cgltf_accessor const* pos = nullptr;
		cgltf_accessor const* nrm = nullptr;
		cgltf_accessor const* tan = nullptr;
		cgltf_accessor const* uv = nullptr;
		for (cgltf_size k = 0; k < prim.attributes_count; ++k)
		{
			cgltf_attribute const& attr = prim.attributes[k];
			switch (attr.type)
			{
			case cgltf_attribute_type_position: pos = attr.data; break;
			case cgltf_attribute_type_normal:   nrm = attr.data; break;
			case cgltf_attribute_type_tangent:  tan = attr.data; break;
			case cgltf_attribute_type_texcoord: if (attr.index == 0) uv = attr.data; break;
			default: break;
			}
		}
		if (!pos)
			return;

		cgltf_size vertexCount = pos->count;
		cgltf_size indexCount = prim.indices ? prim.indices->count : vertexCount;
		indexCount -= indexCount % 3;
		if (indexCount == 0)
			return;

		SubMesh sm;
		sm.m_indexStart = b.indexTotal;
		sm.m_indexCount = (unsigned int)indexCount;
		sm.m_materialIndex = prim.material ? (int)(prim.material - b.data->materials) : (int)b.data->materials_count;
		b.subMeshes->push_back(sm);
		b.indexTotal += (unsigned int)indexCount;

		if (!b.verts)
			return;

		std::vector<unsigned int> primIndices(indexCount);
		for (cgltf_size i = 0; i < indexCount; ++i)
			primIndices[i] = prim.indices ? (unsigned int)cgltf_accessor_read_index(prim.indices, i) : (unsigned int)i;
		if (x.mirrored)
		{
			for (cgltf_size i = 0; i < indexCount; i += 3)
				std::swap(primIndices[i + 1], primIndices[i + 2]);
		}

		// UVs are kept with v pointing up in the image while tangents are derived,
		// so the bitangent matches the +Y (OpenGL) normal map convention glTF uses.
		std::vector<Vertex_PCUTBN> primVerts(vertexCount);
		for (cgltf_size v = 0; v < vertexCount; ++v)
		{
			Vertex_PCUTBN& out = primVerts[v];
			float p[3] = {};
			cgltf_accessor_read_float(pos, v, p, 3);
			out.m_position = x.Point(p);
			out.m_color = Rgba8::WHITE;

			if (uv)
			{
				float t[2] = {};
				cgltf_accessor_read_float(uv, v, t, 2);
				out.m_uvTexCoords = Vec2(t[0], 1.f - t[1]);
			}
			if (nrm)
			{
				float n[3] = {};
				cgltf_accessor_read_float(nrm, v, n, 3);
				out.m_normal = x.Normal(Vec3(n[0], n[1], n[2]));
			}
			else
			{
				out.m_normal = Vec3();
			}
			if (tan && nrm)
			{
				float n[3] = {};
				float t[4] = {};
				cgltf_accessor_read_float(nrm, v, n, 3);
				cgltf_accessor_read_float(tan, v, t, 4);
				Vec3 T(t[0], t[1], t[2]);
				Vec3 B = CrossProduct3D(Vec3(n[0], n[1], n[2]), T) * t[3];
				out.m_tangent = x.Dir(T).GetNormalized();
				out.m_bitangent = x.Dir(B).GetNormalized();
			}
		}

		if (!nrm)
		{
			for (cgltf_size i = 0; i < indexCount; i += 3)
			{
				Vertex_PCUTBN& v0 = primVerts[primIndices[i]];
				Vertex_PCUTBN& v1 = primVerts[primIndices[i + 1]];
				Vertex_PCUTBN& v2 = primVerts[primIndices[i + 2]];
				Vec3 faceNormal = CrossProduct3D(v1.m_position - v0.m_position, v2.m_position - v0.m_position);
				v0.m_normal += faceNormal;
				v1.m_normal += faceNormal;
				v2.m_normal += faceNormal;
			}
			for (Vertex_PCUTBN& v : primVerts)
				v.m_normal = v.m_normal.GetNormalized();
		}
		if (!(tan && nrm))
			ComputeTangentsBitangentsIndexed(primVerts, primIndices);
		for (Vertex_PCUTBN& v : primVerts)
			OrthonormalizeTangentFrame(v);

		if (!b.flipUV)
		{
			for (Vertex_PCUTBN& v : primVerts)
				v.m_uvTexCoords.y = 1.f - v.m_uvTexCoords.y;
		}

		unsigned int base = (unsigned int)b.verts->size();
		b.verts->insert(b.verts->end(), primVerts.begin(), primVerts.end());
		for (unsigned int i : primIndices)
			b.indices->push_back(base + i);
	}

	void AppendNode(GeometryBuilder& b, cgltf_node const* node)
	{
		if (node->mesh)
		{
			NodeXform x = MakeXform(node);
			for (cgltf_size p = 0; p < node->mesh->primitives_count; ++p)
				AppendPrimitive(b, node->mesh->primitives[p], x);
		}
		for (cgltf_size c = 0; c < node->children_count; ++c)
			AppendNode(b, node->children[c]);
	}

	class GLTFTextureCache
	{
	public:
		GLTFTextureCache(Renderer* renderer, cgltf_data const* data, std::string const& path)
			: m_renderer(renderer), m_data(data), m_path(path)
		{
			size_t slash = path.find_last_of("/\\");
			m_dir = (slash == std::string::npos) ? "" : path.substr(0, slash + 1);
		}

		Texture* Get(cgltf_texture_view const& view)
		{
			if (!view.texture || !view.texture->image)
				return nullptr;
			if (view.texcoord != 0)
				DebuggerPrintf("[GLTF] %s: texture uses TEXCOORD_%d, sampling TEXCOORD_0 instead\n", m_path.c_str(), view.texcoord);
			if (view.has_transform)
				DebuggerPrintf("[GLTF] %s: KHR_texture_transform is ignored\n", m_path.c_str());

			cgltf_image const* image = view.texture->image;
			auto found = m_textures.find(image);
			if (found != m_textures.end())
				return found->second;

			Texture* texture = Upload(image);
			m_textures[image] = texture;
			return texture;
		}

	private:
		Texture* Upload(cgltf_image const* image)
		{
			int width = 0;
			int height = 0;
			int channels = 0;
			unsigned char* pixels = nullptr;

			if (image->buffer_view)
			{
				cgltf_buffer_view const* bv = image->buffer_view;
				unsigned char const* bytes = (unsigned char const*)bv->buffer->data + bv->offset;
				pixels = stbi_load_from_memory(bytes, (int)bv->size, &width, &height, &channels, 4);
			}
			else if (image->uri && strncmp(image->uri, "data:", 5) == 0)
			{
				char const* comma = strchr(image->uri, ',');
				if (comma && comma - image->uri >= 7 && strncmp(comma - 7, ";base64", 7) == 0)
				{
					char const* b64 = comma + 1;
					size_t len = strlen(b64);
					size_t size = len / 4 * 3;
					if (len >= 1 && b64[len - 1] == '=') --size;
					if (len >= 2 && b64[len - 2] == '=') --size;
					cgltf_options options = {};
					void* decoded = nullptr;
					if (cgltf_load_buffer_base64(&options, size, b64, &decoded) == cgltf_result_success)
					{
						pixels = stbi_load_from_memory((unsigned char const*)decoded, (int)size, &width, &height, &channels, 4);
						free(decoded);
					}
				}
			}
			else if (image->uri)
			{
				std::vector<char> uri(image->uri, image->uri + strlen(image->uri) + 1);
				cgltf_decode_uri(uri.data());
				pixels = stbi_load((m_dir + uri.data()).c_str(), &width, &height, &channels, 4);
			}

			if (!pixels)
			{
				DebuggerPrintf("[GLTF] %s: cannot decode image %d (%s)\n", m_path.c_str(),
				               (int)(image - m_data->images), stbi_failure_reason() ? stbi_failure_reason() : "no data");
				return nullptr;
			}

			Image img(pixels, width, height, 4);
			stbi_image_free(pixels);
			img.SetName(Stringf("%s#image%d", m_path.c_str(), (int)(image - m_data->images)));

			Texture* texture = m_renderer->CreateTextureFromImage(img);
#ifdef ENGINE_DX12_RENDERER
			m_renderer->GetSubRenderer()->PushBackNewTextureManually(texture);
#endif
			return texture;
		}

		Renderer* m_renderer = nullptr;
		cgltf_data const* m_data = nullptr;
		std::string m_path;
		std::string m_dir;
		std::map<cgltf_image const*, Texture*> m_textures;
	};
}

bool LoadGLTFGeometry(std::string const& path, bool flipUV,
	std::vector<Vertex_PCUTBN>* verts, std::vector<unsigned int>* indices, std::vector<SubMesh>& subMeshes)
{
	cgltf_data* data = ParseGLTF(path);
	if (!data)
		return false;

	GeometryBuilder b;
	b.data = data;
	b.flipUV = flipUV;
	b.verts = verts;
	b.indices = indices;
	b.subMeshes = &subMeshes;
	subMeshes.clear();

	cgltf_scene const* scene = data->scene ? data->scene : (data->scenes_count > 0 ? data->scenes : nullptr);
	if (scene)
	{
		for (cgltf_size i = 0; i < scene->nodes_count; ++i)
			AppendNode(b, scene->nodes[i]);
	}
	else
	{
		for (cgltf_size i = 0; i < data->nodes_count; ++i)
		{
			if (!data->nodes[i].parent)
				AppendNode(b, &data->nodes[i]);
		}
	}

	cgltf_free(data);
	return !subMeshes.empty();
}

bool LoadGLTFMaterials(Renderer* renderer, std::string const& path, std::vector<PBRMaterial>& materials)
{
	cgltf_data* data = ParseGLTF(path);
	if (!data)
		return false;

	GLTFTextureCache textures(renderer, data, path);
	materials.clear();
	materials.reserve(data->materials_count + 1);

	for (cgltf_size i = 0; i < data->materials_count; ++i)
	{
		cgltf_material const& src = data->materials[i];
		PBRMaterial mat;

		if (src.has_pbr_metallic_roughness)
		{
			cgltf_pbr_metallic_roughness const& pbr = src.pbr_metallic_roughness;
			mat.m_baseColor = textures.Get(pbr.base_color_texture);
			mat.m_metalRough = textures.Get(pbr.metallic_roughness_texture);
			memcpy(mat.m_baseColorFactor, pbr.base_color_factor, sizeof(mat.m_baseColorFactor));
			mat.m_metallicFactor = pbr.metallic_factor;
			mat.m_roughnessFactor = pbr.roughness_factor;
		}
		else if (src.has_pbr_specular_glossiness)
		{
			// Older exports; approximated as a dielectric
			cgltf_pbr_specular_glossiness const& sg = src.pbr_specular_glossiness;
			mat.m_baseColor = textures.Get(sg.diffuse_texture);
			memcpy(mat.m_baseColorFactor, sg.diffuse_factor, sizeof(mat.m_baseColorFactor));
			mat.m_metallicFactor = 0.f;
			mat.m_roughnessFactor = 1.f - sg.glossiness_factor;
		}

		mat.m_normal = textures.Get(src.normal_texture);
		if (mat.m_normal)
			mat.m_normalScale = src.normal_texture.scale;
		mat.m_occlusion = textures.Get(src.occlusion_texture);
		if (mat.m_occlusion)
			mat.m_occlusionStrength = src.occlusion_texture.scale;
		mat.m_emissive = textures.Get(src.emissive_texture);
		float emissiveStrength = src.has_emissive_strength ? src.emissive_strength.emissive_strength : 1.f;
		for (int c = 0; c < 3; ++c)
			mat.m_emissiveFactor[c] = src.emissive_factor[c] * emissiveStrength;

		// Deferred has no blending: BLEND is cut out like MASK
		if (src.alpha_mode == cgltf_alpha_mode_mask)
			mat.m_alphaCutoff = src.alpha_cutoff;
		else if (src.alpha_mode == cgltf_alpha_mode_blend)
			mat.m_alphaCutoff = 0.5f;
		mat.m_doubleSided = src.double_sided != 0;

		materials.push_back(mat);
	}
	materials.push_back(PBRMaterial());

	cgltf_free(data);
	return true;
}
