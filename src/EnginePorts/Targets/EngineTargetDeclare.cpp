/**
* @brief The engine targets' declaration: the plans, DeclareSet (every target declared, version 0's objects in the engine's fields),
* InstallHandles (the tripwire handles in the fields) and CheckFields.
*/
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "EnginePorts/Targets/EngineTargetSetInternal.h"
#include "RenderGraph/Frame/MemoryDemand.h"

namespace RenderGraph::Engine::Targets
{
	namespace
	{
		const UnbackedColour* FindUnbacked(std::uint32_t a_target)
		{
			for (const auto& entry : kUnbackedColours)
				if (entry.target == a_target)
					return &entry;
			return nullptr;
		}

		bool GuestsInstalled()
		{
			const auto& data = Renderer()->GetRuntimeData();
			return Tripwire::IsHandle(static_cast<const void*>(data.context)) && Tripwire::IsHandle(static_cast<const void*>(data.forwarder));
		}

		// --- DeclareSet ---

		GraphResources::Export ExportsOf(std::uint32_t a_bindFlags)
		{
			auto exports = GraphResources::Export::SRV;
			if (a_bindFlags & D3D11_BIND_RENDER_TARGET)
				exports = exports | GraphResources::Export::RTV;
			if (a_bindFlags & D3D11_BIND_UNORDERED_ACCESS)
				exports = exports | GraphResources::Export::UAV;
			if (a_bindFlags & D3D11_BIND_DEPTH_STENCIL)
				exports = exports | GraphResources::Export::DSV;
			return exports;
		}

		/**
		* @brief Every engine target is exported: the export is the marker for a user outside the graphs. In guest mode the image is
		* DXVK's, so no target is a candidate of ORG's frame placement. In native mode each version is an ORG texture and its D3D11
		* texture a native handle over it (Options::nativeOwned), which follows ORG's moves and placements. kFRAMEBUFFER joins
		* native's swap chain slot and keeps native's own images.
		*
		* Each target's lifetime comes from one table (ColourLifetime, DepthLifetime):
		* - Transient: contents that live within one frame, so in native mode the frame placement may place their versions: the
		*   G-buffer (kINDIRECT, kINDIRECT_DOWNSCALED, kRAWINDIRECT, kRAWINDIRECT_DOWNSCALED, kRAWINDIRECT_PREVIOUS and its
		*   DOWNSCALED), kSHADOW_MASK, kSNOW_SWAP, the kMAIN, kREFRACTION_NORMALS and kUNDERWATER_MASK copies, and depth
		*   kPOST_ZPREPASS_COPY. Guest mode keeps them Persistent: DXVK owns the images, so nothing could place them.
		* - History: read in a later frame. kMAIN_COPY, kREFRACTION_NORMALS, kUNDERWATER_MASK, kWATER_DISPLACEMENT and its SWAP,
		*   depth kMAIN_COPY (the next frame reads them); kNORMAL_TAAMASK_SSRMASK
		*   and its SWAP (parity); the temporal accumulations (kTEMPORAL_AA_ACCUMULATION, _UI_ACCUMULATION and _WATER, 1 and 2),
		*   kWATER_1/2, and the _PREVIOUS targets kSAO_RAWAO_PREVIOUS (and DOWNSCALED) and kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS.
		*   They are born undefined, as the Persistent ones are: the engine writes each before it reads it in a new frame.
		* - Persistent: everything else. Kept frames (kMENUBG, kSHADOWMAPS_ESRAM, kBOOK_TEXT depth), users outside the graphs
		*   (kSAVE_GAME_SCREENSHOT, a D3D11 readback; kRAW_WATER, its clear on the native context), kMOTION_VECTOR and depth kMAIN
		*   (an SDK upscaler's evaluate uses them through legacy interop, which the frame placement never places, and each frame's
		*   first write to them is the engine's clear, which may not write), and targets whose use the table does not single out.
		* History and Persistent targets keep memory of their own, and both carry their contents across a move.
		* The engine's own clears, copies and ImageSpace draws that write these are marked MayNotWrite, since each runs only when
		* the engine makes it. The frame placement leaves out a target whose first use in the frame is such a write.
		*/
		GraphResources::Options TwinOptions(std::uint32_t a_bindFlags, GraphResources::Lifetime a_lifetime = GraphResources::Lifetime::Persistent)
		{
			using GraphResources::Lifetime;
			const bool placed = a_lifetime == Lifetime::Transient && Native::Active();
			const auto lifetime = a_lifetime == Lifetime::Transient && !placed ? Lifetime::Persistent : a_lifetime;
			GraphResources::Options options{ .lifetime = lifetime, .d3d11 = ExportsOf(a_bindFlags), .versioned = true, .nativeOwned = true };
			if (lifetime == Lifetime::History)
				options.birth = Frame::Birth::Undefined();
			return options;
		}

		/** @brief A colour target's lifetime (TwinOptions). a_copy: its textureCopy twin. */
		GraphResources::Lifetime ColourLifetime(std::uint32_t a_index, bool a_copy)
		{
			using GraphResources::Lifetime;
			if (a_copy)
				return a_index == RT::kMAIN || a_index == RT::kREFRACTION_NORMALS || a_index == RT::kUNDERWATER_MASK ? Lifetime::Transient
				                                                                                                        : Lifetime::Persistent;
			switch (a_index) {
			case RT::kINDIRECT:
			case RT::kINDIRECT_DOWNSCALED:
			case RT::kRAWINDIRECT:
			case RT::kRAWINDIRECT_DOWNSCALED:
			case RT::kRAWINDIRECT_PREVIOUS:
			case RT::kRAWINDIRECT_PREVIOUS_DOWNSCALED:
			case RT::kSHADOW_MASK:
			case RT::kSNOW_SWAP:
				return Lifetime::Transient;
			case RT::kMAIN_COPY:
			case RT::kNORMAL_TAAMASK_SSRMASK:
			case RT::kNORMAL_TAAMASK_SSRMASK_SWAP:
			case RT::kWATER_DISPLACEMENT:
			case RT::kWATER_DISPLACEMENT_SWAP:
			case RT::kUNDERWATER_MASK:
			case RT::kREFRACTION_NORMALS:
			case RT::kSAO_RAWAO_PREVIOUS:
			case RT::kSAO_RAWAO_PREVIOUS_DOWNSCALED:
			case RT::kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS:
			case RT::kTEMPORAL_AA_ACCUMULATION_1:
			case RT::kTEMPORAL_AA_ACCUMULATION_2:
			case RT::kTEMPORAL_AA_UI_ACCUMULATION_1:
			case RT::kTEMPORAL_AA_UI_ACCUMULATION_2:
			case RT::kTEMPORAL_AA_WATER_1:
			case RT::kTEMPORAL_AA_WATER_2:
			case RT::kWATER_1:
			case RT::kWATER_2:
				return Lifetime::History;
			default:
				return Lifetime::Persistent;
			}
		}

		/** @brief A depth target's lifetime (TwinOptions). */
		GraphResources::Lifetime DepthLifetime(std::uint32_t a_index)
		{
			using Depth = RE::RENDER_TARGETS_DEPTHSTENCIL;
			if (a_index == static_cast<std::uint32_t>(Depth::kPOST_ZPREPASS_COPY))
				return GraphResources::Lifetime::Transient;
			if (a_index == static_cast<std::uint32_t>(Depth::kMAIN_COPY))
				return GraphResources::Lifetime::History;
			return GraphResources::Lifetime::Persistent;
		}

		/**
		* @brief What a colour target's memory waits for, or nothing for a target that always has it. A menu redraws these whole in every
		* frame it shows them, so nothing in them has to last. Their shape in EngineTargetShapes stays the full one.
		*/
		std::optional<Frame::MemoryDemand::Use> ColourDemand(std::uint32_t a_index)
		{
			using Use = Frame::MemoryDemand::Use;
			if (a_index >= RT::kBOOK_TEXT_0 && a_index <= RT::kBOOK_TEXT_3)
				return Use::Book;
			// Guest's Scaleform keeps a D3D11 view of the kLOCAL_MAP texture it finds when the map opens, and that view doesn't follow a new
			// version. Native reads the target through the graph.
			if (a_index == RT::kLOCAL_MAP_SWAP || (a_index == RT::kLOCAL_MAP && Native::Active()))
				return Use::LocalMap;
			return std::nullopt;
		}

		/** @brief ColourDemand for a depth target: the book's displays mask in kBOOK_TEXT. */
		std::optional<Frame::MemoryDemand::Use> DepthDemand(std::uint32_t a_index)
		{
			return a_index == static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kBOOK_TEXT) ? std::optional(Frame::MemoryDemand::Use::Book) : std::nullopt;
		}

		/** @brief The existence rule for a_demand. Without one the target always exists. */
		Frame::Existence ExistenceFor(const std::optional<Frame::MemoryDemand::Use>& a_demand)
		{
			return a_demand ? Frame::MemoryDemand::ExistsFor(*a_demand, {}) : Frame::Existence{};
		}

		template <class Twin>
		void Publish(const Frame::DeclaredTexture<Twin>& a_twin, const std::string& a_name)
		{
			if (!a_twin)
				RenderGraph::Fatal("engine targets", fmt::format("{} could not be declared", a_name));
			// Published at setup, so no reader's first ask publishes it inside a frame.
			PublishedResources::Publish(a_name, *a_twin);
		}

		/** @brief The display pair (DisplayColour, DisplayDepth), native mode only. */
		Frame::DeclaredTexture2D g_displayColour;
		Frame::DeclaredTexture2D g_displayDepth;

		/** @brief The local map's depth (LocalMapDepth), in both graph modes. */
		Frame::DeclaredTexture2D g_localMapDepth;

		/** @brief a_shape at the display size. */
		Shape AtDisplay(Shape a_shape, Frame::Vars::Extent2D a_display)
		{
			if (a_shape.width && a_display.width && a_display.height) {
				a_shape.width = a_display.width;
				a_shape.height = a_display.height;
			}
			return a_shape;
		}

		/**
		* @brief The display pair: kMAIN's and main depth's formats at the display size. Everything after the upscale reads and draws
		* the scene in them, so the world's targets can follow the render size alone.
		*
		* Both are Persistent, with memory of their own. A world frame fills them at the Upscale anchor, where an SDK upscaler
		* evaluates straight into DisplayColour (so it takes UAV) and the display client fills the rest. The frame that opens or closes
		* a menu can read them before it writes them, so they must keep what the frame before wrote. Placed, their memory holds other
		* targets in between, and on D3D12 the first barrier that reads them after a menu opens or closes then never finishes.
		*/
		void DeclareDisplayPair(const ShapeTable& a_table)
		{
			using GraphResources::Lifetime;
			namespace Vars = Frame::Vars;
			const auto colourName = std::string("Engine::DisplayColour");
			const auto colourFlags = a_table.colours[kMain].bindFlags | D3D11_BIND_UNORDERED_ACCESS;
			g_displayColour = Frame::DeclareTexture2D(
				colourName, Frame::DependsOn(Vars::EngineTargetShapes(), Vars::DisplaySize()),
				[colourFlags](const Frame::Inputs& a_in) {
					auto shape = AtDisplay(a_in.Get(Vars::EngineTargetShapes()).colours[kMain], a_in.Get(Vars::DisplaySize()));
					shape.bindFlags = colourFlags;
					return Desc2D(shape);
				},
				TwinOptions(colourFlags, Lifetime::Persistent));
			Publish(g_displayColour, colourName);
			const auto depthName = std::string("Engine::DisplayDepth");
			constexpr auto kMainDepth = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			g_displayDepth = Frame::DeclareTexture2D(
				depthName, Frame::DependsOn(Vars::EngineTargetShapes(), Vars::DisplaySize()),
				[](const Frame::Inputs& a_in) { return Desc2D(AtDisplay(a_in.Get(Vars::EngineTargetShapes()).depths[kMainDepth], a_in.Get(Vars::DisplaySize()))); },
				TwinOptions(a_table.depths[kMainDepth].bindFlags, Lifetime::Persistent));
			Publish(g_displayDepth, depthName);
		}

		/** @brief The local map's depth. Its pass clears it before its draws, so nothing in it has to last. */
		void DeclareLocalMapDepth(const ShapeTable& a_table)
		{
			namespace Vars = Frame::Vars;
			constexpr auto kMainDepth = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			constexpr auto kMap = static_cast<std::uint32_t>(RT::kLOCAL_MAP_SWAP);
			g_localMapDepth = Frame::DeclareTexture2D(
				"Engine::LocalMapDepth", Frame::DependsOn(Vars::EngineTargetShapes()),
				[](const Frame::Inputs& a_in) {
					const auto shapes = a_in.Get(Vars::EngineTargetShapes());
					auto shape = shapes.depths[kMainDepth];
					shape.width = shapes.colours[kMap].width;
					shape.height = shapes.colours[kMap].height;
					return Desc2D(shape);
				},
				TwinOptions(a_table.depths[kMainDepth].bindFlags), ExistenceFor(Frame::MemoryDemand::Use::LocalMap));
			if (!g_localMapDepth)
				RenderGraph::Fatal("engine targets", "the local map's depth could not be declared");
		}

		/**
		* @brief A colour target's twin. a_join is a slot its versions join (native's kFRAMEBUFFER), or null for its own. A joined twin
		* keeps native's images, so it is neither native-owned nor placed.
		*/
		Frame::DeclaredTexture2D DeclareColour(std::uint32_t a_index, bool a_copy, DXGI_FORMAT a_copyFormat, std::uint32_t a_bindFlags,
			std::shared_ptr<org::VersionedTexture> a_join = nullptr)
		{
			using namespace Frame;
			auto name = ColourName(a_index) + (a_copy ? " Copy" : "");
			auto options = TwinOptions(a_bindFlags, a_join ? GraphResources::Lifetime::Persistent : ColourLifetime(a_index, a_copy));
			if (a_join)
				options.nativeOwned = false;
			options.joinSlot = std::move(a_join);
			const auto demand = ColourDemand(a_index);
			// The map's displays can read the target some frames before its memory is there: they show nothing then.
			if (demand)
				options.birth = Birth::Zero();
			auto twin = DeclareTexture2D(
				name, DependsOn(Vars::EngineTargetShapes()),
				[a_index, a_copy, a_copyFormat](const Inputs& a_in) {
					const auto shape = a_in.Get(Vars::EngineTargetShapes()).colours[a_index];
					return Desc2D(a_copy ? CopyShape(shape, a_copyFormat) : shape);
				},
				options, ExistenceFor(demand));
			Publish(twin, name);
			return twin;
		}

		/**
		* @brief Records for the screen-sized chains' targets the first set did not make: the luminance chain's later steps and
		* kSAO_CAMERAZ's later mip views. A larger screen adds them (a display resolution change, a window grown past its start, a
		* monitor waking up), and an engine set or a native resize then finds them declared. A luminance step takes the last made
		* step's properties at 1x1 until a set sizes it; a mip view takes mip 0's properties at its level. The luminance targets swap
		* roles as the chain's length changes (the last step's 2x2 pair is made with UAV, the 1x1 pair without), so every one of them
		* takes UAV when any made one has it, and its flags never change between sets. First set only.
		*/
		void AddChainTargets()
		{
			auto& state = Set();
			std::string added;
			bool luminanceUav = false;
			for (std::uint32_t i = kLuminanceFirst; i <= kLuminanceLast; ++i)
				luminanceUav |= state.colours[i].made && state.colours[i].props.supportUnorderedAccess;
			const RenderTargetProperties* step = nullptr;
			for (std::uint32_t i = kLuminanceFirst; i <= kLuminanceLast; ++i) {
				auto& record = state.colours[i];
				if (record.made) {
					step = &record.props;
					continue;
				}
				if (record.known || !step)
					continue;
				record.props = *step;
				record.props.width = 1;
				record.props.height = 1;
				record.known = true;
				added += fmt::format("{}{}", added.empty() ? "" : ", ", ColourName(i));
			}
			for (std::uint32_t i = kLuminanceFirst; i <= kLuminanceLast; ++i)
				if (state.colours[i].known)
					state.colours[i].props.supportUnorderedAccess |= luminanceUav;
			const auto& camera = state.colours[kSaoCameraZ];
			const auto& mip0 = state.colours[kSaoMipFirst];
			if (camera.made && camera.props.allowMipGeneration && mip0.made && mip0.props.mipLevel == 0) {
				for (std::uint32_t level = 1; level < kSaoMipCount; ++level) {
					auto& record = state.colours[kSaoMipFirst + level];
					if (record.known)
						continue;
					record.props = mip0.props;
					record.props.mipLevel = static_cast<std::int32_t>(level);
					record.props.width = (std::max)(mip0.props.width >> level, 1u);
					record.props.height = (std::max)(mip0.props.height >> level, 1u);
					record.known = true;
					added += fmt::format("{}{}", added.empty() ? "" : ", ", ColourName(kSaoMipFirst + level));
				}
			}
			if (!added.empty())
				logger::info("[ORG] engine target set: declared for a larger screen, which adds them: {}", added);
		}

		/** @brief Which colour targets are declared, unbacked, the engine's own, or views of another. */
		void SortColours()
		{
			auto& state = Set();
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				if (!record.known)
					continue;
				// Native mode declares the camera depth (kNativeCameraZLevels), so it follows the render size with the world's targets.
				if (i != kFramebuffer && record.props.allowMipGeneration && !(i == kSaoCameraZ && Native::Active()))
					record.mode = Mode::EngineOwned;
				else if (i != kFramebuffer && record.props.mipLevel != -1)
					record.mode = Mode::MipView;  // settled below, once every source is sorted
				else if (const auto* unbacked = FindUnbacked(i)) {
					record.mode = Mode::Unbacked;
					record.unbacked = unbacked;
				} else
					record.mode = Mode::Backed;
			}
			std::string engineOwned, mipViews;
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				if (record.mode == Mode::EngineOwned)
					engineOwned += fmt::format("{}{}", engineOwned.empty() ? "" : ", ", ColourName(i));
				if (record.mode != Mode::MipView)
					continue;
				const auto source = record.props.textureTarget;
				const auto sourceMode = source < kColourSlots ? state.colours[source].mode : Mode::Unknown;
				if (sourceMode == Mode::EngineOwned) {
					record.mode = Mode::EngineOwned;
					engineOwned += fmt::format("{}{} (mip {} of {})", engineOwned.empty() ? "" : ", ", ColourName(i), record.props.mipLevel, ColourName(source));
					continue;
				}
				if (sourceMode != Mode::Backed && sourceMode != Mode::Unbacked)
					RenderGraph::Fatal("engine targets", fmt::format("{} views mip {} of {}, which is neither declared nor the engine's", ColourName(i), record.props.mipLevel, ColourName(source)));
				if (record.props.mipLevel != 0 && source != kSaoCameraZ)
					RenderGraph::Fatal("engine targets", fmt::format("{} views mip {} of {}, which the set declares with one mip", ColourName(i), record.props.mipLevel, ColourName(source)));
				mipViews += fmt::format("{}{} (of {})", mipViews.empty() ? "" : ", ", ColourName(i), ColourName(source));
			}
			logger::info("[ORG] engine target set: the engine's own (mip-generating and their mip views): {}; mip views of declared targets: {}",
				engineOwned.empty() ? "none" : engineOwned, mipViews.empty() ? "none" : mipViews);
		}
	}

	namespace detail
	{
		void ReleaseEngineColour(RE::BSGraphics::RenderTargetData& a_data, bool a_viewsOnly)
		{
			ReleaseField(a_data.UAV);
			ReleaseField(a_data.RTV);
			ReleaseField(a_data.SRV);
			if (a_viewsOnly)
				return;
			ReleaseField(a_data.SRVCopy);
			ReleaseField(a_data.textureCopy);
			ReleaseField(a_data.texture);
		}
	}

	namespace
	{
		void ReleaseEngineDepth(RE::BSGraphics::DepthStencilData& a_data)
		{
			for (auto& view : a_data.views)
				ReleaseField(view);
			for (auto& view : a_data.readOnlyViews)
				ReleaseField(view);
			ReleaseField(a_data.depthSRV);
			ReleaseField(a_data.stencilSRV);
			ReleaseField(a_data.texture);
		}

		void ReleaseEngineCube(RE::BSGraphics::CubemapRenderTargetData& a_data)
		{
			for (auto& view : a_data.cubeSideRTV)
				ReleaseField(view);
			ReleaseField(a_data.SRV);
			ReleaseField(a_data.texture);
		}
	}

	void PlanTarget(std::uint32_t a_target, const Plan& a_plan)
	{
		if (!Engine::GraphMode() || a_target >= kColourSlots)
			return;
		if (g_declared.load(std::memory_order_acquire))
			RenderGraph::Fatal("engine targets", fmt::format("{} plans {} after the targets were declared", a_plan.owner, ColourName(a_target)));
		Set().plans[a_target] = a_plan;
	}

	void DeclareSet()
	{
		if (!Engine::GraphMode())
			return;
		if (!RenderGraphRuntime::Get().IsActive())
			RenderGraph::Fatal("engine targets", fmt::format("the render graph is not active ({})", RenderGraphRuntime::Get().GetDisabledReason()));
		if (g_declared.load(std::memory_order_acquire))
			return;
		auto& state = Set();
		if (!state.colours[kMain].known)
			RenderGraph::Fatal("engine targets", "the engine's first set did not reach the create detours (kMAIN is unknown)");
		g_framebufferFormat.store(static_cast<std::uint32_t>(SwapChainFormat()), std::memory_order_release);
		// The engine makes kFRAMEBUFFER from the swap chain's buffer, not through the create detour, so its record is never seen
		// there. The set declares it anyway: its shape comes from the display size and the swap chain's format (ColourShape).
		if (auto& framebuffer = state.colours[kFramebuffer]; !framebuffer.known) {
			framebuffer.props = {};
			framebuffer.props.mipLevel = -1;
			framebuffer.known = true;
		}
		// Deferred reuses slots the PC engine never makes (the indirect targets). Their plan gives the whole shape. A plan that
		// only changes the engine's shape (HDR's) leaves a target the engine never made unknown.
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			auto& record = state.colours[i];
			const auto& plan = state.plans[i];
			if (record.known || !plan || !plan->mainSize || plan->format == DXGI_FORMAT_UNKNOWN || !plan->bindFlags)
				continue;
			record.props = {};
			record.props.width = state.colours[kMain].props.width;
			record.props.height = state.colours[kMain].props.height;
			record.props.format = static_cast<RE::BSGraphics::Format>(plan->format);
			record.props.supportUnorderedAccess = (plan->bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
			record.props.mipLevel = -1;
			record.known = true;
			logger::info("[ORG] engine target set: {} is not made by the engine; declared from {}'s plan", ColourName(i), plan->owner);
		}
		AddChainTargets();
		SortColours();
		// Native resizes size the set with SizesFor, never running the engine's set again.
		if (Native::Active()) {
			state.sizeSettings = ReadSizeSettings();
			CheckSizes(ScreenSize());
		}

		// The variables first: the declarations read the newest written values.
		const auto display = ScreenSize();
		auto& noise = state.volumes[kNoiseVolume];
		noise.shape = NoiseShape();
		if (!noise.shape.width || !noise.shape.height || !noise.shape.depthOrSlices)
			noise.shape = {};
		const auto table = BuildTable(display);
		RaiseShapeVariables(table, display);

		std::uint32_t declared = 0, unbacked = 0;
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			auto& record = state.colours[i];
			const auto& shape = table.colours[i];
			if (record.mode == Mode::Backed) {
				record.copyFormat = static_cast<DXGI_FORMAT>(record.props.format.underlying());
				// Native made kFRAMEBUFFER's slot with the swap chain, and the present copies it. The twin's versions join it.
				std::shared_ptr<org::VersionedTexture> join;
				if (i == kFramebuffer && Native::Active()) {
					join = Native::BackBufferSlot();
					if (!join)
						RenderGraph::Fatal("engine targets", "native mode made no kFRAMEBUFFER slot with its swap chain");
				}
				record.main = DeclareColour(i, false, DXGI_FORMAT_UNKNOWN, shape.bindFlags, std::move(join));
				if (shape.copy)
					record.copy = DeclareColour(i, true, record.copyFormat, D3D11_BIND_SHADER_RESOURCE);
				++declared;
				if (const auto& plan = state.plans[i]; plan && shape.format != record.copyFormat)
					logger::info("[ORG] {}: declared in format {}, as {} plans it (the engine asks for {})", ColourName(i), static_cast<int>(shape.format), plan->owner,
						static_cast<int>(record.copyFormat));
			} else if (record.mode == Mode::Unbacked) {
				record.copyFormat = static_cast<DXGI_FORMAT>(record.props.format.underlying());
				++unbacked;
			}
		}
		for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
			auto& record = state.depths[i];
			if (!record.known)
				continue;
			CheckDepthSlices(i, record.props.arraySize);
			const auto name = DepthName(i);
			record.main = Frame::DeclareTexture2D(
				name, Frame::DependsOn(Frame::Vars::EngineTargetShapes()),
				[i](const Frame::Inputs& a_in) { return Desc2D(a_in.Get(Frame::Vars::EngineTargetShapes()).depths[i]); },
				TwinOptions(table.depths[i].bindFlags, DepthLifetime(i)), ExistenceFor(DepthDemand(i)));
			Publish(record.main, name);
			++declared;
		}
		if (Native::Active())
			DeclareDisplayPair(table);
		if (table.colours[RT::kLOCAL_MAP_SWAP].width && table.depths[static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)].width)
			DeclareLocalMapDepth(table);
		for (std::uint32_t i = 0; i < kCubeSlots; ++i) {
			auto& record = state.cubes[i];
			if (!record.known)
				continue;
			const auto name = CubeName(i);
			record.main = Frame::DeclareTexture2D(
				name, Frame::DependsOn(Frame::Vars::EngineTargetShapes()),
				[i](const Frame::Inputs& a_in) { return Desc2D(a_in.Get(Frame::Vars::EngineTargetShapes()).cubes[i]); }, TwinOptions(table.cubes[i].bindFlags));
			Publish(record.main, name);
			++declared;
		}
		if (noise.shape.width) {
			// The 3D targets are made inside a frame, when volumetric lighting first renders. Declared now, so nothing is declared then.
			const auto name = VolumeName(kNoiseVolume);
			const auto desc = Desc3D(noise.shape);
			noise.main = Frame::DeclareTexture3D(
				name, Frame::Dependencies{}, [desc](const Frame::Inputs&) { return desc; },
				GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = GraphResources::Export::SRV | GraphResources::Export::UAV, .versioned = true });
			Publish(noise.main, name);
			TakeObject(noise.texture, noise.main->D3D11(), name);
			TakeObject(noise.srv, noise.main->SRV(), name + " SRV");
			TakeObject(noise.uav, noise.main->UAV(), name + " UAV");
			noise.known = true;
			++declared;
		} else {
			logger::warn("[ORG] engine target set: the noise volume's INI size (iVolumetricLightingNoiseTexture*:Display) is not readable; it is not declared");
		}

		// Version 0's objects, in place of the engine's first D3D11 objects.
		for (std::uint32_t i = 0; i < kColourSlots; ++i)
			if (state.colours[i].mode == Mode::Backed || state.colours[i].mode == Mode::Unbacked)
				BuildColour(i, table.colours[i]);
		for (std::uint32_t i = 0; i < kColourSlots; ++i)
			if (state.colours[i].mode == Mode::MipView)
				BuildColour(i, table.colours[i]);
		for (std::uint32_t i = 0; i < kDepthSlots; ++i)
			if (state.depths[i].main)
				BuildDepth(i);
		for (std::uint32_t i = 0; i < kCubeSlots; ++i)
			if (state.cubes[i].main)
				BuildCube(i);

		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			auto& record = state.colours[i];
			if (record.mode != Mode::Backed && record.mode != Mode::Unbacked && record.mode != Mode::MipView)
				continue;
			auto& data = ColourData(i);
			const auto name = ColourName(i);
			const auto graph = GraphOf(record.main);
			ReleaseEngineColour(data, record.mode == Mode::MipView);
			if (record.mode != Mode::MipView) {
				PutObject(data.texture, record.texture, name, graph);
				PutObject(data.textureCopy, record.textureCopy, name + " Copy", GraphOf(record.copy));
				PutObject(data.SRVCopy, record.srvCopy, name + " Copy SRV", GraphOf(record.copy));
			}
			PutObject(data.RTV, record.rtv, name + " RTV", graph);
			PutObject(data.SRV, record.srv, name + " SRV", graph);
			PutObject(data.UAV, record.uav, name + " UAV", graph);
		}
		AliasWindowViews();
		for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
			auto& record = state.depths[i];
			if (!record.main)
				continue;
			auto& data = DepthData(i);
			const auto name = DepthName(i);
			const auto graph = GraphOf(record.main);
			ReleaseEngineDepth(data);
			PutObject(data.texture, record.texture, name, graph);
			for (std::uint32_t slice = 0; slice < kMaxDepthSlices; ++slice) {
				PutObject(data.views[slice], record.views[slice], name, graph);
				PutObject(data.readOnlyViews[slice], record.readOnlyViews[slice], name, graph);
			}
			PutObject(data.depthSRV, record.depthSrv, name, graph);
			PutObject(data.stencilSRV, record.stencilSrv, name, graph);
		}
		for (std::uint32_t i = 0; i < kCubeSlots; ++i) {
			auto& record = state.cubes[i];
			if (!record.main)
				continue;
			auto& data = CubeData(i);
			const auto name = CubeName(i);
			const auto graph = GraphOf(record.main);
			ReleaseEngineCube(data);
			PutObject(data.texture, record.texture, name, graph);
			for (std::uint32_t face = 0; face < 6; ++face)
				PutObject(data.cubeSideRTV[face], record.faces[face], name, graph);
			PutObject(data.SRV, record.srv, name, graph);
		}

		state.adopted = table;
		state.adoptedSize = ReadEngineSize();
		state.wanted = state.adoptedSize;
		Frame::Revision::OnVersionsAdopted([] { OnVersionsAdopted(); });
		g_declared.store(true, std::memory_order_release);
		logger::info("[ORG] engine target set: {} targets declared, {} without memory, at {}x{}; kFRAMEBUFFER in format {}", declared, unbacked, display.width,
			display.height, g_framebufferFormat.load(std::memory_order_relaxed));
		for (const auto& entry : kUnbackedColours)
			if (state.colours[entry.target].mode == Mode::Unbacked)
				logger::info("[ORG] engine target set: {} has no memory (format {}): {}", ColourName(entry.target), static_cast<int>(table.colours[entry.target].format),
					entry.users);
		// Native mode's device and context are handles from the start. The guest ones come with the state setup hook.
		if (GuestsInstalled())
			InstallHandles();
	}

	void InstallHandles()
	{
		if (!Engine::GraphMode() || g_handles.load(std::memory_order_acquire))
			return;
		if (!g_declared.load(std::memory_order_acquire)) {
			logger::warn("[ORG] engine target set: the handles were asked for before the set was declared; they come with DeclareSet");
			return;
		}
		if (!GuestsInstalled())
			RenderGraph::Fatal("engine targets", "the engine's device and context are not tripwire handles, so the target fields cannot hold handles");
		auto& state = Set();
		for (std::uint32_t i = 0; i < kColourSlots; ++i)
			if (state.colours[i].mode == Mode::Backed || state.colours[i].mode == Mode::Unbacked)
				ColourHandles(i);
		for (std::uint32_t i = 0; i < kColourSlots; ++i)
			if (state.colours[i].mode == Mode::MipView)
				ColourHandles(i);
		for (std::uint32_t i = 0; i < kDepthSlots; ++i)
			if (state.depths[i].main)
				DepthHandles(i);
		for (std::uint32_t i = 0; i < kCubeSlots; ++i)
			if (state.cubes[i].main)
				CubeHandles(i);
		if (auto& noise = state.volumes[kNoiseVolume]; noise.known) {
			const auto name = VolumeName(kNoiseVolume);
			const auto graph = GraphOf(noise.main);
			MakeHandle(noise.texture, name, graph);
			MakeHandle(noise.srv, noise.texture.handle.get(), name + " SRV", graph);
			MakeHandle(noise.uav, noise.texture.handle.get(), name + " UAV", graph);
			const auto index = static_cast<std::uint16_t>(kNoiseVolume);
			Note(noise.texture.handle.get(), { Kind::Volume, index, View::Texture });
			Note(noise.srv.handle.get(), { Kind::Volume, index, View::Srv });
			Note(noise.uav.handle.get(), { Kind::Volume, index, View::Uav });
		}
		// Native mode: the set adopted native's kFRAMEBUFFER slot, so GetBuffer answers the field from now on.
		if (Native::Active()) {
			const auto& framebuffer = state.colours[kFramebuffer];
			if (framebuffer.mode != Mode::Backed || !framebuffer.main)
				RenderGraph::Fatal("engine targets", "kFRAMEBUFFER is not declared, so native present has no back buffer slot");
			Native::AdoptBackBufferSlot(framebuffer.main->Versioned(), framebuffer.texture.handle);
		}
		AliasWindowViews();
		g_handles.store(true, std::memory_order_release);
		logger::info("[ORG] engine target set: tripwire handles in the fields ({} handles known to Identify)", state.identify.size());
	}

	FrameAnchors::Texture DisplayColour()
	{
		if (!SetDeclared())
			return {};
		if (!g_displayColour)
			return Slot(Colour(kMain));
		return FrameAnchors::Texture(g_displayColour->Name(), g_displayColour->Versioned());
	}

	FrameAnchors::Texture DisplayDepth()
	{
		if (!SetDeclared())
			return {};
		if (!g_displayDepth)
			return Slot(Depth(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)));
		return FrameAnchors::Texture(g_displayDepth->Name(), g_displayDepth->Versioned());
	}

	ID3D11Texture2D* DisplayColourTexture()
	{
		return g_displayColour ? g_displayColour->D3D11() : nullptr;
	}

	FrameAnchors::Texture DisplayTwinOf(TargetRef a_target)
	{
		if (!g_displayColour || a_target.mip != 0)
			return {};
		if (a_target.kind == Kind::Colour && a_target.index == kMain)
			return DisplayColour();
		if (a_target.kind == Kind::Depth && a_target.index == static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN))
			return DisplayDepth();
		return {};
	}

	FrameAnchors::Texture LocalMapDepth()
	{
		return g_localMapDepth ? FrameAnchors::Texture(g_localMapDepth->Name(), g_localMapDepth->Versioned()) : FrameAnchors::Texture{};
	}

	std::optional<DemandTarget> DemandTargetOf(const ID3D11Resource* a_texture)
	{
		const auto ref = Identify(a_texture);
		if (!ref || ref->view != View::Texture || (ref->kind != Kind::Colour && ref->kind != Kind::Depth))
			return std::nullopt;
		const bool colour = ref->kind == Kind::Colour;
		const auto use = colour ? ColourDemand(ref->index) : DepthDemand(ref->index);
		if (!use)
			return std::nullopt;
		// The render thread's adopted shapes are its own. The newest written ones differ from them only during a resize.
		const auto table = std::make_unique<const ShapeTable>(Frame::Vars::Written(Frame::Vars::EngineTargetShapes()));
		const auto& shape = colour ? table->colours[ref->index] : table->depths[ref->index];
		if (!shape.width || !shape.height)
			return std::nullopt;
		return DemandTarget{ *use, Desc2D(shape) };
	}

	void CheckFields(std::string_view a_where)
	{
		if (!g_handles.load(std::memory_order_acquire))
			return;
		auto& state = Set();
		const auto check = [&](const void* a_field, const void* a_handle, std::uint32_t a_index, const char* a_what) {
			if (a_handle && a_field != a_handle)
				RenderGraph::Fatal("engine targets", fmt::format("{}'s {} field holds {} instead of its handle {} ({})", ColourName(a_index), a_what, a_field, a_handle, a_where));
		};
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			const auto& record = state.colours[i];
			if (record.mode != Mode::Backed && record.mode != Mode::Unbacked && record.mode != Mode::MipView)
				continue;
			const auto& data = ColourData(i);
			check(data.texture, record.texture.handle.get(), i, "texture");
			check(data.RTV, record.rtv.handle.get(), i, "RTV");
			check(data.SRV, record.srv.handle.get(), i, "SRV");
			check(data.UAV, record.uav.handle.get(), i, "UAV");
		}
	}
}
