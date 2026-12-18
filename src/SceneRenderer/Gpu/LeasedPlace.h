#pragma once

// Whether what a GPU record names lies in the memory its leases keep.

#include "RenderGraph/BufferRef.h"

#include <cstdint>

namespace SceneRenderer
{
	/** @brief a_bytes bytes at a_ref lie in a_place, which has a ref, an address and a size. */
	template <class Place>
	bool RefIn(const Place& a_place, RenderGraph::BufferRef a_ref, std::uint64_t a_bytes)
	{
		return a_ref && a_ref.viewSlot == a_place.ref.viewSlot && a_ref.byteOffset >= a_place.ref.byteOffset &&
		       std::uint64_t(a_ref.byteOffset) - a_place.ref.byteOffset + a_bytes <= a_place.size;
	}

	template <class Place>
	bool AddressIn(const Place& a_place, std::uint64_t a_address, std::uint64_t a_bytes)
	{
		return a_address && a_address >= a_place.address && a_address - a_place.address + a_bytes <= a_place.size;
	}

	/** @brief What of a geometry slot lies outside its leases, or null. a_row is the GPU's row, a_record the tables' record of the slot. */
	template <class Row, class Record, class Place>
	const char* GeometryOutsideLease(const Row& a_row, const Record& a_record, const Place& a_vertices, const Place& a_indices)
	{
		// A free slot, or one whose buffers could not be leased.
		if (!a_row.vertexBufferRef && !a_row.indexBufferAddress && !a_record.vertexRef && !a_record.indexRef)
			return nullptr;
		if (!RefIn(a_vertices, a_row.vertexBufferRef, a_row.vertexBufferSize))
			return "the row's vertex ref";
		if (!AddressIn(a_indices, a_row.indexBufferAddress, a_row.indexBufferSize))
			return "the row's index address";
		if (!RefIn(a_vertices, a_record.vertexRef, a_record.vertexBytes) || !AddressIn(a_vertices, a_record.vertexAddress, a_record.vertexBytes))
			return "the record's vertices";
		if (!RefIn(a_indices, a_record.indexRef, a_record.indexBytes) || !AddressIn(a_indices, a_record.indexAddress, a_record.indexBytes))
			return "the record's indices";
		return nullptr;
	}

	/** @brief The same for a mesh row that names its buffers by ref only, without their sizes: their first vertex and index. */
	template <class Row, class Place>
	const char* MeshOutsideLease(const Row& a_row, const Place& a_vertices, const Place& a_indices)
	{
		if (!a_row.vertexRef && !a_row.indexRef)
			return nullptr;
		if (!RefIn(a_vertices, a_row.vertexRef, a_row.vertexStride))
			return "the row's vertex ref";
		if (!RefIn(a_indices, a_row.indexRef, sizeof(std::uint16_t)))
			return "the row's index ref";
		return nullptr;
	}
}
