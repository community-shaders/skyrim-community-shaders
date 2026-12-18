#include "Features/DrawcallLimitFix/Core/Gpu/MeshDetail.h"

#include <DirectXPackedVector.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace DCLF::MeshDetail
{
	class Detail
	{
	public:
		~Detail();

		// Held, so no other buffer can take the address that keys this mesh.
		winrt::com_ptr<ID3D11Buffer> vertices;
		// The worker's, once the mesh is queued.
		TextureStreaming::MeshChunks::Mesh mesh;
		std::vector<TextureStreaming::MeshChunks::Chunk> chunks;
		bool built = false;
	};

	namespace
	{
		struct Store
		{
			std::mutex lock;
			std::unordered_map<const ID3D11Buffer*, std::weak_ptr<Detail>> meshes;
			std::deque<std::weak_ptr<Detail>> waiting;
		};
		// Lives as long as the process: a mesh may be let go after statics are destroyed.
		Store& Get()
		{
			static auto* store = new Store();
			return *store;
		}
		std::atomic<bool> enabled{ false };

		bool HasChunks(RE::BSGeometry::Type a_type)
		{
			using Type = RE::BSGeometry::Type;
			return a_type == Type::kTriShape || a_type == Type::kMeshLODTriShape || a_type == Type::kSubIndexTriShape || a_type == Type::kMultiIndexTriShape ||
			       a_type == Type::kLODMultiIndexTriShape;
		}
	}

	Detail::~Detail()
	{
		auto& store = Get();
		std::scoped_lock guard(store.lock);
		// Another capture may have replaced the entry since this one's last reference went.
		if (const auto it = store.meshes.find(vertices.get()); it != store.meshes.end() && it->second.expired())
			store.meshes.erase(it);
	}

	void Enable() { enabled.store(true, std::memory_order_release); }

	bool Enabled() { return enabled.load(std::memory_order_acquire); }

	std::shared_ptr<Detail> Capture(const RE::BSGeometry& a_geometry)
	{
		if (!Enabled())
			return nullptr;
		const auto& data = a_geometry.GetGeometryRuntimeData();
		const auto* renderer = data.rendererData;
		if (data.skinInstance || !renderer || !renderer->vertexBuffer || !renderer->rawVertexData || !renderer->rawIndexData ||
			!HasChunks(const_cast<RE::BSGeometry&>(a_geometry).GetType().get()))
			return nullptr;
		auto* buffer = reinterpret_cast<ID3D11Buffer*>(renderer->vertexBuffer);
		auto& store = Get();
		{
			std::scoped_lock guard(store.lock);
			if (const auto it = store.meshes.find(buffer); it != store.meshes.end())
				if (auto held = it->second.lock())
					return held;
		}
		// Positions must be full-precision floats at offset 0, with the UV's two half floats after them.
		auto desc = renderer->vertexDesc;
		const std::uint32_t stride = desc.GetSize();
		if (stride < 20 || desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0) != 16 || !desc.HasFlag(RE::BSGraphics::Vertex::VF_UV))
			return nullptr;
		const auto& shape = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData();
		if (!shape.vertexCount || !shape.triangleCount)
			return nullptr;

		auto made = std::make_shared<Detail>();
		made->vertices.copy_from(buffer);
		auto& mesh = made->mesh;
		mesh.positions.resize(shape.vertexCount);
		mesh.uvs.resize(shape.vertexCount);
		const auto* raw = reinterpret_cast<const std::uint8_t*>(renderer->rawVertexData);
		for (std::uint32_t i = 0; i < shape.vertexCount; ++i)
			std::memcpy(mesh.positions[i].data(), raw + std::size_t(i) * stride, sizeof(mesh.positions[i]));
		for (int i = 0; i < 2; ++i)
			DirectX::PackedVector::XMConvertHalfToFloatStream(&mesh.uvs[0][i], sizeof(mesh.uvs[0]),
				reinterpret_cast<const DirectX::PackedVector::HALF*>(raw + 16 + i * sizeof(DirectX::PackedVector::HALF)), stride, shape.vertexCount);
		const auto* indices = reinterpret_cast<const std::uint16_t*>(renderer->rawIndexData);
		mesh.indices.assign(indices, indices + std::size_t(shape.triangleCount) * 3);

		std::shared_ptr<Detail> held;  // outlives the guard, since a Detail's end takes the lock
		std::scoped_lock guard(store.lock);
		auto& entry = store.meshes[buffer];
		held = entry.lock();
		if (held)
			return held;
		entry = made;
		store.waiting.push_back(made);
		return made;
	}

	void BuildWaiting(std::chrono::milliseconds a_most)
	{
		auto& store = Get();
		const auto until = std::chrono::steady_clock::now() + a_most;
		do {
			std::shared_ptr<Detail> next;
			{
				std::scoped_lock guard(store.lock);
				if (store.waiting.empty())
					return;
				next = store.waiting.front().lock();
				store.waiting.pop_front();
			}
			if (!next)
				continue;
			next->chunks = TextureStreaming::MeshChunks::Build(next->mesh);
			next->mesh = {};
			next->built = true;
		} while (std::chrono::steady_clock::now() < until);
	}

	const std::vector<TextureStreaming::MeshChunks::Chunk>* ChunksOf(const Detail* a_detail)
	{
		return a_detail && a_detail->built ? &a_detail->chunks : nullptr;
	}
}
