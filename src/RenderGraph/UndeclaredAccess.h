#pragma once

#include <cstdint>
#include <memory>
#include <source_location>
#include <string_view>

struct ID3D11Buffer;
struct ID3D11ShaderResourceView;

namespace org
{
	class Resource;
}

/**
* @brief The undeclared-access check of development builds. A raw bindless index or buffer ref bypasses the declarations, so the graph
* neither transitions the resource nor orders it after its writers; one of a resource the graph should track stops the game where mismatches do, and warns elsewhere. Immutable
* resources, textures that only shaders read, host feedback buffers and views noted inside a DeclaredViewScope pass. Any thread.
*/
namespace RenderGraph::UndeclaredAccess
{
	/** @brief Never in release builds. */
	bool On();

	/** @brief A raw index of a_view's resource. */
	void NoteView(ID3D11ShaderResourceView* a_view, std::string_view a_what, std::source_location a_where);

	/** @brief A raw ref of a D3D11 buffer. */
	void NoteBuffer(ID3D11Buffer* a_buffer, std::string_view a_what, std::source_location a_where);

	/** @brief A raw index or ref of an ORG resource. */
	void NoteResource(const org::Resource& a_resource, std::string_view a_what, std::source_location a_where);

	/** @brief A raw ref of a BasicRHI buffer by handle. */
	void NoteRhiBuffer(std::uint32_t a_index, std::uint32_t a_generation, std::source_location a_where);

	/** @brief a_resource was made with its contents and is only read. Its creator calls it while On(). */
	void NoteImmutable(const std::shared_ptr<org::Resource>& a_resource);

	/** @brief Shaders write a_resource unordered, and the CPU or a copy reads words that need no ordering. Its creator calls it while On(). */
	void NoteHostFeedback(const std::shared_ptr<org::Resource>& a_resource);

	/** @brief For the scope, raw views noted on this thread are fallbacks for reads the caller's pass declares. */
	class DeclaredViewScope
	{
	public:
		DeclaredViewScope();
		~DeclaredViewScope();
		DeclaredViewScope(const DeclaredViewScope&) = delete;
		DeclaredViewScope& operator=(const DeclaredViewScope&) = delete;

	private:
		bool previous = false;
	};

	/** @brief Names the epoch in the messages of this thread. */
	class EpochScope
	{
	public:
		explicit EpochScope(const char* a_label);
		~EpochScope();
		EpochScope(const EpochScope&) = delete;
		EpochScope& operator=(const EpochScope&) = delete;

	private:
		const char* previous = nullptr;
	};
}
