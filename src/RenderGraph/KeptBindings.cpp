#include "RenderGraph/KeptBindings.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/UndeclaredAccess.h"

#include <algorithm>

namespace RenderGraph
{
	namespace
	{
		// A view unused for this many frames is dropped, which releases its reference and its import.
		constexpr std::uint64_t kIdleFrames = 60;
	}

	Util::Resolved<const KeptBindings::Kept*> KeptBindings::Resolve(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::source_location a_where)
	{
		using Result = Util::Resolved<const Kept*>;
		if (!a_view)
			return Result::Empty();
		auto& textures = ::DCLF::GpuTextures::Get();
		const std::uint32_t generation = textures.Generation();
		const std::uint64_t frame = Frame::Driver::Current().frame;
		if (frame != prunedFrame) {
			prunedFrame = frame;
			std::erase_if(entries, [&](const Entry& a_entry) { return a_entry.generation != generation || a_entry.lastFrame + kIdleFrames < frame; });
		}
		const auto found = std::ranges::find_if(entries, [&](const Entry& a_entry) { return a_entry.key.get() == a_view; });
		if (found != entries.end() && !UndeclaredAccess::On() && found->generation == generation && !::DCLF::GpuTextures::Superseded(found->kept.owner.get())) {
			found->lastFrame = frame;
			return Result::Ready(&found->kept);
		}
		::DCLF::GpuTextures::Binding binding;
		if (const auto outcome = textures.ResolveBinding(a_view, a_sourceTag, a_where).Take(binding); !outcome.Ready()) {
			if (found != entries.end())
				entries.erase(found);
			return outcome.answer == Util::Answer::Pending ? Result::Pending(outcome.wake, outcome.why) :
			       outcome.answer == Util::Answer::Failed  ? Result::Failed(outcome.wake, outcome.why) :
			                                                 Result::Never(outcome.why);
		}
		Entry* entry = found != entries.end() ? &*found : &entries.emplace_back();
		if (!entry->key) {
			entry->key.copy_from(a_view);
			// One reference for every frame that holds this view, released once the last of them retires.
			a_view->AddRef();
			entry->kept.view = std::shared_ptr<const void>(a_view, [](const void* a_held) {
				static_cast<ID3D11ShaderResourceView*>(const_cast<void*>(a_held))->Release();
			});
		}
		entry->kept.index = binding.index;
		entry->kept.owner = std::move(binding.owner);
		entry->generation = generation;
		entry->lastFrame = frame;
		return Result::Ready(&entry->kept);
	}
}
