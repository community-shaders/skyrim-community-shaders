// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "Features/Upscaling/LegacyRenderScale.h"
#include "RenderGraph/Frame/Variables.h"
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>

#include "FlickerScope/FlickerScope.h"

#if !defined(CS_RELEASE_PROFILE)


#	include "Globals.h"
#	include "RenderGraph/AnchorPasses.h"
#	include "RenderGraph/ComputeProgram.h"
#	include "EnginePorts/Targets/EngineTargetSet.h"
#	include "EnginePorts/UiTargets.h"
#	include "RenderGraph/Fatal.h"
#	include "RenderGraph/Frame/Declare.h"
#	include "RenderGraph/Frame/Observed.h"
#	include "RenderGraph/FrameAnchors.h"
#	include "RenderGraph/GraphResources.h"
#	include "RenderGraph/ProgramService.h"
#	include "RenderGraph/RenderGraphRuntime.h"
#	include "RenderGraph/RunGate.h"
#	include "RenderGraph/ShaderBindings.h"
#	include "Snapshot/EngineReads.h"
#	include "Snapshot/FrameCamera.h"
#	include "Snapshot/Publication.h"
#	include "State.h"
#	include "Testing/Testing.h"

#	include <ORGModuleServices/FlickerScope/Core.h>
#	include <ORGModuleServices/FlickerScope/Output.h>
#	include <OpenRenderGraph/Host/HostAccess.h>
#	include <Render/LatchBlock.h>
#	include <Render/RenderGraph/RenderGraph.h>
#	include <Render/RunReadback.h>

#	include <DirectXTex.h>
#	include <combaseapi.h>

#	include <array>
#	include <format>
#	include <map>
#	include <memory>
#	include <mutex>
#	include <optional>
#	include <random>
#	include <set>

namespace FlickerScope
{
	namespace Core = org::services::flicker_scope;
	using Core::Crop;
	using Core::Output;
	using Core::OutputStats;
}

namespace FlickerScope::Graph
{
	using RenderGraph::AnchorPasses::Bind;

	constexpr std::uint32_t kSlots = 4;        // the client ids the recipe names: cs.flickerscope.0 to .3
	constexpr std::uint32_t kCapacity = 2048;  // flagged cells a readback holds
	constexpr std::uint32_t kListWords = Core::kHeaderWords + kCapacity * Core::kItemWords;
	constexpr std::uint32_t kMaxRoles = Core::kMaxHold + 4;
	constexpr auto kAnchor = FrameAnchors::Anchor::FrameGeneration;

	// Crops (package/Shaders/FlickerScope/Common.hlsli): a ring of the newest frames as RGB, deep enough that a window a readback
	// flagged is still there when the commit reads it, and the tiles a crop request copies out of it.
	constexpr std::uint32_t kCropSlots = 16, kMaxRequests = 4, kCropRoles = 7, kTileW = 64, kTileH = 36, kCropHeader = 16;
	constexpr std::uint32_t kCropWords = kCropHeader + kMaxRequests * kCropRoles * kTileW * kTileH;

	// Gate entries.
	constexpr std::uint32_t kCopyEntry = 0, kResetEntry = 1, kIngestEntry = 2, kDetectEntry = 3, kClearEntry = 4, kCropEntry = 5, kEntries = 6;

	// The latch: FrameConstants, then CameraConstants (package/Shaders/FlickerScope/Common.hlsli).
	struct FrameConstants
	{
		std::uint32_t size[4];
		std::uint32_t ring[4];
		float scale[4];
		float gate[4];
		float ema[4];
		std::uint32_t run[4];
		float injectRect[4];
		float injectParam[4];
		std::uint32_t crop[4];  // the newest frame's crop ring slot, crop requests this run
	};
	struct CameraConstants
	{
		float rows[kMaxRoles * 8][4];
	};
	struct CropConstants
	{
		float rect[kMaxRequests][4];               // analysis UV: x0, y0, x1, y1
		std::uint32_t slots[kMaxRequests * 2][4];  // the roles' crop ring slots; the role count in slots[r * 2 + 1][3]
	};
	constexpr std::uint32_t kFrameOffset = 0;
	constexpr std::uint32_t kCameraOffset = sizeof(FrameConstants);
	constexpr std::uint32_t kCropOffset = kCameraOffset + sizeof(CameraConstants);
	// The readbacks' stamps, which their copies take with the data (RunReadback's part scheme).
	constexpr std::uint32_t kStampOffset = kCropOffset + sizeof(CropConstants);
	constexpr std::uint32_t kCropStampOffset = kStampOffset + sizeof(org::RunReadback::Stamp);
	constexpr std::uint32_t kLatchBytes = kCropStampOffset + sizeof(org::RunReadback::Stamp);
	static_assert(sizeof(FrameConstants) % 16 == 0);

	// The shaders' resource lists, in order.
	struct ResetBlock
	{
		ShaderBindings::Handle list;
		ShaderBindings::Latch frame;
	};
	struct IngestBlock
	{
		ShaderBindings::Handle source, depth, motion, colorRing, depthRing, motionRing, list, cropRing, linear;
		ShaderBindings::Latch frame;
	};
	struct CropBlock
	{
		ShaderBindings::Handle cropRing, crops, linear;
		ShaderBindings::Latch frame, requests;
	};
	struct DetectBlock
	{
		ShaderBindings::Handle colorRing, depthRing, motionRing, state, list, linear;
		ShaderBindings::Latch frame, cameras;
	};

	struct Programs
	{
		RenderGraph::Programs::Fixed<ComputeProgram> reset, ingest, detect, crop;
		bool queued = false;
	};

	Programs& QueuedPrograms()
	{
		static Programs programs;
		if (!programs.queued) {
			programs.reset = RenderGraph::Programs::Queue("FlickerScope", ComputeProgram::Desc{ .source = "FlickerScope/Reset.cs.hlsl", .constantWords = ShaderBindings::Words<ResetBlock>() });
			programs.ingest = RenderGraph::Programs::Queue("FlickerScope", ComputeProgram::Desc{ .source = "FlickerScope/Ingest.cs.hlsl", .constantWords = ShaderBindings::Words<IngestBlock>() });
			programs.detect = RenderGraph::Programs::Queue("FlickerScope", ComputeProgram::Desc{ .source = "FlickerScope/Detect.cs.hlsl", .constantWords = ShaderBindings::Words<DetectBlock>() });
			programs.crop = RenderGraph::Programs::Queue("FlickerScope", ComputeProgram::Desc{ .source = "FlickerScope/Crop.cs.hlsl", .constantWords = ShaderBindings::Words<CropBlock>() });
			programs.queued = true;
		}
		return programs;
	}

	/** @brief One registration's GPU side: made at a revision start for an instance's serial, kept until the frames move past it. */
	struct Gpu
	{
		std::uint64_t serial = 0;
		Core::Layout layout;
		std::uint32_t slots = 0;  // ring slices: maxHold + 4
		std::unique_ptr<GraphResources::Texture2D> current, colorRing, depthRing, motionRing, state;
		std::unique_ptr<GraphResources::StructuredBuffer> list;
		std::shared_ptr<org::RunReadback> readback;  // one part: the list whole, header and capacity
		std::unique_ptr<GraphResources::Texture2D> cropRing;
		std::unique_ptr<GraphResources::StructuredBuffer> crops;
		std::shared_ptr<org::RunReadback> cropReadback;  // one part: the crop buffer, stamped only on runs that crop
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		org::OwnedDescriptorBinding linear;
	};

	/** @brief A frame's camera, kept per ring slot. Row-major view-projection (unjittered, camera-relative) and the eye. */
	struct CameraSample
	{
		std::array<double, 16> viewProj{};
		std::array<double, 16> inverse{};
		std::array<double, 3> eye{};
		bool valid = false;
	};

	/** @brief One crop request: a window's roles in the crop ring, a rect of them, and what Output matches it to. */
	struct CropRequest
	{
		Crop meta;
		std::array<std::uint64_t, kCropRoles> serials{};
		std::array<float, 4> rect{};  // analysis UV
	};

	/** @brief The injector's current artifact. */
	struct Artifact
	{
		std::uint32_t kind = 0;  // FS_INJECT_*
		std::uint64_t start = 0;
		std::uint32_t hold = 0;
		std::array<float, 4> rect{};  // display UV: x0, y0, x1, y1
		float value = 0.0f;
	};

	/** @brief A running instance. Render thread, except its output. */
	struct Instance
	{
		Desc desc;
		Core::Layout layout;
		std::uint32_t slots = 0;
		std::uint64_t serial = 0;  // the registration it runs with
		std::shared_ptr<Output> output;
		FrameAnchors::Texture source, depth, motion;
		DXGI_FORMAT sourceFormat = DXGI_FORMAT_UNKNOWN;
		// Per frame.
		bool armed = false;
		bool cleared = false;
		std::uint64_t frames = 0;      // frames ingested: the next frame's serial
		std::uint64_t contiguous = 0;  // frames ingested on consecutive Presents
		std::uint64_t tested = 0;      // frames the detect pass ran for
		std::uint32_t lastPresent = 0;
		std::uint64_t startSnapshot = 0;
		std::uint64_t lagged = 0;  // taps the registration was not drawn for yet
		std::array<CameraSample, kMaxRoles> cameras{};
		std::map<std::uint32_t, Core::FrameIds> stamps;
		std::mt19937_64 rng;
		Artifact artifact;
		std::uint64_t nextArtifact = 0;
		std::uint64_t injected = 0;
		bool loggedSizes = false;
		// Readback outcomes: commits the readback gave no stamp, reads of a stamp no frame has.
		std::uint64_t unstamped = 0, unknownStamps = 0;
		// Crops: what the newest readback asks for, frame-level windows waiting for their after frames, and the requests each crop
		// stamp carries.
		std::vector<CropRequest> wanted;
		std::vector<std::uint64_t> thumbsDue;
		std::map<std::uint32_t, std::vector<CropRequest>> cropStamps;
		float lastMeanLuma = -1.0f;
		std::uint64_t cropRequests = 0;
		std::atomic<bool> finished = false;  // its files are finished: on Stop, or at exit from another thread
	};

	struct Slot
	{
		std::uint32_t index = 0;
		std::string clientId;
		std::unique_ptr<RenderGraph::Frame::Observed<std::uint64_t>> serialSeen;
		RenderGraph::Frame::DeclaredClientOf<const Gpu> client;
		std::shared_ptr<Instance> instance;
	};

	std::array<Slot, kSlots>& Slots()
	{
		static std::array<Slot, kSlots> slots;
		return slots;
	}

	std::uint64_t& NextSerial()
	{
		static std::uint64_t serial = 0;
		return serial;
	}

	/**
	* @brief Starts and stops asked for by steps, which run at Present on a thread that need not own rendering. The slots, their
	* declarations and their Observed serials are render-thread state, so OnSceneReady applies the requests there.
	*/
	struct Requests
	{
		struct Request
		{
			bool start = false;
			Desc desc;         // start
			std::string name;  // stop: empty stops all
		};
		std::mutex lock;
		std::vector<Request> queue;
		std::set<std::string> names;                  // queued or running, so a step sees a taken name at once
		std::vector<std::shared_ptr<Instance>> live;  // running, for the exit report on another thread
	};

	Requests& Pending()
	{
		static Requests requests;
		return requests;
	}

	D3D11_TEXTURE2D_DESC TextureDesc(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, std::uint32_t a_slices, UINT a_bind)
	{
		return D3D11_TEXTURE2D_DESC{ .Width = a_width,
			.Height = a_height,
			.MipLevels = 1,
			.ArraySize = a_slices,
			.Format = a_format,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = a_bind };
	}

	// Row-major 4x4 helpers in double.
	using M4 = std::array<double, 16>;

	M4 Mul(const M4& a_left, const M4& a_right)
	{
		M4 out{};
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				double sum = 0.0;
				for (int k = 0; k < 4; ++k)
					sum += a_left[r * 4 + k] * a_right[k * 4 + c];
				out[r * 4 + c] = sum;
			}
		return out;
	}

	M4 Translate(double a_x, double a_y, double a_z)
	{
		return M4{ 1, 0, 0, a_x, 0, 1, 0, a_y, 0, 0, 1, a_z, 0, 0, 0, 1 };
	}

	void Store(const M4& a_m, float (*a_rows)[4])
	{
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				a_rows[r][c] = static_cast<float>(a_m[r * 4 + c]);
	}

	CameraSample SampleCamera()
	{
		CameraSample sample;
		const auto& block = Snapshot::FrameCamera::Main();
		// The detect pass applies a matrix to a column vector (clip = M p, dot with each row), as the shaders' row_major
		// mul(M, p) does with the block's memory as stored. RowMajor gives the engine's row-vector form (clip = p M), its transpose.
		const auto engine = Snapshot::FrameCamera::RowMajor(&block.data.CameraViewProjUnjittered);
		std::array<float, 16> viewProj;
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				viewProj[r * 4 + c] = engine[c * 4 + r];
		const auto inverse = Snapshot::FrameCamera::Inverse(viewProj);
		for (int i = 0; i < 16; ++i) {
			sample.viewProj[i] = viewProj[i];
			sample.inverse[i] = inverse[i];
		}
		const auto& eye = block.data.CameraPosAdjust;
		sample.eye = { eye.x, eye.y, eye.z };
		sample.valid = std::ranges::any_of(inverse, [](float a_v) { return a_v != 0.0f; });
		return sample;
	}

	/** @brief The ring's cameras relative to role 1 (Detect.cs.hlsl: Forward and Back per role). */
	void WriteCameras(const Instance& a_instance, std::uint64_t a_newest, CameraConstants& a_out)
	{
		const std::uint32_t slots = a_instance.slots;
		const auto slotOf = [&](std::uint32_t a_role) { return static_cast<std::uint32_t>((a_newest + 1 + a_role) % slots); };
		const auto& base = a_instance.cameras[slotOf(1)];
		for (std::uint32_t role = 0; role < slots; ++role) {
			const auto& frame = a_instance.cameras[slotOf(role)];
			const M4 forward = Mul(Mul(frame.viewProj, Translate(base.eye[0] - frame.eye[0], base.eye[1] - frame.eye[1], base.eye[2] - frame.eye[2])), base.inverse);
			const M4 back = Mul(Translate(frame.eye[0] - base.eye[0], frame.eye[1] - base.eye[1], frame.eye[2] - base.eye[2]), frame.inverse);
			Store(forward, a_out.rows + role * 8);
			Store(back, a_out.rows + role * 8 + 4);
		}
	}

	/** @brief Picks the artifact frame a_serial carries, logging a new one. */
	const Artifact* Inject(Instance& a_instance, std::uint64_t a_serial)
	{
		auto& inj = a_instance.desc.injector;
		if (!inj.enabled || !inj.kinds || a_instance.tested < a_instance.desc.warmFrames)
			return nullptr;
		if (a_instance.artifact.kind && a_serial < a_instance.artifact.start + a_instance.artifact.hold)
			return &a_instance.artifact;
		if (a_instance.nextArtifact == 0)
			a_instance.nextArtifact = a_serial + 30;
		if (a_serial < a_instance.nextArtifact)
			return nullptr;
		auto& rng = a_instance.rng;
		std::uint32_t kinds[5];
		std::uint32_t count = 0;
		for (std::uint32_t bit = 0; bit < 5; ++bit)
			if (inj.kinds & (1u << bit))
				kinds[count++] = bit + 1;
		Artifact artifact;
		artifact.kind = kinds[rng() % count];
		artifact.start = a_serial;
		artifact.hold = 1 + static_cast<std::uint32_t>(rng() % a_instance.layout.maxHold);
		const float w = static_cast<float>(a_instance.layout.displayWidth), h = static_cast<float>(a_instance.layout.displayHeight);
		std::uniform_real_distribution<float> unit(0.0f, 1.0f);
		float pw = 0, ph = 0;
		switch (artifact.kind) {
		case 3:  // vanish: a rect turns flat, dark or bright
			pw = 48.0f + unit(rng) * 112.0f;
			ph = 48.0f + unit(rng) * 112.0f;
			artifact.value = unit(rng) < 0.5f ? 0.08f : 0.92f;
			break;
		case 4:  // blip: an 8x8 white square
			pw = ph = 8.0f;
			artifact.value = 1.0f;
			break;
		case 5:  // shadow drop: the rect at half its luma
			pw = 96.0f + unit(rng) * 160.0f;
			ph = 96.0f + unit(rng) * 160.0f;
			artifact.value = 0.5f;
			break;
		case 2:  // flash
			artifact.value = 0.35f;
			break;
		default:
			break;
		}
		if (pw > 0) {
			const float x = 0.05f + unit(rng) * (0.9f - pw / w), y = 0.05f + unit(rng) * (0.9f - ph / h);
			artifact.rect = { x, y, x + pw / w, y + ph / h };
		} else
			artifact.rect = { 0.0f, 0.0f, 1.0f, 1.0f };
		a_instance.artifact = artifact;
		a_instance.nextArtifact = a_serial + inj.period + static_cast<std::uint32_t>(rng() % 31);
		++a_instance.injected;
		static constexpr const char* kNames[] = { "none", "blank", "flash", "vanish", "blip", "shadow" };
		const auto& r = artifact.rect;
		a_instance.output->PushInjected(std::format("{{\"kind\":\"{}\",\"start\":{},\"hold\":{},\"rect_norm\":[{:.4f},{:.4f},{:.4f},{:.4f}],\"value\":{:.2f},\"present\":{}}}",
			kNames[artifact.kind], artifact.start, artifact.hold, r[0], r[1], r[2] - r[0], r[3] - r[1], artifact.value, globals::state->frameCount));
		return &a_instance.artifact;
	}

	/** @brief A window's roles: before2 and before, up to three held frames, after and after2. */
	CropRequest WindowRequest(std::uint64_t a_start, std::uint32_t a_hold)
	{
		CropRequest request;
		request.meta.start = a_start;
		request.meta.hold = a_hold;
		std::uint32_t n = 0;
		const auto add = [&](std::string a_role, std::uint64_t a_serial) {
			request.meta.roles.push_back(std::move(a_role));
			request.serials[n++] = a_serial;
		};
		add("before2", a_start - 2);
		add("before", a_start - 1);
		for (std::uint32_t i = 0; i < (std::min)(a_hold, kCropRoles - 4); ++i)
			add(std::format("hold{}", i + 1), a_start + i);
		add("after", a_start + a_hold);
		add("after2", a_start + a_hold + 1);
		return request;
	}

	/**
	* @brief What the readback of frame a_newest asks to see: its strongest flagged cells (local crops, spread out) and, for a
	* widespread window or a frame that looks blank or jumps in mean luma, the whole frame. A frame-level outlier is tested as the
	* first held frame maxHold + 1 frames later, so its thumbnail waits until its after frames are in the ring.
	*/
	void PlanCrops(Instance& a_instance, std::uint64_t a_newest, std::span<const std::uint32_t> a_words)
	{
		const auto& l = a_instance.layout;
		Core::FrameStats stats;
		std::vector<Core::Cell> cells;
		a_instance.wanted.clear();
		if (!Core::Decode(a_words, kCapacity, l, stats, cells))
			return;
		const Core::Tuning tuning;
		const float last = std::exchange(a_instance.lastMeanLuma, stats.meanLuma);
		if (Core::Blank(stats, tuning) || (last >= 0.0f && std::abs(stats.meanLuma - last) > tuning.flashSpike)) {
			if (a_instance.thumbsDue.empty() || a_instance.thumbsDue.back() + 2 < a_newest)
				a_instance.thumbsDue.push_back(a_newest);
		}
		if (!stats.tested || a_newest < l.maxHold + 3)
			return;
		const std::uint64_t start = a_newest - (l.maxHold + 1);
		if (stats.overflow || (stats.validCells && static_cast<float>(stats.rawFlagged) > tuning.widespreadFraction * static_cast<float>(stats.validCells))) {
			auto request = WindowRequest(start, l.maxHold);
			request.meta.thumb = true;
			request.rect = { 0.0f, 0.0f, 1.0f, 1.0f };
			a_instance.wanted.push_back(std::move(request));
			return;
		}
		std::ranges::sort(cells, [](const Core::Cell& a, const Core::Cell& b) { return a.score * b.threshold > b.score * a.threshold; });
		const float w = static_cast<float>(l.analysisWidth), h = static_cast<float>(l.analysisHeight);
		for (const auto& cell : cells) {
			if (a_instance.wanted.size() >= kMaxRequests)
				break;
			const bool crowded = std::ranges::any_of(a_instance.wanted, [&](const CropRequest& a_r) {
				return std::max(std::abs(int(a_r.meta.cellX) - int(cell.x)), std::abs(int(a_r.meta.cellY) - int(cell.y))) <= 4;
			});
			if (crowded)
				continue;
			auto request = WindowRequest(start, cell.hold);
			request.meta.cellX = cell.x;
			request.meta.cellY = cell.y;
			const float cx = (static_cast<float>(cell.x) + 0.5f) * l.cellPx, cy = (static_cast<float>(cell.y) + 0.5f) * l.cellPx;
			const float x0 = (std::clamp)(cx - kTileW * 0.5f, 0.0f, (std::max)(w - kTileW, 0.0f));
			const float y0 = (std::clamp)(cy - kTileH * 0.5f, 0.0f, (std::max)(h - kTileH, 0.0f));
			request.rect = { x0 / w, y0 / h, (std::min)(x0 + kTileW, w) / w, (std::min)(y0 + kTileH, h) / h };
			a_instance.wanted.push_back(std::move(request));
		}
	}

	/** @brief This run's crop requests (thumbnails first), written into the latch. Those whose frames left the ring are dropped. */
	std::vector<CropRequest> TakeRequests(Instance& a_instance, std::uint64_t a_serial, CropConstants& a_out)
	{
		std::vector<CropRequest> requests;
		const auto inRing = [&](const CropRequest& a_r) {
			for (std::size_t i = 0; i < a_r.meta.roles.size(); ++i)
				if (a_r.serials[i] > a_serial || a_serial - a_r.serials[i] >= kCropSlots)
					return false;
			return true;
		};
		const auto& l = a_instance.layout;
		std::erase_if(a_instance.thumbsDue, [&](std::uint64_t a_start) {
			if (a_start + l.maxHold + 1 > a_serial)
				return false;
			auto request = WindowRequest(a_start, l.maxHold);
			request.meta.thumb = true;
			request.rect = { 0.0f, 0.0f, 1.0f, 1.0f };
			if (requests.size() < kMaxRequests && inRing(request))
				requests.push_back(std::move(request));
			return true;
		});
		for (auto& request : a_instance.wanted)
			if (requests.size() < kMaxRequests && inRing(request))
				requests.push_back(std::move(request));
		a_instance.wanted.clear();
		for (std::size_t r = 0; r < requests.size(); ++r) {
			const auto& request = requests[r];
			for (int i = 0; i < 4; ++i)
				a_out.rect[r][i] = request.rect[i];
			for (std::size_t i = 0; i < request.meta.roles.size(); ++i)
				a_out.slots[r * 2 + i / 4][i % 4] = static_cast<std::uint32_t>(request.serials[i] % kCropSlots);
			a_out.slots[r * 2 + 1][3] = static_cast<std::uint32_t>(request.meta.roles.size());
		}
		return requests;
	}

	/** @brief One readback: the list a run copied, read when that run's copy was taken again. */
	void OnRead(Instance& a_instance, std::uint32_t a_stamp, const std::vector<std::byte>& a_bytes)
	{
		if (a_bytes.size() < Core::kHeaderWords * 4)
			return;
		const auto found = a_instance.stamps.find(a_stamp);
		if (found == a_instance.stamps.end()) {
			++a_instance.unknownStamps;
			return;
		}
		const auto ids = found->second;
		a_instance.stamps.erase(a_instance.stamps.begin(), std::next(found));
		const auto* words = reinterpret_cast<const std::uint32_t*>(a_bytes.data());
		const std::uint32_t items = (std::min)(words[Core::kCount], kCapacity);
		std::vector<std::uint32_t> list(words, words + Core::kHeaderWords + std::size_t(items) * Core::kItemWords);
		PlanCrops(a_instance, ids.serial, list);
		a_instance.output->Push(ids, std::move(list));
	}

	/** @brief The registration's commit, at the tap OnSceneReady armed. */
	void Commit(Slot& a_slot)
	{
		const auto held = a_slot.client.Held(kAnchor);
		auto instance = a_slot.instance;
		if (!held || !instance || !instance->armed || held->serial != instance->serial || instance->finished)
			return;
		const Gpu& gpu = *held;
		auto& inst = *instance;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		// The newest list read since the last commit: the stage harvests a copy's last run when it takes the copy again.
		{
			std::uint32_t readStamp = 0;
			const auto bytes = gpu.readback->Take(0, &readStamp);
			if (!bytes.empty())
				OnRead(inst, readStamp, bytes);
		}
		const std::uint32_t stamp = gpu.readback->Commit(org::host::CurrentRun(*host));
		if (stamp == 0)
			++inst.unstamped;
		// Crops that came back, then this run's stamp: every run commits, and only a run that crops writes the stamp, so the harvest
		// of a run without crops finds no match and copies nothing.
		{
			std::uint32_t cropStamp = 0;
			const auto bytes = gpu.cropReadback->Take(0, &cropStamp);
			const auto found = inst.cropStamps.find(cropStamp);
			if (!bytes.empty() && found != inst.cropStamps.end() && bytes.size() >= std::size_t(kCropWords) * 4) {
				const auto* words = reinterpret_cast<const std::uint32_t*>(bytes.data());
				std::vector<Crop> crops;
				for (std::size_t r = 0; r < found->second.size(); ++r) {
					auto crop = std::move(found->second[r].meta);
					crop.tileWidth = kTileW;
					crop.tileHeight = kTileH;
					const auto* first = words + kCropHeader + r * kCropRoles * kTileW * kTileH;
					crop.pixels.assign(first, first + crop.roles.size() * kTileW * kTileH);
					crops.push_back(std::move(crop));
				}
				inst.output->PushCrops(std::move(crops));
			}
			if (found != inst.cropStamps.end())
				inst.cropStamps.erase(inst.cropStamps.begin(), std::next(found));
			while (inst.cropStamps.size() > 16)
				inst.cropStamps.erase(inst.cropStamps.begin());
		}
		const std::uint32_t cropStamp = gpu.cropReadback->Commit(org::host::CurrentRun(*host));

		const std::uint64_t serial = inst.frames++;
		const std::uint32_t present = globals::state->frameCount;
		inst.contiguous = (serial == 0 || present == inst.lastPresent + 1) ? inst.contiguous + 1 : 1;
		inst.lastPresent = present;
		const std::uint32_t newest = static_cast<std::uint32_t>(serial % gpu.slots);
		inst.cameras[newest] = SampleCamera();

		Core::FrameIds ids;
		ids.serial = serial;
		ids.present = present;
		const auto& render = Snapshot::Render();
		ids.renderFrame = render.frame;
		ids.snapshot = Snapshot::CurrentId();
		if (serial == 0)
			inst.startSnapshot = ids.snapshot;
		ids.pathKey = static_cast<std::int64_t>(ids.snapshot) - static_cast<std::int64_t>(inst.startSnapshot);
		ids.eye = { static_cast<float>(inst.cameras[newest].eye[0]), static_cast<float>(inst.cameras[newest].eye[1]), static_cast<float>(inst.cameras[newest].eye[2]) };
		ids.valid = true;
		if (stamp != 0)
			inst.stamps[stamp] = ids;
		while (inst.stamps.size() > 64)
			inst.stamps.erase(inst.stamps.begin());

		// Guest and D3D11 draw the world into the top-left part of display-sized targets.
		const auto resolution = LegacyRenderScale::Current();
		if (!std::exchange(inst.loggedSizes, true)) {
			namespace Vars = RenderGraph::Frame::Vars;
			const auto render = Vars::Adopted(Vars::RenderSize());
			const auto display = Vars::Adopted(Vars::DisplaySize());
			logger::info("[FlickerScope] {}: render {}x{}, display {}x{}, the first frame's eye {:.0f},{:.0f},{:.0f}", inst.desc.name, render.width,
				render.height, display.width, display.height, ids.eye[0], ids.eye[1], ids.eye[2]);
		}

		const bool test = inst.contiguous >= gpu.slots && std::ranges::all_of(inst.cameras.begin(), inst.cameras.begin() + gpu.slots, [](const CameraSample& a_c) { return a_c.valid; });
		const bool flag = test && inst.tested >= inst.desc.warmFrames;
		const Artifact* artifact = Inject(inst, serial);

		FrameConstants frame{};
		const auto& l = gpu.layout;
		frame.size[0] = l.analysisWidth;
		frame.size[1] = l.analysisHeight;
		frame.size[2] = l.cellsX;
		frame.size[3] = l.cellsY;
		frame.ring[0] = newest;
		frame.ring[1] = gpu.slots;
		frame.ring[2] = l.maxHold;
		frame.ring[3] = static_cast<std::uint32_t>(inst.desc.motion);
		frame.scale[0] = 1.0f / static_cast<float>(l.analysisWidth);
		frame.scale[1] = 1.0f / static_cast<float>(l.analysisHeight);
		frame.scale[2] = resolution.ratios.width;
		frame.scale[3] = resolution.ratios.height;
		frame.gate[0] = inst.desc.absFloor;
		frame.gate[1] = inst.desc.ratio;
		frame.gate[2] = inst.desc.blinkCap;
		frame.gate[3] = inst.desc.minValid;
		frame.ema[0] = 1.0f / 16.0f;
		frame.ema[1] = 1.0f / 32.0f;
		frame.ema[2] = inst.desc.depthTolerance;
		frame.ema[3] = 0.02f;
		frame.run[0] = stamp;
		frame.run[1] = (test ? 1u : 0u) | (flag ? 2u : 0u);
		frame.run[2] = artifact ? artifact->kind : 0u;
		frame.run[3] = kCapacity;
		if (artifact) {
			for (int i = 0; i < 4; ++i)
				frame.injectRect[i] = artifact->rect[i];
			frame.injectParam[0] = artifact->value;
		}
		CropConstants cropConstants{};
		auto requests = TakeRequests(inst, serial, cropConstants);
		frame.crop[0] = static_cast<std::uint32_t>(serial % kCropSlots);
		frame.crop[1] = static_cast<std::uint32_t>(requests.size());
		const auto run = RenderGraph::RunGate::Current();
		gpu.latch->WriteValue(run, kFrameOffset, frame);
		gpu.latch->WriteValue(run, kStampOffset, org::RunReadback::Stamp{ .value = stamp });
		const bool crops = !requests.empty() && cropStamp != 0;
		gpu.latch->WriteValue(run, kCropStampOffset, org::RunReadback::Stamp{ .value = crops ? cropStamp : 0u });
		if (crops) {
			gpu.latch->WriteValue(run, kCropOffset, cropConstants);
			gpu.gate->OpenDispatch(kCropEntry, kTileW / 8, (kTileH + 7) / 8, static_cast<std::uint32_t>(requests.size()) * kCropRoles);
			inst.cropRequests += requests.size();
			inst.cropStamps[cropStamp] = std::move(requests);
		}
		if (test) {
			CameraConstants cameras{};
			WriteCameras(inst, serial, cameras);
			gpu.latch->WriteValue(run, kCameraOffset, cameras);
		}
		gpu.gate->OpenDispatch(kCopyEntry, 1);
		gpu.gate->OpenDispatch(kResetEntry, 1);
		gpu.gate->OpenDispatch(kIngestEntry, (l.analysisWidth + 7) / 8, (l.analysisHeight + 7) / 8);
		if (!inst.cleared) {
			gpu.gate->OpenDispatch(kClearEntry, 1);
			inst.cleared = true;
		}
		if (test) {
			gpu.gate->OpenDispatch(kDetectEntry, l.cellsX, l.cellsY);
			++inst.tested;
		}
	}

	/** @brief The registration for an instance's serial, made at a revision start. */
	std::shared_ptr<const Gpu> MakeGpu(Slot& a_slot, std::uint64_t a_serial, FrameAnchors::ClientDesc& a_client)
	{
		auto instance = a_slot.instance;
		if (!instance || instance->serial != a_serial)
			RenderGraph::Fatal("FlickerScope", std::format("slot {} has no instance for registration {}", a_slot.index, a_serial));
		const auto& inst = *instance;
		auto gpu = std::make_shared<Gpu>();
		gpu->serial = a_serial;
		gpu->layout = inst.layout;
		gpu->slots = inst.slots;
		const auto& l = inst.layout;
		const auto name = [&](std::string_view a_what) { return std::format("FlickerScope::{}::{}", inst.desc.name, a_what); };
		const GraphResources::Options history{ .lifetime = GraphResources::Lifetime::History, .remadeOnResize = true };
		const GraphResources::Options ring{ .lifetime = GraphResources::Lifetime::History, .array = true, .remadeOnResize = true };
		constexpr UINT kReadWrite = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		gpu->current = std::make_unique<GraphResources::Texture2D>(TextureDesc(l.displayWidth, l.displayHeight, inst.sourceFormat, 1, D3D11_BIND_SHADER_RESOURCE),
			name("Current"), history);
		gpu->colorRing = std::make_unique<GraphResources::Texture2D>(TextureDesc(l.analysisWidth, l.analysisHeight, DXGI_FORMAT_R8G8B8A8_UNORM, gpu->slots, kReadWrite),
			name("ColorRing"), ring);
		gpu->depthRing = std::make_unique<GraphResources::Texture2D>(TextureDesc(l.analysisWidth, l.analysisHeight, DXGI_FORMAT_R32_FLOAT, gpu->slots, kReadWrite),
			name("DepthRing"), ring);
		gpu->motionRing = std::make_unique<GraphResources::Texture2D>(TextureDesc(l.analysisWidth, l.analysisHeight, DXGI_FORMAT_R16G16_FLOAT, gpu->slots, kReadWrite),
			name("MotionRing"), ring);
		gpu->state = std::make_unique<GraphResources::Texture2D>(TextureDesc(l.cellsX, l.cellsY, DXGI_FORMAT_R16G16_FLOAT, 1, kReadWrite), name("CellState"), history);
		D3D11_BUFFER_DESC listDesc{ .ByteWidth = kListWords * 4,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = kReadWrite,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = 4 };
		gpu->list = std::make_unique<GraphResources::StructuredBuffer>(listDesc, kListWords, name("List"), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
		gpu->cropRing = std::make_unique<GraphResources::Texture2D>(TextureDesc(l.analysisWidth, l.analysisHeight, DXGI_FORMAT_R8G8B8A8_UNORM, kCropSlots, kReadWrite),
			name("CropRing"), ring);
		D3D11_BUFFER_DESC cropDesc{ .ByteWidth = kCropWords * 4,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = kReadWrite,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = 4 };
		gpu->crops = std::make_unique<GraphResources::StructuredBuffer>(cropDesc, kCropWords, name("Crops"), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
		if (!*gpu->current || !*gpu->colorRing || !*gpu->depthRing || !*gpu->motionRing || !*gpu->state || !*gpu->list || !*gpu->cropRing || !*gpu->crops)
			RenderGraph::Fatal("FlickerScope", std::format("{}: its textures could not be made ({}x{} analysis, {} slots)", inst.desc.name, l.analysisWidth, l.analysisHeight, gpu->slots));
		gpu->readback = org::RunReadback::Create(name("Readback"), { kListWords * 4 }, RenderGraph::FatalHandler("FlickerScope"));
		if (!gpu->readback)
			RenderGraph::Fatal("FlickerScope", std::format("{}: its readback could not be made", inst.desc.name));
		gpu->latch = RenderGraph::MakeLatch(name("Latch"), kLatchBytes);
		gpu->readback->Bind(gpu->latch, kStampOffset);
		gpu->cropReadback = org::RunReadback::Create(name("CropReadback"), { kCropWords * 4 }, RenderGraph::FatalHandler("FlickerScope"));
		if (!gpu->cropReadback)
			RenderGraph::Fatal("FlickerScope", std::format("{}: its crop readback could not be made", inst.desc.name));
		gpu->cropReadback->Bind(gpu->latch, kCropStampOffset);
		gpu->gate = RenderGraph::RunGate::Create(name("Gate"), kEntries);
		gpu->linear = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);

		const auto& programs = QueuedPrograms();
		RenderGraph::AnchorPasses::Builder builder(kAnchor, a_slot.clientId, 200, gpu->latch, gpu->gate);
		const auto colorRing = RenderGraph::AnchorPasses::TextureOf(*gpu->colorRing);
		const auto depthRing = RenderGraph::AnchorPasses::TextureOf(*gpu->depthRing);
		const auto motionRing = RenderGraph::AnchorPasses::TextureOf(*gpu->motionRing);
		const auto cropRing = RenderGraph::AnchorPasses::TextureOf(*gpu->cropRing);
		builder.Add(RenderGraph::AnchorPasses::Clear{ .name = "clear-state", .target = RenderGraph::AnchorPasses::TextureOf(*gpu->state), .gate = kClearEntry });
		builder.Add(RenderGraph::AnchorPasses::Copy{ .name = "copy", .source = inst.source, .target = RenderGraph::AnchorPasses::TextureOf(*gpu->current), .gate = kCopyEntry });
		builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "reset", .program = programs.reset.Get(), .bindings = { Bind::Uav(*gpu->list), Bind::Latch(kFrameOffset) }, .gate = kResetEntry });
		builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "ingest",
			.program = programs.ingest.Get(),
			.bindings = { Bind::Srv(*gpu->current), Bind::Srv(inst.depth), Bind::Srv(inst.motion), Bind::UavArray(colorRing), Bind::UavArray(depthRing), Bind::UavArray(motionRing),
				Bind::Uav(*gpu->list), Bind::UavArray(cropRing), Bind::Handle(gpu->linear.Index()), Bind::Latch(kFrameOffset) },
			.gate = kIngestEntry });
		builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "detect",
			.program = programs.detect.Get(),
			.bindings = { Bind::SrvArray(colorRing), Bind::SrvArray(depthRing), Bind::SrvArray(motionRing), Bind::Uav(*gpu->state), Bind::Uav(*gpu->list),
				Bind::Handle(gpu->linear.Index()), Bind::Latch(kFrameOffset), Bind::Latch(kCameraOffset) },
			.gate = kDetectEntry });
		{
			std::string why;
			auto readback = gpu->readback->BufferPass(0, gpu->list->Graph(), why);
			if (!readback)
				RenderGraph::Fatal("FlickerScope", std::format("{}: its readback pass could not be made: {}", inst.desc.name, why));
			builder.Add("readback", FrameAnchors::PassKind::Copy, std::move(readback));
		}
		builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "crop",
			.program = programs.crop.Get(),
			.bindings = { Bind::SrvArray(cropRing), Bind::Uav(*gpu->crops), Bind::Handle(gpu->linear.Index()), Bind::Latch(kFrameOffset), Bind::Latch(kCropOffset) },
			.gate = kCropEntry });
		{
			std::string why;
			auto readback = gpu->cropReadback->BufferPass(0, gpu->crops->Graph(), why);
			if (!readback)
				RenderGraph::Fatal("FlickerScope", std::format("{}: its crop readback pass could not be made: {}", inst.desc.name, why));
			builder.Add("crop-readback", FrameAnchors::PassKind::Copy, std::move(readback));
		}
		a_client.id = a_slot.clientId;
		a_client.passes = builder.TakeOrFatal("FlickerScope");
		a_client.gates = { gpu->gate };
		a_client.repeats = true;
		a_client.registerResources = [weak = std::weak_ptr<const Gpu>(gpu)](org::RenderGraph& a_graph) {
			if (const auto g = weak.lock()) {
				g->current->Register(a_graph);
				g->colorRing->Register(a_graph);
				g->depthRing->Register(a_graph);
				g->motionRing->Register(a_graph);
				g->state->Register(a_graph);
				g->list->Register(a_graph);
				g->cropRing->Register(a_graph);
				g->crops->Register(a_graph);
			}
		};
		Slot* slot = &a_slot;
		a_client.active = [slot] { return slot->instance && slot->instance->armed; };
		a_client.commit = [slot](const FrameAnchors::Point&) { Commit(*slot); };
		// The readback harvests only runs that were submitted.
		a_client.executed = [weak = std::weak_ptr<const Gpu>(gpu)](const FrameAnchors::Point&) {
			if (const auto g = weak.lock()) {
				g->readback->Executed();
				g->cropReadback->Executed();
			}
		};
		logger::info("[FlickerScope] {}: client {} made for the next revision ({}x{} analysis of {}x{}, {} cells, {} ring slots)", inst.desc.name, a_slot.clientId, l.analysisWidth,
			l.analysisHeight, l.displayWidth, l.displayHeight, l.cellsX * l.cellsY, gpu->slots);
		return gpu;
	}

	/** @brief Declares the slots' clients, once, on the render owner. */
	bool DeclareSlots(std::string& a_error)
	{
		static bool declared = false;
		if (declared)
			return true;
		if (!FrameAnchors::IsRenderOwner()) {
			a_error = "not on the thread that owns rendering";
			return false;
		}
		for (std::uint32_t i = 0; i < kSlots; ++i) {
			auto& slot = Slots()[i];
			slot.index = i;
			slot.clientId = std::format("cs.flickerscope.{}", i);
			slot.serialSeen = std::make_unique<RenderGraph::Frame::Observed<std::uint64_t>>(std::format("FlickerScope.{}", i));
			slot.serialSeen->Observe(0);
			Slot* self = &slot;
			slot.client = RenderGraph::Frame::DeclareClient<std::uint64_t, const Gpu>(
				slot.clientId, RenderGraph::Frame::DependsOn(slot.serialSeen->Var()),
				[self](const RenderGraph::Frame::Inputs& a_in) -> std::optional<std::uint64_t> {
					const auto* serial = self->serialSeen->Get(a_in);
					if (!serial || *serial == 0)
						return std::nullopt;
					return *serial;
				},
				[self](const std::uint64_t& a_serial, FrameAnchors::ClientDesc& a_client) { return MakeGpu(*self, a_serial, a_client); });
		}
		declared = true;
		return true;
	}

	/** @brief The engine target's D3D11 description, or the back buffer's for the clean scene. */
	bool SourceDesc(std::int32_t a_target, D3D11_TEXTURE2D_DESC& a_desc)
	{
		auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		if (!renderer)
			return false;
		const auto index = a_target < 0 ? static_cast<std::size_t>(RE::RENDER_TARGETS::kFRAMEBUFFER) : static_cast<std::size_t>(a_target);
		const auto& target = renderer->GetRuntimeData().renderTargets[index];
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (target.texture)
			texture.copy_from(REX::W32::AsReal(target.texture));
		else if (ID3D11View* view = target.SRV ? static_cast<ID3D11View*>(REX::W32::AsReal(target.SRV)) : static_cast<ID3D11View*>(REX::W32::AsReal(target.RTV))) {
			winrt::com_ptr<ID3D11Resource> resource;
			view->GetResource(resource.put());
			if (resource)
				texture = resource.try_as<ID3D11Texture2D>();
		}
		if (!texture)
			return false;
		texture->GetDesc(&a_desc);
		return true;
	}

	std::string DescJson(const Desc& a_desc)
	{
		static constexpr const char* kMotion[] = { "mv", "camera", "none" };
		return std::format(
			"{{\"source\":{},\"motion\":\"{}\",\"max_hold\":{},\"analysis_scale\":{:.3f},\"abs_floor\":{:.4f},\"ratio\":{:.2f},\"blink_cap\":{:.3f},\"min_valid\":{:.2f},"
			"\"depth_tolerance\":{:.3f},\"min_area\":{},\"strong_ratio\":{:.2f},\"min_ratio\":{:.2f},\"isolation_frames\":{},\"warm_frames\":{},\"injector\":{{\"enabled\":{},\"seed\":{},\"period\":{},"
			"\"kinds\":{}}}}}",
			a_desc.sourceTarget, kMotion[static_cast<int>(a_desc.motion)], a_desc.maxHold, a_desc.analysisScale, a_desc.absFloor, a_desc.ratio, a_desc.blinkCap, a_desc.minValid,
			a_desc.depthTolerance, a_desc.minArea, a_desc.strongRatio, a_desc.minRatio, a_desc.isolationFrames, a_desc.warmFrames, a_desc.injector.enabled, a_desc.injector.seed, a_desc.injector.period,
			a_desc.injector.kinds);
	}

	/** @brief The instance's numbers in the status file's report, under flicker_scope.<name>. */
	void Report(const Instance& a_instance, const OutputStats& a_stats)
	{
		static nlohmann::json all = nlohmann::json::object();
		nlohmann::json kinds = nlohmann::json::object();
		for (const auto& [kind, count] : a_stats.events)
			kinds[kind] = count;
		const auto& g = a_stats.gates;
		all[a_instance.desc.name] = { { "frames", a_instance.frames }, { "tested", a_instance.tested }, { "lagged", a_instance.lagged },
			{ "injected", a_instance.injected }, { "readbacks", a_stats.readbacks },
			{ "bytes_avg", a_stats.readbacks ? a_stats.bytes / a_stats.readbacks : 0 }, { "bytes_max", a_stats.maxBytes }, { "events", kinds },
			{ "dropped_area", g.droppedArea }, { "dropped_periodic", g.droppedPeriodic }, { "dropped_baseline", g.droppedBaseline }, { "crop_requests", a_instance.cropRequests }, { "crops", a_stats.crops }, { "cropped", a_stats.cropped }, { "gaps", g.gaps },
			{ "directory", a_instance.output->Directory().string() } };
		Testing::SetReport("flicker_scope", all);
	}

	void Finish(Slot& a_slot)
	{
		auto instance = std::exchange(a_slot.instance, nullptr);
		a_slot.serialSeen->Observe(0);
		if (!instance)
			return;
		{
			auto& pending = Pending();
			std::scoped_lock guard(pending.lock);
			pending.names.erase(instance->desc.name);
			std::erase(pending.live, instance);
		}
		if (instance->finished.exchange(true))
			return;
		instance->output->Finish(DescJson(instance->desc));
		const auto stats = instance->output->Stats();
		logger::info(
			"[FlickerScope] {}: stopped after {} frames ({} tested, {} lagged taps), {} readbacks of {:.0f} bytes on average, {} events, {} injected; "
			"{} commits had no readback stamp, {} reads had an unknown stamp",
			instance->desc.name, instance->frames, instance->tested, instance->lagged, stats.readbacks,
			stats.readbacks ? static_cast<double>(stats.bytes) / static_cast<double>(stats.readbacks) : 0.0, stats.gates.events, instance->injected, instance->unstamped,
			instance->unknownStamps);
		Report(*instance, stats);
	}
}

namespace FlickerScope::Graph
{
	/** @brief Render thread. Starts an instance in a free slot. */
	bool StartOnRender(const Desc& a_desc, std::string& a_error)
	{
		if (!DeclareSlots(a_error))
			return false;
		auto& slots = Slots();
		const auto free = std::ranges::find_if(slots, [](const Slot& a_slot) { return !a_slot.instance; });
		if (free == slots.end()) {
			a_error = std::format("all {} slots run an instance", kSlots);
			return false;
		}
		auto inst = std::make_shared<Instance>();
		inst->desc = a_desc;
		inst->desc.maxHold = (std::clamp)(a_desc.maxHold, 1u, Core::kMaxHold);
		D3D11_TEXTURE2D_DESC source{};
		if (!SourceDesc(a_desc.sourceTarget, source)) {
			a_error = std::format("the source (engine target {}) has no texture", a_desc.sourceTarget);
			return false;
		}
		if (a_desc.sourceTarget < 0)
			inst->source = RenderGraph::Engine::UiTargets::Current().backBuffer;
		else if (!RenderGraph::Engine::Targets::Unbacked(RenderGraph::Engine::Targets::Colour(static_cast<std::uint32_t>(a_desc.sourceTarget))))
			inst->source = FrameAnchors::EngineTexture(FrameAnchors::Colour(static_cast<std::uint32_t>(a_desc.sourceTarget)));
		inst->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN));
		inst->motion = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR));
		if (!inst->source || !inst->depth || !inst->motion) {
			a_error = "the source, the main depth or the motion vectors have no graph slot";
			return false;
		}
		inst->sourceFormat = source.Format;
		auto& l = inst->layout;
		l.displayWidth = source.Width;
		l.displayHeight = source.Height;
		const float scale = (std::clamp)(a_desc.analysisScale, 0.125f, 1.0f);
		l.analysisWidth = (std::max)(8u, static_cast<std::uint32_t>(std::ceil(source.Width * scale)));
		l.analysisHeight = (std::max)(8u, static_cast<std::uint32_t>(std::ceil(source.Height * scale)));
		l.cellPx = 8;
		l.cellsX = (l.analysisWidth + 7) / 8;
		l.cellsY = (l.analysisHeight + 7) / 8;
		l.maxHold = inst->desc.maxHold;
		inst->slots = l.maxHold + 4;
		inst->rng.seed(a_desc.injector.seed);
		Core::Tuning tuning;
		tuning.minArea = a_desc.minArea;
		tuning.strongRatio = a_desc.strongRatio;
		tuning.minRatio = a_desc.minRatio;
		tuning.isolationFrames = a_desc.isolationFrames;
		inst->output = std::make_shared<Output>(Output::Options{ .directory = a_desc.outDir,
			.name = a_desc.name,
			.layout = l,
			.tuning = tuning,
			.capacity = kCapacity,
			.fingerprint = a_desc.fingerprint,
			.dumpFeatures = a_desc.dumpFeatures,
			.writeImage = [](const std::filesystem::path& a_path, std::uint32_t a_width, std::uint32_t a_height, const std::uint32_t* a_pixels) {
				DirectX::Image out{ a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, std::size_t(a_width) * 4, std::size_t(a_width) * 4 * a_height,
					reinterpret_cast<std::uint8_t*>(const_cast<std::uint32_t*>(a_pixels)) };
				return SUCCEEDED(DirectX::SaveToWICFile(out, DirectX::WIC_FLAGS_NONE, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), a_path.c_str()));
			},
			// WIC writes the crop strips.
			.workerScope = []() -> std::shared_ptr<void> {
				if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
					return nullptr;
				return std::shared_ptr<void>(nullptr, [](void*) { CoUninitialize(); });
			},
			.onEvent = [name = a_desc.name](const Core::Event& event) {
				logger::info("[FlickerScope] {}: {} event at frame {} (present {}), hold {}, {} cells, rect {}x{} at {},{}, spike {:.3f} ({:.2f}x floor){}", name,
					event.kind, event.testSerial, event.frames.size() > 2 ? event.frames[2].ids.present : 0u, event.hold, event.cellCount, event.rectPx[2], event.rectPx[3],
					event.rectPx[0], event.rectPx[1], event.spike, event.ratioOverFloor, event.suspect ? ", reprojection suspect" : "");
			} });
		(void)QueuedPrograms();
		inst->serial = ++NextSerial();
		free->instance = inst;
		free->serialSeen->Observe(inst->serial);
		{
			auto& pending = Pending();
			std::scoped_lock guard(pending.lock);
			pending.live.push_back(inst);
		}
		logger::info("[FlickerScope] {}: started in slot {} on {} ({}x{}, format {}), motion {}, hold up to {}, into {}", a_desc.name, free->index,
			a_desc.sourceTarget < 0 ? std::string("the clean scene") : std::format("engine target {}", a_desc.sourceTarget), source.Width, source.Height,
			static_cast<int>(source.Format), static_cast<int>(a_desc.motion), l.maxHold, a_desc.outDir.string());
		return true;
	}

	/** @brief Render thread. Stops the named instance, or all of them for an empty name. */
	void StopOnRender(std::string_view a_name)
	{
		for (auto& slot : Slots())
			if (slot.instance && (a_name.empty() || slot.instance->desc.name == a_name))
				Finish(slot);
	}

	/** @brief Render thread. Applies the steps' requests in order. A start that fails frees its name and logs why. */
	void ApplyRequests()
	{
		std::vector<Requests::Request> queue;
		{
			auto& pending = Pending();
			std::scoped_lock guard(pending.lock);
			queue.swap(pending.queue);
		}
		for (auto& request : queue) {
			if (!request.start) {
				StopOnRender(request.name);
				continue;
			}
			std::string error;
			if (StartOnRender(request.desc, error))
				continue;
			logger::error("[FlickerScope] {}: did not start: {}", request.desc.name, error);
			auto& pending = Pending();
			std::scoped_lock guard(pending.lock);
			pending.names.erase(request.desc.name);
		}
	}
}

namespace FlickerScope
{
	using namespace Graph;

	bool Start(const Desc& a_desc, std::string& a_error)
	{
		if (!RenderGraphRuntime::Get().Host() || !RenderGraph::Engine::Targets::SetDeclared()) {
			a_error = "FlickerScope runs in the graph modes only";
			return false;
		}
		auto& pending = Pending();
		std::scoped_lock guard(pending.lock);
		if (pending.names.contains(a_desc.name)) {
			a_error = std::format("an instance named {} runs already", a_desc.name);
			return false;
		}
		if (pending.names.size() >= kSlots) {
			a_error = std::format("all {} slots run an instance", kSlots);
			return false;
		}
		pending.names.insert(a_desc.name);
		pending.queue.push_back({ .start = true, .desc = a_desc, .name = {} });
		return true;
	}

	bool Stop(std::string_view a_name, std::string& a_error)
	{
		auto& pending = Pending();
		std::scoped_lock guard(pending.lock);
		if (!a_name.empty() && !pending.names.contains(std::string(a_name))) {
			a_error = std::format("no instance named {}", a_name);
			return false;
		}
		pending.queue.push_back({ .start = false, .desc = {}, .name = std::string(a_name) });
		return true;
	}

	void StopAtExit()
	{
		if (FrameAnchors::IsRenderOwner()) {
			ApplyRequests();
			StopOnRender({});
			return;
		}
		// Off the render thread the slots are not ours to touch: finish the files of what runs. The process ends next.
		std::vector<std::shared_ptr<Instance>> live;
		{
			auto& pending = Pending();
			std::scoped_lock guard(pending.lock);
			live = pending.live;
		}
		for (const auto& instance : live) {
			if (instance->finished.exchange(true))
				continue;
			instance->output->Finish(DescJson(instance->desc));
			Report(*instance, instance->output->Stats());
			logger::info("[FlickerScope] {}: finished at exit", instance->desc.name);
		}
	}

	void OnSceneReady()
	{
		ApplyRequests();
		bool armed = false;
		for (auto& slot : Slots()) {
			if (!slot.instance)
				continue;
			const auto held = slot.client.Held(kAnchor);
			if (!held || held->serial != slot.instance->serial || !held.Draws()) {
				++slot.instance->lagged;
				continue;
			}
			slot.instance->armed = true;
			armed = true;
		}
		if (!armed)
			return;
		(void)FrameAnchors::Run(kAnchor);
		for (auto& slot : Slots())
			if (slot.instance)
				slot.instance->armed = false;
	}
}

#endif
