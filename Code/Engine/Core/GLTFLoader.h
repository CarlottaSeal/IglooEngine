#pragma once
#include <string>
#include <vector>

#include "Engine/Core/Vertex_PCUTBN.hpp"

struct SubMesh;
struct PBRMaterial;
class Renderer;

// Bakes node transforms into the vertices and emits one SubMesh per triangle primitive.
// Pass null verts/indices to compute only the submesh ranges (used when geometry comes from the mesh cache).
bool LoadGLTFGeometry(std::string const& path, bool flipUV,
	std::vector<Vertex_PCUTBN>* verts, std::vector<unsigned int>* indices, std::vector<SubMesh>& subMeshes);

// One PBRMaterial per glTF material, plus a trailing default for primitives without one.
// Images shared between materials or channels are uploaded once.
bool LoadGLTFMaterials(Renderer* renderer, std::string const& path, std::vector<PBRMaterial>& materials);
