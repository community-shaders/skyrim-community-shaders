/** @brief The engine targets' declaration: the plans, DeclareSet, InstallHandles and CheckFields. */
#include "EnginePorts/Targets/EngineTargetSetInternal.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/Native/Presentation.h"

namespace RenderGraph::Engine::Targets
{
	namespace
	{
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
		 * @brief Every engine target is exported for users outside the graphs. The D3D11 texture is a native handle over the
		 * version's ORG texture, which follows ORG's moves and placements.
		 *
		 * - Transient: contents that live within one frame, so the frame placement may place their versions.
		 * - History: read in a later frame, but the engine writes each before it reads it in a new frame, so a new version's birth asks for no contents.
		 * - Persistent: everything else. Kept frames (kMENUBG, kSHADOWMAPS_ESRAM, kBOOK_TEXT depth), users outside the graphs (kSAVE_GAME_SCREENSHOT,
		 *   a D3D11 readback, and kRAW_WATER, its clear on the native context), and kMOTION_VECTOR and depth kMAIN, which an SDK upscaler uses through
		 *   legacy interop and whose first write in a frame is a clear that may not run.
		 *
		 * The engine's own clears, copies and ImageSpace draws are marked MayNotWrite, since each runs only when the engine makes it. The frame
		 * placement leaves out a target whose first use in the frame is such a write.
		 */
		GraphResources::Options TwinOptions(std::uint32_t a_bindFlags, GraphResources::Lifetime a_lifetime = GraphResources::Lifetime::Persistent)
		{
			using GraphResources::Lifetime;
			GraphResources::Options options{ .lifetime = a_lifetime, .d3d11 = ExportsOf(a_bindFlags), .versioned = true };
			if (a_lifetime == Lifetime::History)
				options.birth = Frame::Birth::Undefined();
			return options;
		}

		/** @brief See TwinOptions. a_copy: its textureCopy twin. */
		GraphResources::Lifetime ColourLifetime(std::uint32_t a_index, bool a_copy)
		{
			using GraphResources::Lifetime;
			if (a_copy)
				return a_index == RT::kMAIN || a_index == RT::kREFRACTION_NORMALS || a_index == RT::kUNDERWATER_MASK ? Lifetime::Transient : Lifetime::Persistent;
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
			case RT::kSAO_RAWAO_PREVIOUS_DOWNSCALED:
			case RT::kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS:
			case RT::kTEMPORAL_AA_WATER_1:
			case RT::kTEMPORAL_AA_WATER_2:
			case RT::kWATER_1:
			case RT::kWATER_2:
				return Lifetime::History;
			default:
				return Lifetime::Persistent;
			}
		}

		/** @brief See TwinOptions. */
		GraphResources::Lifetime DepthLifetime(std::uint32_t a_index)
		{
			using Depth = RE::RENDER_TARGETS_DEPTHSTENCIL;
			using GraphResources::Lifetime;
			return a_index == Depth::kPOST_ZPREPASS_COPY ? Lifetime::Transient :
			       a_index == Depth::kMAIN_COPY          ? Lifetime::History :
			                                               Lifetime::Persistent;
		}

		/**
		 * @brief What a colour target's memory waits for, or nothing for one that always has it. A menu redraws these whole in every frame it shows them,
		 * so nothing in them has to last. Their shape in EngineTargetShapes stays the full one.
		 */
		std::optional<Frame::MemoryDemand::Use> ColourDemand(std::uint32_t a_index)
		{
			using Use = Frame::MemoryDemand::Use;
			if (a_index >= RT::kBOOK_TEXT_0 && a_index <= RT::kBOOK_TEXT_3)
				return Use::Book;
			if (a_index == RT::kLOCAL_MAP_SWAP || a_index == RT::kLOCAL_MAP)
				return Use::LocalMap;
			return std::nullopt;
		}

		/** @brief The book's displays mask in kBOOK_TEXT. */
		std::optional<Frame::MemoryDemand::Use> DepthDemand(std::uint32_t a_index)
		{
			return a_index == static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kBOOK_TEXT) ? std::optional(Frame::MemoryDemand::Use::Book) : std::nullopt;
		}

		Frame::Existence ExistenceFor(const std::optional<Frame::MemoryDemand::Use>& a_demand)
		{
			return a_demand ? Frame::MemoryDemand::ExistsFor(*a_demand, {}) : Frame::Existence{};
		}

		template <class Twin>
		void Publish(const Frame::DeclaredTexture<Twin>& a_twin, const std::string& a_name)
		{
			if (!a_twin)
				RenderGraph::Fatal("engine targets", fmt::format("{} could not be declared", a_name));
			// Now, so no reader's first ask publishes it inside a frame.
			PublishedResources::Publish(a_name, *a_twin);
		}

		Frame::DeclaredTexture2D g_displayColour;
		Frame::DeclaredTexture2D g_displayDepth;

		Frame::DeclaredTexture2D g_localMapDepth;

		Shape AtDisplay(Shape a_shape, Frame::Vars::Extent2D a_display)
		{
			if (a_shape.width && a_display.width && a_display.height) {
				a_shape.width = a_display.width;
				a_shape.height = a_display.height;
			}
			return a_shape;
		}

		/**
		 * @brief The display pair: kMAIN's and main depth's formats at the display size. Everything after the upscale reads and draws the scene in them, so
		 * the world's targets can follow the render size alone. An SDK upscaler evaluates straight into DisplayColour, so it takes UAV.
		 *
		 * Both are Persistent, since the frame that opens or closes a menu can read them before it writes them. Placed, their memory holds other targets
		 * in between, and on D3D12 the first barrier that reads them after a menu opens or closes then never finishes.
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
			g_displayDepth = Frame::DeclareTexture2D(
				depthName, Frame::DependsOn(Vars::EngineTargetShapes(), Vars::DisplaySize()),
				[](const Frame::Inputs& a_in) { return Desc2D(AtDisplay(a_in.Get(Vars::EngineTargetShapes()).depths[kMainDepth], a_in.Get(Vars::DisplaySize()))); },
				TwinOptions(a_table.depths[kMainDepth].bindFlags, Lifetime::Persistent));
			Publish(g_displayDepth, depthName);
		}

		/** @brief Its pass clears it before its draws, so nothing in it has to last. */
		void DeclareLocalMapDepth(const ShapeTable& a_table)
		{
			namespace Vars = Frame::Vars;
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

		/** @brief A colour target's twin. a_join is the slot its versions join (kFRAMEBUFFER's: the swap chain's). */
		Frame::DeclaredTexture2D DeclareColour(std::uint32_t a_index, bool a_copy, DXGI_FORMAT a_copyFormat, std::uint32_t a_bindFlags,
			std::shared_ptr<org::VersionedTexture> a_join = nullptr)
		{
			using namespace Frame;
			auto name = ColourName(a_index) + (a_copy ? " Copy" : "");
			auto options = TwinOptions(a_bindFlags, a_join ? GraphResources::Lifetime::Persistent : ColourLifetime(a_index, a_copy));
			options.joinSlot = std::move(a_join);
			const auto demand = ColourDemand(a_index);
			// The map's displays can read the target some frames before its memory is there, and must show nothing then.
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
		 * @brief Records for the screen-sized chains' targets the first set did not make, which a larger screen adds: the luminance chain's later steps and
		 * kSAO_CAMERAZ's later mip views. A native resize then finds them declared, and sizes them. The luminance targets swap roles as the
		 * chain's length changes (the last step's 2x2 pair is made with UAV, the 1x1 pair without), so every one takes UAV when any made one has it.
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

		/** @brief Sets every colour target's mode. */
		void SortColours()
		{
			auto& state = Set();
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				if (!record.known)
					continue;
				if (i != kFramebuffer && record.props.allowMipGeneration && i != kSaoCameraZ)
					RenderGraph::Fatal("engine targets", fmt::format("{} generates mips, which the engine asks for only on {}; another plugin changed it", ColourName(i), ColourName(kSaoCameraZ)));
				if (i != kFramebuffer && record.props.mipLevel != -1)
					record.mode = Mode::MipView;  // checked below, once every source is sorted
				else if (const auto unbacked = std::ranges::find(kUnbackedColours, i, &UnbackedColour::target); unbacked != kUnbackedColours.end()) {
					record.mode = Mode::Unbacked;
					record.unbacked = &*unbacked;
				} else
					record.mode = Mode::Backed;
			}
			std::string mipViews;
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				if (record.mode != Mode::MipView)
					continue;
				const auto source = record.props.textureTarget;
				const auto sourceMode = source < kColourSlots ? state.colours[source].mode : Mode::Unknown;
				if (sourceMode != Mode::Backed && sourceMode != Mode::Unbacked)
					RenderGraph::Fatal("engine targets", fmt::format("{} views mip {} of {}, which is not declared", ColourName(i), record.props.mipLevel, ColourName(source)));
				if (record.props.mipLevel != 0 && source != kSaoCameraZ)
					RenderGraph::Fatal("engine targets", fmt::format("{} views mip {} of {}, which the set declares with one mip", ColourName(i), record.props.mipLevel, ColourName(source)));
				mipViews += fmt::format("{}{} (of {})", mipViews.empty() ? "" : ", ", ColourName(i), ColourName(source));
			}
			logger::info("[ORG] engine target set: mip views of declared targets: {}", mipViews.empty() ? "none" : mipViews);
		}
	}

	namespace detail
	{
		void CheckDepthSlices(std::uint32_t a_index, std::uint32_t a_slices)
		{
			if (a_slices == 0 || a_slices > kMaxDepthSlices)
				RenderGraph::Fatal("engine targets", fmt::format("{} has {} slices; the set takes 1 to {}", DepthName(a_index), a_slices, kMaxDepthSlices));
		}
	}

	void PlanTarget(std::uint32_t a_target, const Plan& a_plan)
	{
		if (a_target >= kColourSlots)
			return;
		if (g_declared.load(std::memory_order_acquire))
			RenderGraph::Fatal("engine targets", fmt::format("{} plans {} after the targets were declared", a_plan.owner, ColourName(a_target)));
		Set().plans[a_target] = a_plan;
	}

	void PlanStorage(std::span<const std::uint32_t> a_targets, StorageCheck a_check)
	{
		if (g_declared.load(std::memory_order_acquire))
			RenderGraph::Fatal("engine targets", "storage targets planned after the targets were declared");
		auto& state = Set();
		state.storageTargets.assign(a_targets.begin(), a_targets.end());
		state.storageCheck = a_check;
	}

	static void InstallHandles();

	void DeclareSet()
	{
		if (!RenderGraphRuntime::Get().IsActive())
			RenderGraph::Fatal("engine targets", "the render graph is not active");
		if (g_declared.load(std::memory_order_acquire))
			return;
		auto& state = Set();
		if (!state.colours[kMain].known)
			RenderGraph::Fatal("engine targets", "the engine's first set did not reach the create detours (kMAIN is unknown)");
		g_framebufferFormat.store(static_cast<std::uint32_t>(Native::Presentation::Get().Format()), std::memory_order_release);
		// The engine makes kFRAMEBUFFER from the swap chain's buffer, not through the create detour. ColourShape gives its shape.
		if (auto& framebuffer = state.colours[kFramebuffer]; !framebuffer.known) {
			framebuffer.props = {};
			framebuffer.props.mipLevel = -1;
			framebuffer.known = true;
		}
		// Deferred reuses slots the PC engine never makes (the indirect targets), with a plan that gives the whole shape.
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
		if (state.storageCheck) {
			std::vector<DXGI_FORMAT> formats;
			for (const auto target : state.storageTargets) {
				const auto& plan = state.plans[target];
				const auto& record = state.colours[target];
				formats.push_back(plan && plan->format != DXGI_FORMAT_UNKNOWN ? plan->format :
								  record.known                                ? static_cast<DXGI_FORMAT>(record.props.format.underlying()) :
																				DXGI_FORMAT_UNKNOWN);
			}
			if (state.storageCheck(formats))
				for (const auto target : state.storageTargets) {
					state.colours[target].props.supportUnorderedAccess = true;
					if (auto& plan = state.plans[target]; plan && plan->bindFlags)
						plan->bindFlags |= D3D11_BIND_UNORDERED_ACCESS;
				}
		}
		AddChainTargets();
		SortColours();
		// Resizes size the set with SizesFor.
		state.sizeSettings = ReadSizeSettings();
		CheckSizes(ScreenSize());

		// The variables first, since the declarations read the newest written values.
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
			if (record.mode == Mode::Backed || record.mode == Mode::Unbacked)
				record.copyFormat = static_cast<DXGI_FORMAT>(record.props.format.underlying());
			if (record.mode == Mode::Backed) {
				// Native made kFRAMEBUFFER's slot with the swap chain, and the present copies it.
				std::shared_ptr<org::VersionedTexture> join;
				if (i == kFramebuffer) {
					join = Native::Presentation::Get().BackBufferSlot();
					if (!join)
						RenderGraph::Fatal("engine targets", "the device made no kFRAMEBUFFER slot with its swap chain");
				}
				record.main = DeclareColour(i, false, DXGI_FORMAT_UNKNOWN, shape.bindFlags, std::move(join));
				if (shape.copy)
					record.copy = DeclareColour(i, true, record.copyFormat, D3D11_BIND_SHADER_RESOURCE);
				++declared;
				if (const auto& plan = state.plans[i]; plan && shape.format != record.copyFormat)
					logger::info("[ORG] {}: declared in format {}, as {} plans it (the engine asks for {})", ColourName(i), static_cast<int>(shape.format), plan->owner,
						static_cast<int>(record.copyFormat));
			} else if (record.mode == Mode::Unbacked) {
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
		DeclareDisplayPair(table);
		if (table.colours[RT::kLOCAL_MAP_SWAP].width && table.depths[kMainDepth].width)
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
			// The engine makes the 3D targets inside a frame, when volumetric lighting first renders. Nothing may be declared then.
			const auto name = VolumeName(kNoiseVolume);
			const auto desc = Desc3D(noise.shape);
			noise.main = Frame::DeclareTexture3D(
				name, Frame::Dependencies{}, [desc](const Frame::Inputs&) { return desc; },
				GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = GraphResources::Export::SRV | GraphResources::Export::UAV, .versioned = true });
			Publish(noise.main, name);
			TakeVolume(kNoiseVolume);
			++declared;
		} else {
			logger::warn("[ORG] engine target set: the noise volume's INI size (iVolumetricLightingNoiseTexture*:Display) is not readable; it is not declared");
		}

		PutObjects(table);
		state.adopted = table;
		state.wanted = ReadEngineSize();
		Frame::Revision::OnVersionsAdopted([] { OnVersionsAdopted(); });
		g_declared.store(true, std::memory_order_release);
		logger::info("[ORG] engine target set: {} targets declared, {} without memory, at {}x{}; kFRAMEBUFFER in format {}", declared, unbacked, display.width,
			display.height, g_framebufferFormat.load(std::memory_order_relaxed));
		for (const auto& entry : kUnbackedColours)
			if (state.colours[entry.target].mode == Mode::Unbacked)
				logger::info("[ORG] engine target set: {} has no memory (format {}): {}", ColourName(entry.target), static_cast<int>(table.colours[entry.target].format),
					entry.users);
		InstallHandles();
	}

	static void InstallHandles()
	{
		const auto& renderer = Renderer()->GetRuntimeData();
		if (!Tripwire::IsHandle(static_cast<const void*>(renderer.context)) || !Tripwire::IsHandle(static_cast<const void*>(renderer.forwarder)))
			RenderGraph::Fatal("engine targets", "the engine's device and context are not tripwire handles, so the target fields cannot hold handles");
		auto& state = Set();
		PutHandles();
		// GetBuffer answers the field from now on.
		const auto& framebuffer = state.colours[kFramebuffer];
		if (framebuffer.mode != Mode::Backed || !framebuffer.main)
			RenderGraph::Fatal("engine targets", "kFRAMEBUFFER is not declared, so native present has no back buffer slot");
		Native::Presentation::Get().AdoptBackBufferSlot(framebuffer.main->Versioned(), framebuffer.texture.handle);
		AliasWindowViews();
		g_handles.store(true, std::memory_order_release);
		logger::info("[ORG] engine target set: tripwire handles in the fields ({} handles known to Identify)", state.identify.size());
	}

	FrameAnchors::Texture DisplayColour() { return SetDeclared() ? SlotOf(g_displayColour) : FrameAnchors::Texture{}; }

	FrameAnchors::Texture DisplayDepth() { return SetDeclared() ? SlotOf(g_displayDepth) : FrameAnchors::Texture{}; }

	ID3D11Texture2D* DisplayColourTexture() { return g_displayColour ? g_displayColour->D3D11() : nullptr; }

	FrameAnchors::Texture DisplayTwinOf(TargetRef a_target)
	{
		if (a_target.mip != 0)
			return {};
		if (a_target.kind == Kind::Colour && a_target.index == kMain)
			return DisplayColour();
		if (a_target.kind == Kind::Depth && a_target.index == kMainDepth)
			return DisplayDepth();
		return {};
	}

	FrameAnchors::Texture LocalMapDepth() { return SlotOf(g_localMapDepth); }

	std::optional<DemandTarget> DemandTargetOf(const ID3D11Resource* a_texture)
	{
		const auto ref = Identify(a_texture);
		if (!ref || ref->view != View::Texture || (ref->kind != Kind::Colour && ref->kind != Kind::Depth))
			return std::nullopt;
		const bool colour = ref->kind == Kind::Colour;
		const auto use = colour ? ColourDemand(ref->index) : DepthDemand(ref->index);
		if (!use)
			return std::nullopt;
		// The adopted shapes are the render thread's. The newest written ones differ from them only during a resize.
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
			if (record.mode == Mode::Unknown)
				continue;
			const auto& data = ColourData(i);
			check(data.texture, record.texture.handle.get(), i, "texture");
			check(data.RTV, record.rtv.handle.get(), i, "RTV");
			check(data.SRV, record.srv.handle.get(), i, "SRV");
			check(data.UAV, record.uav.handle.get(), i, "UAV");
		}
	}
}
