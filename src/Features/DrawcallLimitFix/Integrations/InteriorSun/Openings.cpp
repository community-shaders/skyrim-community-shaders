// Interior Sun's physical opening detection on the render graph. See Openings.h.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Integrations/InteriorSun/InteriorSun.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/Openings.h"

#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/DrawnChanges.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/InteriorSun.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/Testing/GraphFrames.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"

#include <ORGModuleServices/Async/LatestSlot.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/RunSlots.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <limits>

namespace DCLF::Integrations::InteriorSun::Openings
{
	namespace
	{
		namespace Vars = RenderGraph::Frame::Vars;
		using Float3 = std::array<float, 3>;

		constexpr const char* kShader = "InteriorSun/OpeningsOrg.hlsl";
		constexpr std::string_view kOwner = "Interior Sun";
		constexpr std::string_view kVarWriter = "interior sun openings";

		constexpr std::uint32_t kAxes = 3;
		constexpr std::uint32_t kGroup = 8;
		constexpr std::uint32_t kReduction = 4;
		constexpr std::uint32_t kMaxGrid = 1024;
		constexpr std::uint32_t kMaxLevels = 5;  // 1024, 256, 64, 16 and 4 cells a side
		constexpr std::uint32_t kRegionWords = 3;
		// An axis's kept words: two cells a word, then its tiles.
		constexpr std::uint32_t kCellWords = kMaxGrid * kMaxGrid / 2;
		constexpr std::uint32_t kTileWords = (kMaxGrid / kGroup) * (kMaxGrid / kGroup);
		constexpr std::uint32_t kAxisWords = kCellWords + kTileWords;
		constexpr std::uint32_t kArgumentWords = 4;

		/** @brief How many times the rims can be refined at most: light needs a pass to cross a group. A pass that changes none is the last. */
		constexpr std::uint32_t RefinePasses(std::uint32_t a_width, std::uint32_t a_height) { return 2 * std::max(a_width, a_height) / kGroup; }

		constexpr std::uint32_t WorkWords()
		{
			std::uint32_t levels = 0;
			for (std::uint32_t size = kMaxGrid, i = 0; i < kMaxLevels; ++i, size = (size + kReduction - 1) / kReduction)
				levels += size * size;
			return 2 * levels + (1 + kRegionWords) * kMaxGrid * kMaxGrid + 4 * (RefinePasses(kMaxGrid, kMaxGrid) + 1);
		}

		/** @brief Must match ShellShape in OpeningsOrg.hlsl. */
		struct ShapeBlock
		{
			float toClip[3][4]{};
			std::uint32_t vertexAddress[2]{};
			std::uint32_t indexAddress[2]{};
			std::uint32_t vertexLayout[2]{};
			std::uint32_t vertexStride = 0;
			std::uint32_t firstIndex = 0;
			std::uint32_t placements = 0;
			std::uint32_t objectIndex = 0;
			std::uint32_t diffuse = 0;
			std::uint32_t sampler = 0;
			float uvTransform[4]{ 1.0f, 1.0f, 0.0f, 0.0f };
			float alphaThreshold = -1.0f;
		};
		static_assert(sizeof(ShapeBlock) == 29 * 4, "OpeningsOrg.hlsl's ShellShape is 29 words");

		/** @brief Must match the push block of OpeningsOrg.hlsl's OPENING_DETECT: its handles, then OpeningStep. */
		struct StepBlock
		{
			std::uint32_t shellDepth = 0, work = 0, openings = 0, drawArguments = 0;
			std::uint32_t size[2]{};
			std::uint32_t sourceSize[2]{};
			std::uint32_t depth = 0;
			std::uint32_t rim = 0;
			std::uint32_t source = 0;
			std::uint32_t candidates = 0;
			std::uint32_t regions = 0;
			std::uint32_t passes = 0;
			std::uint32_t pass = 0;
			std::uint32_t passCount = 0;
			float depthDrop = 0.0f;
			std::uint32_t rimCoverage = 0;
			float minimumSpan = 0.0f;
			float maximumSpan = 0.0f;
			std::uint32_t traceRims = 0;
			std::uint32_t cells = 0;
			std::uint32_t tiles = 0;
			std::uint32_t arguments = 0;
		};
		static_assert(sizeof(StepBlock) == 24 * 4, "OpeningsOrg.hlsl's detection block is 24 words");

		enum class Kernel : std::uint32_t
		{
			LoadShell,
			ResetPasses,
			ReduceDepth,
			FindRims,
			RefineRims,
			SeedRegions,
			JoinRegions,
			MeasureRims,
			ClassifyOpenings,
			FindWideCenters,
			ExtendOpeningRims,
			StoreOpenings,
			Count
		};
		constexpr std::array<const wchar_t*, static_cast<std::size_t>(Kernel::Count)> kKernelEntries{ L"LoadShell", L"ResetPasses", L"ReduceDepth", L"FindRims", L"RefineRims", L"SeedRegions",
			L"JoinRegions", L"MeasureRims", L"ClassifyOpenings", L"FindWideCenters", L"ExtendOpeningRims", L"StoreOpenings" };

		/** @brief One shape of the shell, as the tables hold it. */
		struct Shape
		{
			std::uint32_t slot = 0;
			std::uint32_t geometryIndex = 0;
			std::uint32_t materialIndex = 0;
			std::uint32_t flags = 0;
			const RE::BSGeometry* geometry = nullptr;  // a key
			bool operator==(const Shape&) const = default;
		};
		using Shell = std::vector<Shape>;

		/** @brief A shell whose placements were read: what it is, and where. */
		struct PlacedShell
		{
			std::shared_ptr<const Shell> shell;
			std::uint64_t content = 0;  // of its shapes and their transforms, whatever their order
			std::vector<std::array<float, 4>> bounds;
		};

		/** @brief Reads the shell's placements where the frame values finish. Its calls come one at a time, in order. */
		struct Follower
		{
			std::shared_ptr<const Shell> shell;  // the last one posted
			std::uint64_t upload = 0;            // whose rows it was posted with
			org::async::LatestSlot<PlacedShell> placed;
		};

		struct Limits
		{
			float minimumWidth = 0.0f, maximumWidth = 0.0f, depthDrop = 0.0f;
			std::uint32_t rimCoverage = 0;
			bool traceRims = false;
			bool operator==(const Limits&) const = default;
		};

		/** @brief An axis's grid: cells of `pitch` units along u and v, and depth along the axis. */
		struct Grid
		{
			Float3 u{}, v{}, ray{}, origin{};
			float pitch = 0.0f, depthRange = 0.0f;
			std::uint32_t width = 0, height = 0;
		};

		/** @brief What an axis's result was made from. */
		struct Result
		{
			bool made = false;
			bool positive = false;
			std::uint64_t content = 0;
			Limits limits;
			Draw draw;
		};

		struct ShellDraw
		{
			ShapeBlock block;
			std::uint32_t indexCount = 0;
			bool twoSided = false;
		};

		struct Step
		{
			Kernel kernel = Kernel::LoadShell;
			StepBlock block;
			std::uint32_t groupsX = 0, groupsY = 0;
			std::uint32_t indirectWord = 0;  // with groupsX 0: the word of the work buffer that has the counts
		};

		/** @brief One axis's detection, which a frame's run records. */
		struct RunData
		{
			std::vector<ShellDraw> shapes;
			std::vector<Step> steps;
			std::uint32_t width = 0, height = 0;
			std::uint64_t frame = 0;
		};

		struct Resources
		{
			Kept kept;
			RenderGraph::Frame::DeclaredTexture2D depth;
			RenderGraph::Frame::DeclaredBuffer work;
			RenderGraph::Programs::Fixed<RasterProgram> shell, shellTwoSided;
			std::array<RenderGraph::Programs::Fixed<ComputeProgram>, static_cast<std::size_t>(Kernel::Count)> kernels;
			org::RunSlots<RunData> runs;
			// The last frame whose detection was recorded. Written where the pass records, read by the next commit.
			mutable std::atomic<std::uint64_t> detectedFrame{ 0 };
		};
		std::shared_ptr<Resources> resources;

		/** @brief The cell's state. Render thread. */
		struct State
		{
			std::uint32_t cell = 0;
			// The tables' logs as the shell was last listed.
			std::array<std::uint64_t, 3> listed{};
			std::shared_ptr<const Shell> shell;
			std::shared_ptr<Follower> follower = std::make_shared<Follower>();
			PlacedShell placed;
			std::array<Result, kAxes> results{};
			const void* keptVersion = nullptr;  // the results' buffer they are in
		};
		State state;
		bool keptSet = false, workSet = false;

		void SetVariable(Vars::Var<bool> a_variable, bool& a_set, bool a_on)
		{
			if (a_set == a_on)
				return;
			a_set = a_on;
			Vars::Set(a_variable, a_on, kVarWriter);
		}
		void SetKept(bool a_on) { SetVariable(Vars::InteriorSunOpenings(), keptSet, a_on); }
		void SetWork(bool a_on) { SetVariable(Vars::InteriorSunOpeningsWork(), workSet, a_on); }

		void ListShell(const SceneTables& a_tables)
		{
			const std::array<std::uint64_t, 3> now{ a_tables.changeLog.End(), a_tables.geometryLog.End(), a_tables.materialLog.End() };
			if (state.shell && now == state.listed)
				return;
			state.listed = now;
			auto shell = std::make_shared<Shell>();
			if (state.shell)
				shell->reserve(state.shell->size() + 16);
			for (std::uint32_t o = 0; o < a_tables.featureBits.size(); ++o) {
				if (!(a_tables.featureBits[o] & kFeatureShell))
					continue;
				const auto& object = a_tables.objects[o];
				if (object.flags & (kObjectNoBindings | kObjectPaletteBlock) || object.geometryIndex >= a_tables.geometries.size() ||
					object.materialIndex >= a_tables.materials.size())
					continue;
				const auto& geometry = a_tables.geometries[object.geometryIndex];
				if (!geometry.vertexRef || !geometry.indexRef || !geometry.indexCount)
					continue;
				constexpr std::uint32_t kLook = kObjectAlphaTest | kObjectTwoSided | (0xFFu << kObjectAlphaThresholdShift);
				shell->push_back({ o, object.geometryIndex, object.materialIndex, object.flags & kLook, a_tables.objectGeometry[o] });
			}
			if (!state.shell || *shell != *state.shell)
				state.shell = std::move(shell);
		}

		std::uint64_t Mix(std::uint64_t a_hash, std::uint64_t a_word)
		{
			a_hash = (a_hash ^ a_word) * 0x9E3779B97F4A7C15ull;
			return a_hash ^ (a_hash >> 29);
		}

		/** @brief Where the frame's rows are final. Posts a_shell when it is new or one of its shapes moved. */
		void ReadPlacements(const DrawnChanges& a_changes, const std::shared_ptr<const Shell>& a_shell, Follower& a_follower)
		{
			if (!a_changes.Upload())
				return;
			if (a_follower.shell == a_shell && std::ranges::none_of(*a_shell, [&](const Shape& a_shape) { return a_changes.PlacementSince(a_shape.slot, a_follower.upload); })) {
				a_follower.upload = a_changes.Upload();
				return;
			}
			auto placed = std::make_unique<PlacedShell>();
			placed->shell = a_shell;
			placed->bounds.reserve(a_shell->size());
			for (const auto& shape : *a_shell) {
				const auto* row = a_changes.Placement(shape.slot);
				if (!row)
					return;
				std::uint64_t hash = Mix(reinterpret_cast<std::uintptr_t>(shape.geometry), shape.flags);
				for (const float value : row->world)
					hash = Mix(hash, std::bit_cast<std::uint32_t>(value));
				placed->content += hash;
				// A row without a bound has the largest radius, a hidden one a negative one.
				if (row->bound[3] > 0.0f && row->bound[3] < 1.0e30f)
					placed->bounds.push_back({ row->bound[0], row->bound[1], row->bound[2], row->bound[3] });
			}
			a_follower.shell = a_shell;
			a_follower.upload = a_changes.Upload();
			a_follower.placed.Post(std::move(placed));
		}

		Float3 Cross(const Float3& a_a, const Float3& a_b)
		{
			return { a_a[1] * a_b[2] - a_a[2] * a_b[1], a_a[2] * a_b[0] - a_a[0] * a_b[2], a_a[0] * a_b[1] - a_a[1] * a_b[0] };
		}

		/** @brief The grid of an axis (InteriorSunOpenings.cpp, Detector::FitGrid): cells of half the smallest opening, larger for a room past the largest grid. */
		bool FitGrid(const Float3& a_ray, float a_minimumWidth, const std::vector<std::array<float, 4>>& a_bounds, Grid& a_out)
		{
			a_out.ray = a_ray;
			a_out.u = Cross(std::abs(a_ray[2]) < 0.99f ? Float3{ 0, 0, 1 } : Float3{ 0, 1, 0 }, a_ray);
			a_out.v = Cross(a_ray, a_out.u);
			Float3 lower, upper;
			lower.fill(std::numeric_limits<float>::max());
			upper.fill(std::numeric_limits<float>::lowest());
			const std::array axes{ a_out.u, a_out.v, a_out.ray };
			for (const auto& bound : a_bounds)
				for (std::size_t i = 0; i < 3; ++i) {
					const float centre = axes[i][0] * bound[0] + axes[i][1] * bound[1] + axes[i][2] * bound[2];
					lower[i] = std::min(lower[i], centre - bound[3]);
					upper[i] = std::max(upper[i], centre + bound[3]);
				}
			const float span = std::max(upper[0] - lower[0], upper[1] - lower[1]);
			if (a_bounds.empty() || !std::isfinite(span) || !std::isfinite(upper[2] - lower[2]))
				return false;
			float pitch = a_minimumWidth * 0.5f;
			while (span > pitch * (kMaxGrid - 2 * kGroup))
				pitch *= 2.0f;
			a_out.pitch = pitch;
			a_out.origin = { (std::floor(lower[0] / pitch) - 1.0f) * pitch, (std::floor(lower[1] / pitch) - 1.0f) * pitch, lower[2] - pitch };
			a_out.depthRange = upper[2] + pitch - a_out.origin[2];
			const auto size = [&](float a_extent) { return static_cast<std::uint32_t>(std::ceil((a_extent / pitch + 1.0f) / kGroup)) * kGroup; };
			a_out.width = std::min(size(upper[0] - a_out.origin[0]), kMaxGrid);
			a_out.height = std::min(size(upper[1] - a_out.origin[1]), kMaxGrid);
			return true;
		}

		/** @brief The shell's draws into a_grid. False while a cutout's diffuse or texcoords are on their way. */
		bool MakeShapes(const Api::CommitContext& a_commit, const Shell& a_shell, const Grid& a_grid, bool a_doubleSided, std::vector<ShellDraw>& a_out)
		{
			const auto& tables = a_commit.tables;
			const auto& g = a_grid;
			ShapeBlock base;
			const float x = 2.0f / (g.width * g.pitch), y = -2.0f / (g.height * g.pitch), z = 1.0f / g.depthRange;
			for (std::size_t i = 0; i < 3; ++i) {
				base.toClip[0][i] = g.u[i] * x;
				base.toClip[1][i] = g.v[i] * y;
				base.toClip[2][i] = g.ray[i] * z;
			}
			base.toClip[0][3] = -1.0f - g.origin[0] * x;
			base.toClip[1][3] = 1.0f - g.origin[1] * y;
			base.toClip[2][3] = -g.origin[2] * z;
			base.placements = FrameValues::Get().PlacementsIndex();
			auto& textures = GpuTextures::Get();
			std::vector<std::shared_ptr<const void>> owners;
			a_out.reserve(a_shell.size());
			for (const auto& shape : a_shell) {
				const auto& geometry = tables.geometries[shape.geometryIndex];
				const auto& material = tables.materials[shape.materialIndex];
				ShellDraw draw{ .block = base, .indexCount = geometry.indexCount, .twoSided = a_doubleSided || (shape.flags & kObjectTwoSided) != 0 };
				auto& block = draw.block;
				block.vertexAddress[0] = geometry.vertexRef.viewSlot;
				block.vertexAddress[1] = geometry.vertexRef.byteOffset;
				block.indexAddress[0] = geometry.indexRef.viewSlot;
				block.indexAddress[1] = geometry.indexRef.byteOffset;
				block.vertexLayout[0] = static_cast<std::uint32_t>(geometry.vertexDesc);
				block.vertexLayout[1] = static_cast<std::uint32_t>(geometry.vertexDesc >> 32);
				block.vertexStride = geometry.vertexStride;
				block.firstIndex = geometry.firstIndex;
				block.objectIndex = shape.slot;
				if (auto* diffuse = (shape.flags & kObjectAlphaTest) ? material.textures[0] : nullptr) {
					GpuTextures::Binding texture;
					const auto resolved = textures.ResolveBinding(diffuse).Take(texture);
					if (resolved.Waits())
						return false;
					auto sampler = textures.SamplerBinding(material.addressModes[0], static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic));
					// A diffuse that never binds cuts nothing out, as one the material lacks.
					if (!resolved.Ready() || !texture || !sampler) {
						a_out.push_back(draw);
						continue;
					}
					std::array<float, 4> texcoord{ 0.0f, 0.0f, 1.0f, 1.0f };
					if (WriterPublish::TryTexcoordsAt(tables.materialSlotKey[shape.materialIndex].first, 0, FrameGlobals::Current().material.vanilla.textureFlips, texcoord) ==
						WriterPublish::TexcoordRead::Busy)
						return false;
					block.diffuse = texture.index;
					block.sampler = sampler.index;
					block.uvTransform[0] = texcoord[2];
					block.uvTransform[1] = texcoord[3];
					block.uvTransform[2] = texcoord[0];
					block.uvTransform[3] = texcoord[1];
					block.alphaThreshold = static_cast<float>((shape.flags >> kObjectAlphaThresholdShift) & 0xFFu) / 255.0f;
					owners.push_back(std::move(texture.owner));
					owners.push_back(std::move(sampler.owner));
				}
				a_out.push_back(draw);
			}
			a_commit.executionOwners.insert(a_commit.executionOwners.end(), std::make_move_iterator(owners.begin()), std::make_move_iterator(owners.end()));
			return true;
		}

		/** @brief The detection's dispatches, as Detector::BuildFace runs them (InteriorSunOpenings.cpp). */
		std::vector<Step> MakeSteps(const Grid& a_grid, const Limits& a_limits, std::uint32_t a_axis)
		{
			struct Level
			{
				std::uint32_t width = 0, height = 0, depth = 0, rim = 0;
			};
			std::vector<Level> levels;
			std::uint32_t words = 0;
			for (std::uint32_t w = a_grid.width, h = a_grid.height;; w = (w + kReduction - 1) / kReduction, h = (h + kReduction - 1) / kReduction) {
				levels.push_back({ w, h, words, words + w * h });
				words += 2 * w * h;
				if (w <= kGroup && h <= kGroup)
					break;
			}
			const std::uint32_t cells = a_grid.width * a_grid.height;
			StepBlock base;
			base.candidates = words;
			base.regions = words + cells;
			base.passes = base.regions + kRegionWords * cells;
			base.passCount = RefinePasses(a_grid.width, a_grid.height);
			base.depthDrop = a_limits.depthDrop / a_grid.depthRange;
			base.rimCoverage = a_limits.rimCoverage;
			base.minimumSpan = a_limits.minimumWidth / a_grid.pitch;
			base.maximumSpan = a_limits.maximumWidth / a_grid.pitch;
			base.traceRims = a_limits.traceRims ? 1 : 0;
			base.cells = a_axis * kAxisWords;
			base.tiles = base.cells + kCellWords;
			base.arguments = a_axis * kArgumentWords;

			std::vector<Step> steps;
			steps.reserve(base.passCount + 24);
			const auto at = [&](Kernel a_kernel, const Level& a_level, const Level* a_source, std::uint32_t a_sourceWord) -> Step& {
				Step step{ .kernel = a_kernel, .block = base, .groupsX = (a_level.width + kGroup - 1) / kGroup, .groupsY = (a_level.height + kGroup - 1) / kGroup };
				step.block.size[0] = a_level.width;
				step.block.size[1] = a_level.height;
				step.block.depth = a_level.depth;
				step.block.rim = a_level.rim;
				if (a_source) {
					step.block.sourceSize[0] = a_source->width;
					step.block.sourceSize[1] = a_source->height;
					step.block.source = a_sourceWord;
				}
				return steps.emplace_back(step);
			};
			const auto& grid = levels.front();
			at(Kernel::LoadShell, grid, nullptr, 0);
			auto& reset = at(Kernel::ResetPasses, grid, nullptr, 0);
			reset.groupsX = base.passCount / 64 + 1;
			reset.groupsY = 1;
			for (std::size_t i = 1; i < levels.size(); ++i)
				at(Kernel::ReduceDepth, levels[i], &levels[i - 1], levels[i - 1].depth);
			for (std::size_t i = levels.size(); i-- > 0;) {
				const Level* coarser = i + 1 < levels.size() ? &levels[i + 1] : nullptr;
				at(Kernel::FindRims, levels[i], coarser, coarser ? coarser->rim : 0);
			}
			for (std::uint32_t pass = 0; pass < base.passCount; ++pass) {
				auto& refine = at(Kernel::RefineRims, grid, nullptr, 0);
				refine.groupsX = refine.groupsY = 0;
				refine.indirectWord = base.passes + 4 * pass;
				refine.block.pass = pass;
			}
			for (const auto kernel : { Kernel::SeedRegions, Kernel::JoinRegions, Kernel::MeasureRims, Kernel::ClassifyOpenings })
				at(kernel, grid, nullptr, 0);
			if (a_limits.maximumWidth == 0.0f)
				at(Kernel::FindWideCenters, grid, nullptr, 0);
			if (a_limits.traceRims)
				at(Kernel::ExtendOpeningRims, grid, nullptr, 0);
			at(Kernel::StoreOpenings, grid, nullptr, 0);
			return steps;
		}

		Draw MakeDraw(const Grid& a_grid, const Limits& a_limits, std::uint32_t a_axis)
		{
			Draw draw{ .argumentsOffset = std::uint64_t(a_axis) * kArgumentWords * 4 };
			auto& block = draw.block;
			const auto& g = a_grid;
			for (std::size_t i = 0; i < 3; ++i) {
				block.toWorld[i][0] = g.u[i] * g.pitch;
				block.toWorld[i][1] = g.v[i] * g.pitch;
				block.toWorld[i][2] = g.ray[i] * g.depthRange;
				block.toWorld[i][3] = g.u[i] * g.origin[0] + g.v[i] * g.origin[1] + g.ray[i] * g.origin[2];
			}
			block.cells = a_axis * kAxisWords;
			block.tiles = block.cells + kCellWords;
			block.width = g.width;
			block.height = g.height;
			block.clearance = a_limits.traceRims ? a_limits.depthDrop : 0.0f;
			return draw;
		}

		struct PassFrame
		{
			std::shared_ptr<const Resources> resources;
		};

		struct ShellBindings
		{
			org::DeclaredViewToken depth;
		};

		/** @brief The shell's nearest depth along the axis. */
		class ShellPass final : public org::TypedRenderGraphPass<ShellPass, PassFrame, ShellBindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			explicit ShellPass(std::shared_ptr<const Resources> a_resources) :
				resources(std::move(a_resources)) {}

			ShellBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				ShellBindings bindings{ a_builder.RenderTarget(org::ResourceResolverAndRange(*resources->depth->Versioned())).View() };
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements);
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}
			PassFrame Prepare(const ShellBindings&, const org::PassPrepareContext&) const { return { resources }; }
			static bool SkipsAtExecution(const ShellBindings&, const PassFrame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.resources->runs.Find(a_recording.Run());
			}

			static void Record(const ShellBindings& a_bindings, const PassFrame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.resources->runs.Find(a_recording.Run());
				const auto program = a_frame.resources->shell.Get(), twoSided = a_frame.resources->shellTwoSided.Get();
				if (!run || !program || !twoSided)
					return;
				RasterProgram::PassRun passes(a_recording);
				const RasterProgram::Viewport viewport{ .width = run->width, .height = run->height };
				const RasterProgram::Colour clear{ .view = &a_bindings.depth, .load = rhi::LoadOp::Clear, .clear = { 1.0f, 1.0f, 1.0f, 1.0f } };
				program->Draw(passes, { .colours = std::span(&clear, 1), .viewport = viewport, .vertexCount = 0, .debugName = "Openings clear" });
				const RasterProgram::Colour target{ .view = &a_bindings.depth, .load = rhi::LoadOp::Load };
				for (const auto& shape : run->shapes)
					(shape.twoSided ? twoSided : program)->Draw(passes, { .colours = std::span(&target, 1), .viewport = viewport, .constants = ShaderBindings::Data(shape.block), .vertexCount = shape.indexCount, .debugName = "Openings shell" });
			}

		private:
			std::shared_ptr<const Resources> resources;
		};

		struct DetectBindings
		{
			org::DeclaredViewToken depth, work, openings, arguments;
			org::ResourceBindingToken workBuffer;
		};

		/** @brief Finds the axis's openings in the shell's depth and stores them in its part of the kept buffers. */
		class DetectPass final : public org::TypedRenderGraphPass<DetectPass, PassFrame, DetectBindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			explicit DetectPass(std::shared_ptr<const Resources> a_resources) :
				resources(std::move(a_resources)) {}

			DetectBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto write = [&](const RenderGraph::Frame::DeclaredBuffer& a_buffer) { return a_builder.UnorderedAccess(org::ResourceResolverAndRange(*a_buffer->BufferVersions())); };
				DetectBindings bindings;
				bindings.depth = a_builder.ShaderResource(org::ResourceResolverAndRange(*resources->depth->Versioned())).View();
				const auto work = write(resources->work);
				bindings.work = work.View();
				bindings.workBuffer = work.Resource();
				bindings.openings = write(resources->kept.openings).View();
				bindings.arguments = write(resources->kept.arguments).View();
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}
			PassFrame Prepare(const DetectBindings&, const org::PassPrepareContext&) const { return { resources }; }
			static bool SkipsAtExecution(const DetectBindings&, const PassFrame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.resources->runs.Find(a_recording.Run());
			}

			static void Record(const DetectBindings& a_bindings, const PassFrame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.resources->runs.Find(a_recording.Run());
				if (!run)
					return;
				const auto work = a_recording.Resolve(a_bindings.workBuffer).GetHandle();
				bool first = true;
				for (const auto& step : run->steps) {
					const auto program = a_frame.resources->kernels[static_cast<std::size_t>(step.kernel)].Get();
					if (!program)
						return;
					// Each step reads what the one before it wrote, a refinement also its group counts.
					if (!std::exchange(first, false)) {
						const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
						a_recording.Commands().Barriers({ {}, {}, { &barrier, 1 } });
					}
					StepBlock block = step.block;
					block.shellDepth = a_recording.Index(a_bindings.depth);
					block.work = a_recording.Index(a_bindings.work);
					block.openings = a_recording.Index(a_bindings.openings);
					block.drawArguments = a_recording.Index(a_bindings.arguments);
					if (step.groupsX)
						program->Dispatch(a_recording, ShaderBindings::Data(block), step.groupsX, step.groupsY, 1);
					else
						program->DispatchIndirect(a_recording, ShaderBindings::Data(block), work, std::uint64_t(step.indirectWord) * 4);
				}
				a_frame.resources->detectedFrame.store(run->frame, std::memory_order_relaxed);
			}

		private:
			std::shared_ptr<const Resources> resources;
		};

		template <class Pass>
		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			return resources && a_context.Interior() ? std::make_shared<Pass>(resources) : nullptr;
		}

		D3D11_BUFFER_DESC BufferDesc(std::uint32_t a_words)
		{
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = a_words * 4;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = 4;
			return desc;
		}

		RasterProgram::Desc ShellDesc(rhi::CullMode a_cull)
		{
			return { .pixelSource = kShader,
				.pixelEntry = L"ShellPS",
				.vertexSource = kShader,
				.vertexEntry = L"ShellVS",
				.constantWords = ShaderBindings::Words<ShapeBlock>(),
				.defines = { { L"OPENING_SHELL", L"1" } },
				.targets = { { .format = rhi::Format::R32_Float,
					.blend = { .enable = true, .srcColor = rhi::BlendFactor::One, .dstColor = rhi::BlendFactor::One, .colorOp = rhi::BlendOp::Min, .srcAlpha = rhi::BlendFactor::One, .dstAlpha = rhi::BlendFactor::One, .alphaOp = rhi::BlendOp::Min } } },
				.raster = { .cull = a_cull } };
		}

		namespace H = ::Snapshot::Holders;
		[[maybe_unused]] const bool g_openingHolders = H::Register({ .name = "InteriorSun.Openings", .bound = H::Bound::World, .side = H::Side::Render, .count = [] { return H::Count{ .items = state.shell ? static_cast<std::uint32_t>(state.shell->size()) : 0u }; }, .holds = "the cell's static shell by table slot, and the openings found in it (6.2 MB)", .end = [] { Release(); }, .endSide = H::Side::Render });
	}

	void Setup()
	{
		using namespace RenderGraph::Frame;
		auto made = std::make_shared<Resources>();
		const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::Persistent, .versioned = true };
		const auto buffer = [&](const char* a_name, Vars::Var<bool> a_exists, std::uint32_t a_words) {
			return DeclareBuffer(a_name, DependsOn(a_exists), [a_exists, a_words](const Inputs& a_in) { return BufferDesc(a_in.Get(a_exists) ? a_words : 1u); }, options);
		};
		made->kept.openings = buffer("InteriorSun::Openings", Vars::InteriorSunOpenings(), kAxes * kAxisWords);
		made->kept.arguments = buffer("InteriorSun::OpeningArguments", Vars::InteriorSunOpenings(), kAxes * kArgumentWords);
		made->work = buffer("InteriorSun::OpeningWork", Vars::InteriorSunOpeningsWork(), WorkWords());
		const auto depthDesc = [](const Inputs& a_in) {
			const std::uint32_t size = a_in.Get(Vars::InteriorSunOpeningsWork()) ? kMaxGrid : 1u;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = desc.Height = size;
			desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			return desc;
		};
		made->depth = DeclareTexture2D("InteriorSun::OpeningShell", DependsOn(Vars::InteriorSunOpeningsWork()), depthDesc, options);
		made->shell = RenderGraph::Programs::Queue(kOwner, ShellDesc(rhi::CullMode::Back));
		made->shellTwoSided = RenderGraph::Programs::Queue(kOwner, ShellDesc(rhi::CullMode::None));
		for (std::size_t i = 0; i < made->kernels.size(); ++i)
			made->kernels[i] = RenderGraph::Programs::Queue(kOwner,
				ComputeProgram::Desc{ .source = kShader, .entry = kKernelEntries[i], .constantWords = ShaderBindings::Words<StepBlock>(), .defines = { { L"OPENING_DETECT", L"1" } } });
		resources = std::move(made);
	}

	const Kept& Buffers() { return resources->kept; }

	void RegisterPasses(Api::InstallContext& a_context, bool (*a_present)())
	{
		a_context.RegisterPass({ .key = "interior-sun.opening-shell", .passName = "cs.dclf.shadow.opening-shell", .kind = Api::PassKind::Render, .make = &Make<ShellPass>, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = a_present });
		a_context.RegisterPass({ .key = "interior-sun.opening-detect", .passName = "cs.dclf.shadow.opening-detect", .kind = Api::PassKind::Compute, .make = &Make<DetectPass>, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = a_present });
	}

	void DropRun(const org::RunRef& a_run)
	{
		if (resources)
			resources->runs.DropRun(a_run);
	}

	Frame Commit(const Api::CommitContext& a_commit, const std::array<float, 3>* a_direction)
	{
		Frame frame;
		if (!resources)
			return frame;
		const auto* block = Snapshot::CurrentBlock<::InteriorSun::Block>();
		if (!block || !block->windows || !block->detectOpenings) {
			Release();
			return frame;
		}
		// Another room's openings are never drawn.
		if (state.cell != block->cell) {
			state = {};
			state.cell = block->cell;
		}
		ListShell(a_commit.tables);
		if (state.shell->empty())
			return frame;
		frame.wanted = true;
		SetKept(true);
		FrameValues::Get().AfterValues([shell = state.shell, follower = state.follower](const DrawnChanges& a_changes) { ReadPlacements(a_changes, shell, *follower); });
		state.follower->placed.TakeInto(state.placed);
		if (!Vars::Adopted(Vars::InteriorSunOpenings()) || !a_direction)
			return frame;
		// A new version of the buffer holds no results.
		if (const void* version = resources->kept.openings->Graph().get(); version != state.keptVersion) {
			state.keptVersion = version;
			state.results = {};
		}
		static auto* const counts = RenderGraph::TestSupport::GraphFrames::CountsOf("cs.interior-sun.openings");
		if (const auto detected = resources->detectedFrame.load(std::memory_order_relaxed))
			RenderGraph::TestSupport::GraphFrames::NoteGraph(counts, detected);

		const Limits limits{ block->minimumOpeningWidth, block->maximumOpeningWidth, block->minimumDepthDrop, block->minimumRimCoverage, block->traceOpeningRims };
		const std::uint64_t content = Mix(state.placed.content, block->unculledCasters);
		// Only a shell whose placements were read with these slots can be drawn.
		const bool placed = state.placed.shell == state.shell && !state.placed.bounds.empty();
		bool due = false, started = false;
		for (std::uint32_t axis = 0; axis < kAxes; ++axis) {
			auto& result = state.results[axis];
			const bool positive = (*a_direction)[axis] > 0.0f;
			if ((*a_direction)[axis] == 0.0f)
				continue;
			const auto current = [&] { return result.made && result.positive == positive && result.content == content && result.limits == limits; };
			if ((!placed || !current()) && !started) {
				due = true;
				if (placed && Vars::Adopted(Vars::InteriorSunOpeningsWork()) && workSet) {
					Float3 ray{};
					ray[axis] = positive ? 1.0f : -1.0f;
					Grid grid;
					auto run = std::make_shared<RunData>();
					auto* host = RenderGraphRuntime::Get().Host();
					if (host && FitGrid(ray, limits.minimumWidth, state.placed.bounds, grid) && MakeShapes(a_commit, *state.shell, grid, block->unculledCasters, run->shapes)) {
						run->steps = MakeSteps(grid, limits, axis);
						run->width = grid.width;
						run->height = grid.height;
						run->frame = a_commit.frame;
						logger::info("[DCLF] interior sun: finding openings along {}{} in {} shapes, a grid of {}x{} cells of {} units", positive ? '+' : '-', "xyz"[axis], run->shapes.size(),
							grid.width, grid.height, grid.pitch);
						resources->runs.Store(org::host::CurrentRun(*host), std::move(run));
						result = { true, positive, content, limits, MakeDraw(grid, limits, axis) };
						started = true;
					}
				}
			} else if (!current()) {
				due = true;
			}
			// An older result of the same side stays until the next one.
			if (result.made && result.positive == positive)
				frame.draws.push_back(result.draw);
		}
		frame.ready = std::ranges::all_of(std::array{ 0u, 1u, 2u }, [&](std::uint32_t a_axis) { return (*a_direction)[a_axis] == 0.0f || state.results[a_axis].made; });
		// The run recorded this frame has its memory until it retires.
		// While the shell is between two lists nothing tells whether an axis is due, so the memory stays as it is.
		if (placed || !frame.ready)
			SetWork(due);
		return frame;
	}

	void Release()
	{
		if (state.shell || state.cell)
			state = {};
		SetKept(false);
		SetWork(false);
	}
}
