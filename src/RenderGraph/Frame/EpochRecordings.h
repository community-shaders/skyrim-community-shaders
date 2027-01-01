#pragma once

#include "RenderGraph/Fatal.h"

#include <OpenRenderGraph/EpochRecordings.h>

#include <cstddef>
#include <string_view>
#include <variant>

/** @brief ORG's epoch recording requests and cache, with a failed recording fatal. */
namespace RenderGraph::Frame::EpochRecordings
{
	using org::epoch_recordings::AfterDrop;
	using org::epoch_recordings::Posting;

	template <class Key, std::size_t Keep, AfterDrop Rule, class Hash, class Payload = std::monostate>
	class Cache : public org::epoch_recordings::Cache<Key, Keep, Rule, Hash, Payload>
	{
	public:
		Cache() :
			org::epoch_recordings::Cache<Key, Keep, Rule, Hash, Payload>([](std::string_view a_what, std::string_view a_error) { RenderGraph::Fatal(a_what, a_error); })
		{}
	};
}
