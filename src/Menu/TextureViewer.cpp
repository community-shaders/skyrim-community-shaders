
#include "Menu/TextureViewer.h"

#include "I18n/I18n.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/ShaderBindings.h"
#include "Util.h"

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <vector>

#define I18N_KEY_PREFIX "common.texture_preview."

namespace TextureViewer
{
	namespace
	{
		namespace RF = RenderGraph::Frame;

#include "TextureViewerConstants.hlsli"

		constexpr auto kAnchor = FrameAnchors::Anchor::Overlay;
		// The viewer, the CS Editor's viewport and the weather maps, which may all show at once.
		constexpr std::size_t kMaxImages = 5;
		constexpr std::uint32_t kTile = 2048;
		constexpr std::string_view kImageName = "TextureViewer::Image";

		/** @brief Decides the program and view. */
		enum class Kind : std::uint8_t
		{
			Flat,
			Array,
			Volume,
			Cube,
		};

		struct Shape
		{
			Kind kind = Kind::Flat;
			bool integer = false;
			std::uint32_t width = 0, height = 0, slices = 1, mips = 1;
		};

		struct Source
		{
			FrameAnchors::Texture texture;
			Kind kind = Kind::Flat;
			bool integer = false;
			bool operator==(const Source&) const = default;
		};

		struct Block
		{
			ShaderBindings::Handle source, output, linear;
			ShaderBindings::Latch view;
		};

		struct Request
		{
			Source source;
			ViewConstants constants;
		};

		struct State
		{
			RF::Observed<std::vector<Source>> sources{ "TextureViewer" };
			RF::DeclaredTexture2D output;
			RF::DeclaredClientOf<const std::vector<Source>> client;  // a source for each tile
			org::OwnedDescriptorBinding linear;
			std::map<std::pair<Kind, bool>, RenderGraph::Programs::Fixed<ComputeProgram>> programs;
			std::vector<Request> requests;  // this frame's
		};

		State* s_state = nullptr;

		bool IsUnsigned(rhi::Format a_format)
		{
			using F = rhi::Format;
			static constexpr F kFormats[] = {
				F::R32G32B32A32_UInt, F::R32G32B32_UInt, F::R16G16B16A16_UInt, F::R32G32_UInt, F::R10G10B10A2_UInt,
				F::R8G8B8A8_UInt, F::R16G16_UInt, F::R32_UInt, F::R8G8_UInt, F::R16_UInt, F::R8_UInt
			};
			return std::ranges::contains(kFormats, a_format);
		}

		bool IsSigned(rhi::Format a_format)
		{
			using F = rhi::Format;
			static constexpr F kFormats[] = {
				F::R32G32B32A32_SInt, F::R32G32B32_SInt, F::R16G16B16A16_SInt, F::R32G32_SInt, F::R8G8B8A8_SInt,
				F::R16G16_SInt, F::R32_SInt, F::R8G8_SInt, F::R16_SInt, F::R8_SInt
			};
			return std::ranges::contains(kFormats, a_format);
		}

		/** @brief Nothing for a texture without a shader view or a variant of the shader. */
		std::optional<Shape> ShapeOf(const FrameAnchors::Texture& a_texture)
		{
			const auto resource = a_texture.Current();
			const org::TextureDescription* desc = nullptr;
			if (const auto* image = dynamic_cast<const org::PixelBuffer*>(resource.get()))
				desc = &image->GetDescription();
			else if (const auto* import = dynamic_cast<const org::ExternalTextureResource*>(resource.get()))
				desc = &import->GetDescription();
			if (!desc || !desc->hasSRV || desc->sampleCount > 1 || desc->imageDimensions.empty())
				return std::nullopt;
			const auto format = desc->srvFormat == rhi::Format::Unknown ? desc->format : desc->srvFormat;
			Shape shape{ .integer = IsUnsigned(format),
				.width = static_cast<std::uint32_t>(desc->imageDimensions[0].width),
				.height = static_cast<std::uint32_t>(desc->imageDimensions[0].height),
				.mips = (std::max)(resource->GetMipLevels(), 1u) };
			if (IsSigned(format) || (desc->isCubemap && (desc->isArray || shape.integer)))
				return std::nullopt;
			if (desc->type == rhi::ResourceType::Texture3D) {
				shape.kind = Kind::Volume;
				shape.slices = (std::max)(desc->depth, 1u);
			} else if (desc->isCubemap) {
				shape.kind = Kind::Cube;
				shape.slices = 6;
			} else if (desc->isArray) {
				shape.kind = Kind::Array;
				shape.slices = (std::max)(desc->arraySize, 1u);
			}
			return shape;
		}

		/** @brief The next revision waits for the build. */
		void QueueProgram(const Source& a_source)
		{
			auto& program = s_state->programs[{ a_source.kind, a_source.integer }];
			if (program)
				return;
			ComputeProgram::Desc desc{ .source = "TextureViewer.cs.hlsl", .constantWords = ShaderBindings::Words<Block>() };
			std::vector<std::pair<std::string, std::string>> defines;
			if (a_source.kind == Kind::Array)
				defines.emplace_back("ARRAY", "1");
			else if (a_source.kind == Kind::Volume)
				defines.emplace_back("VOLUME", "1");
			else if (a_source.kind == Kind::Cube)
				defines.emplace_back("CUBE", "1");
			if (a_source.integer)
				defines.emplace_back("INTEGER", "1");
			desc.defines = RenderGraph::AnchorPasses::Defines(defines);
			program = RenderGraph::Programs::Queue("TextureViewer", std::move(desc));
		}

		bool Make(const std::vector<Source>& a_sources, FrameAnchors::ClientDesc& a_client)
		{
			using namespace RenderGraph::AnchorPasses;
			Builder builder(kAnchor, std::string(kClientId), 100);
			for (std::size_t i = 0; i < a_sources.size(); ++i) {
				const auto& source = a_sources[i];
				builder.Add(Dispatch{ .name = fmt::format("tile{}", i),
					.program = s_state->programs.at({ source.kind, source.integer }).Get(),
					.bindings = { source.kind == Kind::Array ? Bind::SrvArray(source.texture) :
								  source.kind == Kind::Cube  ? Bind::SrvCube(source.texture) :
															   Bind::Srv(source.texture),
						Bind::Uav(*s_state->output), Bind::Handle(s_state->linear.Index()), Bind::Latch<ViewConstants>() },
					.prepare = [i, source](Run<ViewConstants>& a_run) {
						// What the frame's UI asked for may already be another texture.
						const auto& requests = s_state->requests;
						if (i >= requests.size() || !(requests[i].source == source))
							return;
						const auto& constants = requests[i].constants;
						a_run.Dispatch(constants, { (constants.Tile.y + 7) / 8, (constants.Tile.z + 7) / 8 });
					} });
			}
			a_client.active = [] { return !s_state->requests.empty(); };
			builder.Finish(a_client);
			return true;
		}
	}

	void Setup()
	{
		if (s_state)
			return;
		// Never destroyed, since its variable is bound for the session.
		s_state = new State;
		auto& state = *s_state;
		state.sources.Observe({});
		state.linear = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
		const auto depends = RF::DependsOn(state.sources.Var());
		const auto desc = [](const RF::Inputs& a_in) {
			const auto* sources = s_state->sources.Get(a_in);
			const auto count = sources ? static_cast<UINT>(sources->size()) : 0u;
			D3D11_TEXTURE2D_DESC image{};
			image.Width = count ? kTile * count : 1;
			image.Height = count ? kTile : 1;
			image.MipLevels = image.ArraySize = image.SampleDesc.Count = 1;
			image.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			image.Usage = D3D11_USAGE_DEFAULT;
			image.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			return image;
		};
		// Persistent, since the ImGui pass also declares it on frames that write no tile.
		state.output = RF::DeclareTexture2D(std::string(kImageName), depends, desc, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
		state.client = RF::DeclareKeyedClient<std::vector<Source>>(
			std::string(kClientId), depends,
			[](const RF::Inputs& a_in) -> std::optional<std::vector<Source>> {
				const auto* sources = s_state->sources.Get(a_in);
				if (!sources || sources->empty())
					return std::nullopt;
				return *sources;
			},
			Make);
	}

	void BeginFrame()
	{
		if (!s_state)
			return;
		std::vector<Source> sources;
		for (const auto& request : s_state->requests)
			sources.push_back(request.source);
		s_state->requests.clear();
		s_state->sources.Observe(sources);
	}

	FrameAnchors::Texture Output() { return RenderGraph::AnchorPasses::TextureOf(*s_state->output); }

	bool IsOutput(std::uint64_t a_texture) { return a_texture == reinterpret_cast<std::uintptr_t>(&s_state); }

	void Image(const FrameAnchors::Texture& a_texture, const View& a_view, float a_width)
	{
		if (!s_state || !a_texture) {
			Util::Text::WrappedSecondary("%s", T(TKEY("debug_texture_unavailable"), "Not loaded or not generated yet."));
			return;
		}
		const auto shape = ShapeOf(a_texture);
		const auto tile = s_state->requests.size();
		if (!shape || tile >= kMaxImages) {
			Util::Text::WrappedSecondary("%s", T(TKEY("unsupported"), "This texture can't be shown."));
			return;
		}
		const std::uint32_t mip = (std::min)(a_view.mip, shape->mips - 1);
		const std::uint32_t width = (std::max)(shape->width >> mip, 1u), height = (std::max)(shape->height >> mip, 1u);
		const float fit = (std::min)(static_cast<float>(kTile) / static_cast<float>((std::max)(width, height)), 1.0f);
		const auto tileWidth = (std::max)(static_cast<std::uint32_t>(static_cast<float>(width) * fit), 1u);
		const auto tileHeight = (std::max)(static_cast<std::uint32_t>(static_cast<float>(height) * fit), 1u);
		const float low = std::isfinite(a_view.range[0]) ? a_view.range[0] : 0.0f;
		const float high = std::isfinite(a_view.range[1]) ? a_view.range[1] : low + 1.0f;
		const Request request{ .source = { a_texture, shape->kind, shape->integer },
			.constants = { .Tile = { static_cast<std::uint32_t>(tile) * kTile, tileWidth, tileHeight, a_view.smooth && shape->kind == Kind::Flat ? 1u : 0u },
				.Source = { mip, (std::min)(a_view.slice, shape->slices - 1), a_view.channel, a_view.densityWeighted ? 1u : 0u },
				.Range = { low, high, a_view.paperWhite, 0.0f } } };
		QueueProgram(request.source);
		s_state->requests.push_back(request);

		const ImVec2 size{ a_width, a_width * static_cast<float>(height) / static_cast<float>(width) };
		const auto held = s_state->client.Held(kAnchor);
		if (!held || !held.Draws() || tile >= held->size() || !((*held)[tile] == request.source)) {
			ImGui::Dummy(size);
			return;
		}
		// Between the centres of the tile's outer texels, so the filter reads nothing outside the tile.
		const float across = static_cast<float>(held->size() * kTile);
		const float left = static_cast<float>(request.constants.Tile.x);
		const ImVec2 from{ (left + 0.5f) / across, 0.5f / kTile };
		const ImVec2 to{ (left + static_cast<float>(tileWidth) - 0.5f) / across, (static_cast<float>(tileHeight) - 0.5f) / kTile };
		ImGui::Image(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(&s_state)), size, from, to);
	}

	void DrawPanel()
	{
		static std::string selected;
		static ImGuiTextFilter filter;
		static View view;

		if (!s_state)
			return;
		const auto twins = GraphResources::LiveTextures();
		if (ImGui::BeginCombo(T(TKEY("texture"), "Texture"), selected.empty() ? T(TKEY("none"), "None") : selected.c_str(), ImGuiComboFlags_HeightLargest)) {
			filter.Draw(T(TKEY("filter"), "Filter"));
			if (Util::Selectable(T(TKEY("none"), "None"), selected.empty()))
				selected.clear();
			for (const auto& [name, twin] : twins) {
				// The viewer's passes write this one.
				if (name == kImageName || !filter.PassFilter(name.c_str()))
					continue;
				// Its bytes belong to other textures once its own stage has used it.
				const Util::DisableGuard disable(twin->Aliasable());
				if (Util::Selectable(name.c_str(), name == selected)) {
					selected = name;
					view = {};
				}
			}
			ImGui::EndCombo();
		}
		Util::SettingHint(T(TKEY("texture_hint"),
			"Every texture of the renderer, by feature. Greyed out textures share their memory with others within a frame and can't be shown."));
		if (selected.empty())
			return;

		const auto found = twins.find(selected);
		const auto texture = found == twins.end() || found->second->Aliasable() ? FrameAnchors::Texture{} : RenderGraph::AnchorPasses::TextureOf(*found->second);
		const auto shape = texture ? ShapeOf(texture) : std::nullopt;
		if (shape) {
			const auto slider = [](const char* a_label, std::uint32_t& a_value, std::uint32_t a_count) {
				int value = static_cast<int>((std::min)(a_value, a_count - 1));
				if (a_count > 1)
					ImGui::SliderInt(a_label, &value, 0, static_cast<int>(a_count) - 1, "%d", ImGuiSliderFlags_AlwaysClamp);
				a_value = static_cast<std::uint32_t>(value);
			};
			slider(T(TKEY("debug_texture_mip"), "Mip level"), view.mip, shape->mips);
			const std::uint32_t slices = shape->kind == Kind::Volume ? (std::max)(shape->slices >> view.mip, 1u) : shape->slices;
			slider(T(TKEY("slice"), "Slice"), view.slice, slices);
			const char* channels[] = { "RGB", "R", "G", "B", "A" };
			int channel = static_cast<int>(view.channel);
			ImGui::Combo(T(TKEY("debug_texture_channel"), "Channel"), &channel, channels, IM_ARRAYSIZE(channels));
			view.channel = static_cast<std::uint32_t>(channel);
			ImGui::DragFloat2(T(TKEY("debug_texture_range"), "Display range"), view.range.data(), 0.01f);
			if (Util::Button(T(TKEY("debug_texture_reset_range"), "Reset display range")))
				view.range = { 0.0f, 1.0f };
			ImGui::Text(T(TKEY("debug_texture_dimensions"), "%u x %u x %u"), (std::max)(shape->width >> view.mip, 1u), (std::max)(shape->height >> view.mip, 1u), slices);
		}
		Image(texture, view, (std::max)(ImGui::GetContentRegionAvail().x, 1.0f));
	}
}

#undef I18N_KEY_PREFIX
