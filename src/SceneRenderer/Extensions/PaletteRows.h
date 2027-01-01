#pragma once

// What the palette rows classes' callbacks get. Each object is valid for that call only.

#include "SceneRenderer/Api/FrameValues.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <type_traits>

struct ID3D11Buffer;

namespace SceneRenderer
{
	struct FrameGlobals;
}

namespace SceneRenderer::Api
{
	// The geometry slot a class's draws read. units goes in and the rest comes out. Core resolves the slot by key, which must be the
	// feature's own address and never an engine TriShape's.
	struct PaletteGeometrySource
	{
		std::uint32_t units = 0;
		const void* key = nullptr;
		ID3D11Buffer* vertexBuffer = nullptr;
		ID3D11Buffer* indexBuffer = nullptr;
		std::uint64_t vertexDesc = 0;
		std::uint32_t vertexCount = 0, indexCount = 0;
	};

	// The kick writes it, and the run and chunks read it as the class's type.
	struct PaletteRowsInput
	{
		alignas(16) std::array<std::byte, kPaletteRowsInputBytes> bytes{};

		template <class T>
		T& As()
		{
			static_assert(sizeof(T) <= kPaletteRowsInputBytes && alignof(T) <= 16 && std::is_trivially_copyable_v<T>);
			return *std::launder(reinterpret_cast<T*>(bytes.data()));
		}
		template <class T>
		const T& As() const
		{
			static_assert(sizeof(T) <= kPaletteRowsInputBytes && alignof(T) <= 16 && std::is_trivially_copyable_v<T>);
			return *std::launder(reinterpret_cast<const T*>(bytes.data()));
		}
	};

	class PaletteRowsKick
	{
	public:
		std::uint64_t seq = 0;
		PaletteRowsInput& input;
	};

	// An item of the class with a block, in run order.
	struct PaletteRowsItem
	{
		const void* geometry = nullptr;  // its BSGeometry as a key. The run holds it.
		void* state = nullptr;           // set by beginRun, handed back in the item's write
		std::uint32_t listed = 0;        // its place in the run's list
	};

	// For beginRun and endRun.
	class PaletteRowsRun
	{
	public:
		const PaletteRowsInput& input;
		std::span<PaletteRowsItem> items;
	};

	// An item's write in a chunk. Core's sample goes in, and the block's rows and placement come out.
	struct PaletteRowsWrite
	{
		void* state = nullptr;     // its PaletteRowsItem::state
		bool firstPerson = false;  // the game half takes a first-person item's row
		std::uint32_t rows = 0;
		float* palette = nullptr;  // rows float4s, all for the class to write
		// Out: the placement row's world as row-major 3x4, its previous world, and bound. placed false keeps Core's sample.
		float world[12]{};
		float bound[4]{};
		bool placed = false;
		// Out, first person: the rows are in the space of world, so a render may draw world between two samples, as it does the arms that
		// carry the item. False for rows whose own positions hold the motion (world space particles): a render then draws the newest world.
		// Either way world and bound move with the first-person view it draws.
		bool blends = false;
		// Out, only for a class with an expand: an immutable copy of what the block is expanded from, given to every render's expand.
		// palette is then left unwritten. Released on DCLF's pool, so it holds no engine reference.
		std::shared_ptr<const void> held;
	};

	class PaletteRowsChunk
	{
	public:
		const PaletteRowsInput& input;
		std::span<PaletteRowsWrite> writes;
	};
}

namespace SceneRenderer::Api
{
	// The camera a render draws with: its world rotation (row-major, as NiCamera's world.rotate) and its eye.
	struct PaletteRowsCamera
	{
		float rotation[9]{};
		float eye[3]{};
		bool valid = false;

		bool operator==(const PaletteRowsCamera&) const = default;
	};

	// A block a render expands.
	struct PaletteRowsExpandWrite
	{
		const void* held = nullptr;  // the copy its latest write handed over, valid for the call

		// The drawn camera, valid for the call. For a first-person block its sample's anchor, from which the render moves the placement row, and
		// with it the quads' facing and order, to the view it draws.
		const PaletteRowsCamera* camera = nullptr;
		std::uint32_t rows = 0;
		float* palette = nullptr;  // rows float4s, the block's drawn rows

		// In and out: the rows past which the drawn rows are all zero (rows when not known). The class writes rows [0, max(in, out)) only, so
		// a block's unused capacity is not written or sent every render.
		std::uint32_t liveRows = 0;
	};

	// Upload job, render half: no engine reads. A block's camera is invalid when the render has none.
	class PaletteRowsExpand
	{
	public:
		std::span<PaletteRowsExpandWrite> writes;
	};
}

namespace SceneRenderer::Extensions
{
	// Null for None or no registration.
	const Api::PaletteRowsContribution* PaletteRows(Api::FrameValueItemClass a_class);
	// Scene lane. 0 without a class.
	std::uint32_t PaletteRowsOf(Api::FrameValueItemClass a_class, std::uint32_t a_units);
	// Scene lane, per record write. False when there is no slot yet.
	bool PaletteGeometryOf(Api::FrameValueItemClass a_class, std::uint32_t a_units, Api::PaletteGeometrySource& a_source);
}
