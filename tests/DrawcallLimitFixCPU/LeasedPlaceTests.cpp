// The lease check must name each field of a row that points outside its lease, also by one word and also when the buffer starts inside
// a page others share, and must say nothing of a row that is right or of a free slot.

#include "SceneRenderer/Gpu/LeasedPlace.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
	using RenderGraph::BufferRef;

	struct Place
	{
		BufferRef ref;
		std::uint64_t address = 0, size = 0;
	};
	struct Row
	{
		BufferRef vertexBufferRef;
		std::uint32_t vertexBufferSize = 0;
		std::uint64_t indexBufferAddress = 0;
		std::uint32_t indexBufferSize = 0;
	};
	struct Record
	{
		BufferRef vertexRef, indexRef;
		std::uint64_t vertexAddress = 0, indexAddress = 0, vertexBytes = 0, indexBytes = 0;
	};
	struct MeshRow
	{
		BufferRef vertexRef, indexRef;
		std::uint32_t vertexStride = 0;
	};

	void Expect(const char* a_got, const char* a_want, const char* a_case)
	{
		if (a_got == a_want || (a_got && a_want && std::strcmp(a_got, a_want) == 0))
			return;
		std::fprintf(stderr, "LeasedPlaceTests: %s: got '%s', not '%s'\n", a_case, a_got ? a_got : "nothing", a_want ? a_want : "nothing");
		std::abort();
	}

	void Geometry(const Place& a_vertices, const Place& a_indices)
	{
		const Row row{ a_vertices.ref, std::uint32_t(a_vertices.size), a_indices.address, std::uint32_t(a_indices.size) };
		const Record record{ a_vertices.ref, a_indices.ref, a_vertices.address, a_indices.address, a_vertices.size, a_indices.size };
		const auto outside = [&](const char* a_want, const char* a_case, auto&& a_plant) {
			auto r = row;
			auto t = record;
			a_plant(r, t);
			Expect(SceneRenderer::GeometryOutsideLease(r, t, a_vertices, a_indices), a_want, a_case);
		};
		outside(nullptr, "a right slot", [](Row&, Record&) {});
		outside(nullptr, "a smaller buffer in a larger range", [](Row& r, Record& t) { r.vertexBufferSize -= 4, t.vertexBytes -= 4; });
		outside("the row's vertex ref", "another view", [](Row& r, Record&) { ++r.vertexBufferRef.viewSlot; });
		outside("the row's vertex ref", "a word too far", [](Row& r, Record&) { r.vertexBufferRef.byteOffset += 4; });
		outside("the row's vertex ref", "a word before", [](Row& r, Record&) { r.vertexBufferRef.byteOffset -= 4; });
		outside("the row's vertex ref", "a word too long", [](Row& r, Record&) { r.vertexBufferSize += 4; });
		outside("the row's vertex ref", "no ref", [](Row& r, Record&) { r.vertexBufferRef = {}; });
		outside("the row's index address", "the place before a move", [](Row& r, Record&) { r.indexBufferAddress += 0x100000; });
		outside("the row's index address", "a word too long", [](Row& r, Record&) { r.indexBufferSize += 4; });
		outside("the row's index address", "no address", [](Row& r, Record&) { r.indexBufferAddress = 0; });
		outside("the record's vertices", "the record's vertex ref", [](Row&, Record& t) { t.vertexRef.byteOffset += 4; });
		outside("the record's vertices", "the record's vertex address", [](Row&, Record& t) { t.vertexAddress -= 4; });
		outside("the record's indices", "the record's index ref", [](Row&, Record& t) { ++t.indexRef.viewSlot; });
		outside("the record's indices", "the record's index address", [](Row&, Record& t) { t.indexAddress += 4; });
		// The lease went and the row stayed.
		Expect(SceneRenderer::GeometryOutsideLease(row, record, Place{}, a_indices), "the row's vertex ref", "no vertex lease");
		Expect(SceneRenderer::GeometryOutsideLease(row, record, a_vertices, Place{}), "the row's index address", "no index lease");
		Expect(SceneRenderer::GeometryOutsideLease(Row{}, Record{}, Place{}, Place{}), nullptr, "a free slot");
		Expect(SceneRenderer::GeometryOutsideLease(Row{}, Record{}, a_vertices, a_indices), nullptr, "a slot without refs");

		const MeshRow mesh{ a_vertices.ref, a_indices.ref, 24 };
		Expect(SceneRenderer::MeshOutsideLease(mesh, a_vertices, a_indices), nullptr, "a right mesh");
		Expect(SceneRenderer::MeshOutsideLease(mesh, a_indices, a_indices), "the row's vertex ref", "a mesh over another's vertices");
		Expect(SceneRenderer::MeshOutsideLease(mesh, a_vertices, Place{}), "the row's index ref", "a mesh without its index lease");
		Expect(SceneRenderer::MeshOutsideLease(MeshRow{}, Place{}, Place{}), nullptr, "a free mesh slot");
	}
}

int main()
{
	// Buffers of their own, and neighbours in one page.
	Geometry({ { 11, 0 }, 0x10000, 4096 }, { { 12, 0 }, 0x80000, 600 });
	Geometry({ { 7, 8192 }, 0x900000 + 8192, 4096 }, { { 7, 12288 }, 0x900000 + 12288, 640 });
	std::puts("LeasedPlaceTests: ok");
}
