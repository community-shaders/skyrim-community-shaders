// The CPU-driven pipeline's cull: BuildDrawsCS.hlsl's per-input decisions over a ViewBatch's lanes. A change to one is a change to both.

#include "SceneRenderer/Render/Direct/Cull.h"
#include "Utils/Switches.h"
#include "Utils/Zones.h"

#include "SceneRenderer/Render/Direct/CullSimd.h"
#include "SceneRenderer/Render/Direct/StampTable.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include <Tracy/Tracy.hpp>

#include <emmintrin.h>
#include <intrin.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <new>

namespace SceneRenderer::Direct
{
	namespace
	{
		constexpr std::uint32_t kNoRoot = 0xFFFFFFFFu;
		constexpr std::uint32_t kStampMask = Draws::kFrustumStampMask;
		constexpr std::uint32_t kStampFadeHidden = Draws::kFrustumFadeHidden;
		// Skylighting's occlusion map draws only bounds with a radius above 32.
		constexpr float kOcclusionMinRadius = 32.0f;

		bool MainCamera(ViewType a_type)
		{
			return a_type == ViewType::Main || a_type == ViewType::Decal || a_type == ViewType::Forward || a_type == ViewType::Refraction ||
			       a_type == ViewType::Water;
		}
		// Shadow epoch views drop casters under a fading root.
		bool ShadowFamily(ViewType a_type)
		{
			return a_type == ViewType::Sun || a_type == ViewType::Spot || a_type == ViewType::Point || a_type == ViewType::SkyOccluder ||
			       a_type == ViewType::PrecipOccluder;
		}

		/** @brief A bound is outside where dot(n, c) - d < -r. */
		struct PlaneSet
		{
			std::array<std::array<float, 4>, 12> planes{};
			std::uint32_t count = 0;
			void Add(const std::array<float, 4>& a_plane) { planes[count++] = a_plane; }
		};

		PlaneSet PlanesOf(const CullView& a_view)
		{
			PlaneSet set;
			for (std::uint32_t p = 0; p < 6; ++p)
				if (a_view.planeMask & (1u << p))
					set.Add(a_view.planes[p]);
			for (std::uint32_t p = 0; p < 6; ++p) {
				// A clamped shadow view flattens casters in front of its near plane onto it.
				if (p == 4 && (a_view.cullFlags & Draws::kCullNoNearPlane))
					continue;
				if (a_view.clipPlanes[p][0] != 0.0f || a_view.clipPlanes[p][1] != 0.0f || a_view.clipPlanes[p][2] != 0.0f)
					set.Add(a_view.clipPlanes[p]);
			}
			return set;
		}

		struct Spheres
		{
			const float *x, *y, *z, *r;
			Simd::Spheres simd{ x, y, z, r };
		};

		/** @brief Null for the SSE pass. */
		org::cpu::FrustumFn WideFrustum()
		{
			return org::cpu::WideFrustum(Simd::Supported());
		}

		/** @brief Null for ParabolicSse. */
		Simd::ParabolicFn WideParabolic()
		{
			const Simd::Level level = Simd::Supported();
			return level == Simd::Level::Avx512 ? &Simd::ParabolicAvx512 : level == Simd::Level::Avx2 ? &Simd::ParabolicAvx2 :
			                                                                                            nullptr;
		}

		std::uint32_t ParabolicFlagsOf(const CullView& a_view)
		{
			return ((a_view.cullFlags & Draws::kCullParabolicBothSides) ? Simd::kParabolicBothSides : 0u) | ((a_view.cullFlags & Draws::kCullParabolicBack) ? Simd::kParabolicBack : 0u);
		}

		/** @brief ParabolicFn for CPUs without AVX2, without the dead lanes: the light's sphere four lanes at a time, then ParabolicKept for what meets it. */
		void ParabolicSse(const Spheres& a_spheres, std::uint32_t a_count, const std::array<float, 4>& a_sphere, const std::array<float, 4>& a_plane, std::uint32_t a_flags,
			std::uint8_t* a_pass)
		{
			const auto kept = [&](std::uint32_t a_i) {
				return Simd::ParabolicKept(a_spheres.x[a_i], a_spheres.y[a_i], a_spheres.z[a_i], a_spheres.r[a_i], a_sphere.data(), a_plane.data(), a_flags);
			};
			const __m128 sx = _mm_set1_ps(a_sphere[0]), sy = _mm_set1_ps(a_sphere[1]), sz = _mm_set1_ps(a_sphere[2]), sr = _mm_set1_ps(a_sphere[3]);
			std::uint32_t i = 0;
			for (; i + 4 <= a_count; i += 4) {
				const __m128 r = _mm_loadu_ps(a_spheres.r + i);
				const __m128 dx = _mm_sub_ps(_mm_loadu_ps(a_spheres.x + i), sx), dy = _mm_sub_ps(_mm_loadu_ps(a_spheres.y + i), sy),
							 dz = _mm_sub_ps(_mm_loadu_ps(a_spheres.z + i), sz);
				const __m128 reach = _mm_sub_ps(_mm_sub_ps(_mm_sqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz))), r), sr);
				const int bits = _mm_movemask_ps(_mm_or_ps(_mm_cmplt_ps(reach, _mm_setzero_ps()), _mm_cmplt_ps(r, _mm_setzero_ps())));
				for (std::uint32_t k = 0; k < 4; ++k)
					a_pass[i + k] = ((bits >> k) & 1) && kept(i + k) ? 1u : 0u;
			}
			for (; i < a_count; ++i)
				a_pass[i] = kept(i) ? 1u : 0u;
		}

		/** @brief The local shadow lights whose sphere the bound meets and whose planes it is inside. */
		std::uint32_t LocalShadowMask(const CullView& a_view, const float a_bound[4], bool a_landscape, std::uint32_t a_object)
		{
			std::uint32_t mask = 0;
			const float radius = a_bound[3] + a_view.planeMargin;
			for (std::uint32_t v = 0; v < a_view.shadowVolumeCount; ++v) {
				const auto& volume = a_view.shadowVolumes[v];
				if ((mask & volume.maskBit) || (a_landscape && !volume.affectsLand))
					continue;
				const float dx = a_bound[0] - volume.sphere[0], dy = a_bound[1] - volume.sphere[1], dz = a_bound[2] - volume.sphere[2];
				const float reach = volume.sphere[3] + radius;
				if (dx * dx + dy * dy + dz * dz > reach * reach)
					continue;
				bool inside = true;
				for (std::uint32_t p = 0; p < 12 && inside; ++p) {
					if (!((p < 6 ? volume.masks[0] : volume.masks[1]) & (1u << (p % 6))))
						continue;
					const float* plane = volume.planes[p];
					inside = plane[0] * a_bound[0] + plane[1] * a_bound[1] + plane[2] * a_bound[2] - plane[3] >= -radius;
				}
				if (inside && volume.portalContext && a_view.strict &&
					a_view.strict->rejects(*a_view.strict, volume.portalContext - 1, a_object, a_bound, radius))
					inside = false;
				if (inside)
					mask |= volume.maskBit;
			}
			return mask;
		}

		bool InSunCascades(const CullView& a_view, const float a_bound[4])
		{
			for (std::uint32_t c = 0; c < a_view.cascadeCount; ++c)
				if (Draws::InSunCascade(a_view.cascades[c], a_bound, a_bound[3] + a_view.planeMargin))
					return true;
			return false;
		}

		/** @brief The draw's object word for a view: the index, the sun miss and the local shadow mask. */
		std::uint32_t ObjectWordOf(const CullView& a_view, std::uint32_t a_object, std::uint32_t a_flags, const float a_bound[4])
		{
			std::uint32_t word = a_object & kObjectIndexMask;
			if (a_view.sunTest && (a_flags & kLaneSunTest) && !InSunCascades(a_view, a_bound))
				word |= kObjectSunMiss;
			if (a_view.shadowVolumeCount)
				word |= (LocalShadowMask(a_view, a_bound, (a_flags & kLaneLandscapeLights) != 0, a_object) & 0xFu) << kObjectLocalShadowShift;
			return word;
		}

		std::uint32_t RootWordOf(const CullFrame& a_frame, std::uint32_t a_root)
		{
			return a_root < a_frame.rootWords.size() ? a_frame.rootWords[a_root] : 0u;
		}

		/** @brief Only a positive radius grows. The test culls a zero radius, and a negative one drops the lane before it. */
		float PortalRadius(float a_radius, float a_margin)
		{
			return a_radius > 0.0f ? a_radius + a_margin : a_radius;
		}

		/** @brief Stamps a main-camera lane and returns the fade drop: the root's OnVisible verdict if it ran, else the fade-out distance test. */
		bool StampFrustum(const CullFrame& a_frame, std::uint32_t a_object, std::uint32_t a_root, std::uint32_t a_flags, float a_fadeDistance)
		{
			bool fadeHidden = false;
			const std::uint32_t rootWord = a_root != kNoRoot ? RootWordOf(a_frame, a_root) : 0u;
			const bool serviced = (rootWord & kRootServiced) != 0;
			if (serviced)
				fadeHidden = (rootWord & kRootDrawn) == 0;
			const auto& eye = a_frame.fadeEye;
			if (!serviced && (a_flags & kLaneFadeTest) && a_fadeDistance != 0.0f && eye[3] != 0.0f && a_object < a_frame.fadeNode.size()) {
				const std::uint32_t previous = frustumStamps.Load(a_object);
				const bool wasInView = (previous & kStampMask) == a_frame.previousStamp;
				const bool wasHidden = wasInView && (previous & kStampFadeHidden);
				const auto& node = a_frame.fadeNode[a_object];
				const float dx = node[0] - eye[0], dy = node[1] - eye[1], dz = node[2] - eye[2];
				const float distance = std::sqrt(dx * dx + dy * dy + dz * dz) * (a_fadeDistance > 0.0f ? eye[3] : 1.0f);
				fadeHidden = distance > std::abs(a_fadeDistance) && (!wasInView || wasHidden);
			}
			frustumStamps.Store(a_object, a_frame.stamp | (fadeHidden ? kStampFadeHidden : 0u));
			return fadeHidden;
		}

		/** @brief BSTreeNode::OnVisible's height test. */
		bool AboveTreeHeight(const CullFrame& a_frame, std::uint32_t a_object)
		{
			return a_object < a_frame.fadeNode.size() && a_frame.fadeNode[a_object][2] - a_frame.treeHeight[0] > a_frame.treeHeight[1];
		}

		/**
		 * @brief The sequences a LOD skin draws at its root's level, as a draw mask. In a main view, a root crossing levels also draws the
		 * cross-fade copy. False when the level draws nothing.
		 */
		bool LodMask(const CullFrame& a_frame, std::uint32_t a_ranges, std::uint32_t a_root, bool a_mainFamily, std::uint32_t& a_mask)
		{
			a_mask = kDrawAllSequences;
			if (!(a_ranges & kRangeLod))
				return true;
			const std::uint32_t rootWord = a_root != kNoRoot ? RootWordOf(a_frame, a_root) : 0u;
			// Without LOD state it draws the last level, the whole mesh.
			const std::uint32_t level = rootWord & kRootListed ? (rootWord >> kRootLodShift) & 3u : 3u;
			const bool draws = (a_ranges & ((1u << level) - 1u)) != 0;
			const bool copies = a_mainFamily && (rootWord & kRootLodCopy) && level < 3 && ((a_ranges >> level) & 1u);
			const std::uint32_t copy = !copies ? 0u : level == 0 ? 1u :
			                                                       1u << (2 + level);
			a_mask = (draws ? 1u << (level - 1) : 0u) | copy | (copy << 16);
			return a_mask != 0;
		}

		struct Lane
		{
			std::uint32_t object = 0, flags = 0, root = kNoRoot;
			float fadeDistance = 0.0f;
			float bound[4]{};
		};

		bool ShadowDropped(const CullView& a_view, const CullFrame& a_frame, const Lane& a_lane)
		{
			// As BuildDrawsCS does.
			if (((a_lane.flags & kLaneSunCasterExclusionMask) >> kLaneSunCasterExclusionShift) & a_view.excludedFeatureBits)
				return true;
			if ((a_view.cullFlags & Draws::kCullSunEntry) && a_view.sunEntryCount && a_lane.object < a_frame.sunEntry.size()) {
				const auto& entry = a_frame.sunEntry[a_lane.object];
				const float grown[4]{ entry[0], entry[1], entry[2], entry[3] + a_view.planeMargin };
				if (Draws::OutsideSunEntryProcesses(std::span(a_view.sunEntry, a_view.sunEntryCount), grown))
					return true;
			}
			// A negative radius is unknown.
			if ((a_view.cullFlags & Draws::kCullMinRadius) && a_lane.bound[3] >= 0.0f && a_lane.bound[3] <= kOcclusionMinRadius)
				return true;
			if (a_lane.root == kNoRoot)
				return false;
			const std::uint32_t rootWord = RootWordOf(a_frame, a_lane.root);
			return (a_view.cullFlags & Draws::kCullFadeOnVisible) ? (rootWord & kRootFadedOutOfOcclusion) != 0 : (rootWord & kRootFading) != 0;
		}

		/**
		 * @brief A main-camera lane, stamped for kAccumulated. Main uses the stamp and the height test, water the frustum alone, and the other
		 * lists also drop a root whose OnVisible stopped.
		 */
		bool MainCameraKept(const CullView& a_view, const CullFrame& a_frame, const Lane& a_lane, bool a_inFrustum, bool a_portalRejected)
		{
			const bool portalPassed = a_inFrustum && !a_portalRejected;
			bool fadeHidden = false;
			if (portalPassed && a_frame.reportsVisibility && !a_view.noStamp)
				fadeHidden = StampFrustum(a_frame, a_lane.object, a_lane.root, a_lane.flags, a_lane.fadeDistance);
			if (a_lane.flags & kLaneCullOnly)
				return false;
			if (a_view.type == ViewType::Main) {
				if (portalPassed && (a_lane.flags & kLaneHeightTest))
					fadeHidden = fadeHidden || AboveTreeHeight(a_frame, a_lane.object);
				return portalPassed && !fadeHidden;
			}
			if (!a_inFrustum)
				return false;
			const bool rooted = a_view.type == ViewType::Decal || a_view.type == ViewType::Forward || a_view.type == ViewType::Refraction;
			if (rooted && a_lane.root != kNoRoot) {
				const std::uint32_t rootWord = RootWordOf(a_frame, a_lane.root);
				if ((rootWord & kRootServiced) && !(rootWord & kRootDrawn))
					return false;
			}
			const auto& fadeRows = a_frame.fadeNode;  // lifetime-ok: the frame's copied rows, no engine pointer
			return a_view.type != ViewType::Decal || a_lane.object >= fadeRows.size() ||
			       DecalLodFade(a_frame.lodFade, a_frame.decalFade, fadeRows[a_lane.object].data(), a_lane.bound) > 0.0f;
		}

		/** @brief Any other view's lane. */
		bool ViewKept(const CullView& a_view, const CullFrame& a_frame, const Lane& a_lane, bool a_inView)
		{
			if (a_lane.flags & kLaneCullOnly)
				return false;
			if (ShadowFamily(a_view.type) && ShadowDropped(a_view, a_frame, a_lane))
				return false;
			if (!a_view.frustumCull)
				return true;
			if (!a_inView)
				return false;
			if (a_view.strictContext && a_view.strict && a_lane.bound[3] >= 0.0f &&
				a_view.strict->rejects(*a_view.strict, a_view.strictContext - 1, a_lane.object, a_lane.bound, a_lane.bound[3] + a_view.planeMargin))
				return false;
			return true;
		}

		/** @brief Portal tests for the main camera's lanes, grouped by their root's program with a counting sort. */
		void PortalPass(const CullFrame& a_frame, const ViewBatch& a_batch, const Spheres& a_spheres, const std::uint8_t* a_pass, std::uint32_t a_count, float a_margin,
			std::uint8_t* a_rejected)
		{
			std::memset(a_rejected, 0, a_count);
			const std::uint32_t programs = a_frame.programs.size() > 32 ? a_frame.programs[28] : 0u;  // the header's program count, word 112 / 4
			if (!programs)
				return;
			thread_local std::vector<std::uint32_t> firsts;
			thread_local std::vector<std::uint16_t> lanes;
			thread_local std::vector<std::uint32_t> programOf;
			firsts.assign(std::size_t(programs) + 2, 0u);
			programOf.resize(a_count);
			for (std::uint32_t i = 0; i < a_count; ++i) {
				// Past every program without a root, or for a root that only the frustum tests.
				std::uint32_t program = ~0u;
				if (const std::uint32_t root = a_batch.fadeRoot[i]; a_pass[i] && root && root <= a_frame.rootPrograms.size())
					program = a_frame.rootPrograms[root - 1];
				programOf[i] = program;
				if (program < programs)
					++firsts[std::size_t(program) + 2];
			}
			for (std::size_t p = 2; p < firsts.size(); ++p)
				firsts[p] += firsts[p - 1];
			lanes.resize(firsts.back());
			for (std::uint32_t i = 0; i < a_count; ++i)
				if (programOf[i] < programs)
					lanes[firsts[std::size_t(programOf[i]) + 1]++] = static_cast<std::uint16_t>(i);
			thread_local std::vector<float> radii;
			radii.resize(a_count);
			for (std::uint32_t i = 0; i < a_count; ++i)
				radii[i] = PortalRadius(a_spheres.r[i], a_margin);
			// firsts[p] is now program p's first lane and firsts[p + 1] its end.
			for (std::uint32_t p = 0; p < programs; ++p)
				if (const std::uint32_t first = firsts[p], end = firsts[std::size_t(p) + 1]; end > first)
					a_frame.portalTestBatch(a_frame.programs, p, a_spheres.x, a_spheres.y, a_spheres.z, radii.data(), lanes.data() + first, end - first, a_rejected);
		}

		Spheres SpheresOf(const ViewBatch& a_batch, std::uint32_t a_parity)
		{
			const auto& live = a_batch.liveSpheres[a_parity & 1u];
			return { live.cx, live.cy, live.cz, live.r };
		}

		Lane LaneOf(const ViewBatch& a_batch, const Spheres& a_spheres, std::uint32_t a_i)
		{
			Lane lane;
			lane.object = a_batch.object[a_i] & kObjectIndexMask;
			lane.flags = a_batch.flags[a_i];
			lane.root = a_batch.fadeRoot[a_i] ? a_batch.fadeRoot[a_i] - 1 : kNoRoot;
			lane.fadeDistance = a_batch.fadeDistance[a_i];
			lane.bound[0] = a_spheres.x[a_i];
			lane.bound[1] = a_spheres.y[a_i];
			lane.bound[2] = a_spheres.z[a_i];
			lane.bound[3] = a_spheres.r[a_i];
			return lane;
		}
	}

	namespace Simd
	{
		Level Supported()
		{
			static const Level level = [] {
				const Level detected = org::cpu::Supported();
				// A test can ask for less than the CPU has.
				const auto asked = ::Switches::Value("CS_SIMD_LEVEL");
				const Level most = asked == "sse" ? Level::Sse : asked == "avx" ? Level::Avx :
				                                             asked == "avx2"    ? Level::Avx2 :
				                                                                  Level::Avx512;
				const Level used = std::min(detected, most);
				logger::info("[DCLF] CPU pipeline: the cull's widest kernels: {} (the CPU has {})", NameOf(used), NameOf(detected));
				return used;
			}();
			return level;
		}
	}

	namespace
	{
		/** @brief Runs the frustum or paraboloid test into a_pass. */
		void PassOf(const ViewBatch& a_batch, const Spheres& a_spheres, std::uint32_t a_count, const CullView& a_view, std::uint8_t* a_pass)
		{
			bool deadFolded = false;
			if (a_view.frustumCull && !(a_view.cullFlags & Draws::kCullParabolic)) {
				const PlaneSet planes = PlanesOf(a_view);
				if (const auto wide = WideFrustum()) {
					wide(a_spheres.simd, a_count, reinterpret_cast<const float (*)[4]>(planes.planes.data()), planes.count, a_batch.dead, a_pass);
					deadFolded = true;
				} else {
					org::cpu::FrustumSse(a_spheres.simd, a_count, reinterpret_cast<const float (*)[4]>(planes.planes.data()), planes.count, a_pass);
				}
			} else if (a_view.frustumCull) {
				if (const auto wide = WideParabolic()) {
					wide(a_spheres.simd, a_count, a_view.planes[0].data(), a_view.planes[1].data(), ParabolicFlagsOf(a_view), a_batch.dead, a_pass);
					deadFolded = true;
				} else {
					ParabolicSse(a_spheres, a_count, a_view.planes[0], a_view.planes[1], ParabolicFlagsOf(a_view), a_pass);
				}
			}
			// A lane gone from this set.
			if (a_batch.dead && !deadFolded)
				for (std::uint32_t i = 0; i < a_count; ++i)
					if ((a_batch.dead[i >> 6] >> (i & 63)) & 1u)
						a_pass[i] = 0;
		}

		/** @brief Calls a_test(i) for each lane a_pass keeps. */
		template <class Test>
		void ForEachPassed(const std::uint8_t* a_pass, std::uint32_t a_count, Test&& a_test)
		{
			std::uint32_t base = 0;
			for (; base + 16 <= a_count; base += 16) {
				const __m128i bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a_pass + base));
				for (auto bits = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpgt_epi8(bytes, _mm_setzero_si128()))); bits; bits &= bits - 1)
					a_test(base + static_cast<std::uint32_t>(std::countr_zero(bits)));
			}
			for (; base < a_count; ++base)
				if (a_pass[base])
					a_test(base);
		}
	}

	CulledBatch& CullBatch(const ViewBatch& a_batch, std::uint32_t a_parity, const CullView& a_view, const CullFrame& a_frame, CullArena& a_arena)
	{
		auto& out = *new (a_arena.Make<CulledBatch>(1)) CulledBatch{};
		out.batch = &a_batch;
		const std::uint32_t count = a_batch.count;
		auto* lanes = a_arena.Make<std::uint16_t>(std::max(count, 1u));
		auto* words = a_arena.Make<std::uint32_t>(std::max(count, 1u));
		auto* masks = a_arena.Make<std::uint32_t>(std::max(count, 1u));
		thread_local std::vector<std::uint8_t> pass;
		pass.assign(count, 1u);
		const Spheres spheres = SpheresOf(a_batch, a_parity);
		PassOf(a_batch, spheres, count, a_view, pass.data());
		const bool mainCamera = MainCamera(a_view.type) && !a_view.focusMark;
		const bool mainFamily = mainCamera || IsViewSetType(a_view.type);
		thread_local std::vector<std::uint8_t> portalRejected;
		const bool portalBatch = mainCamera && a_frame.portalTestBatch;
		if (portalBatch) {
			portalRejected.resize(count);
			PortalPass(a_frame, a_batch, spheres, pass.data(), count, a_view.planeMargin, portalRejected.data());
		}
		std::uint32_t kept = 0;
		DCLF_ZONE("CS.DCLF.Cpu.CullLanes");
		const auto test = [&](std::uint32_t i) {
			const Lane lane = LaneOf(a_batch, spheres, i);
			if ((lane.flags & kLaneMapHidden) && (a_view.cullFlags & Draws::kCullMapHides))
				return;
			if (a_view.focusRoot != 0 && lane.root != a_view.focusRoot - 1)
				return;
			// A focus-only caster, such as a hidden actor part, is drawn by focus shadow views alone.
			if ((a_view.focusRoot == 0 || a_view.focusMark) && (lane.flags & kLaneFocusOnly))
				return;
			// A row its ticket hides (kHiddenBoundRadius).
			if (lane.bound[3] < 0.0f && !(a_view.focusMark && a_frame.spheresUnknown))
				return;
			const bool keep = mainCamera ? MainCameraKept(a_view, a_frame, lane, pass[i] != 0, portalBatch && portalRejected[i]) :
			                               ViewKept(a_view, a_frame, lane, pass[i] != 0);
			if (!keep)
				return;
			std::uint32_t mask = kDrawAllSequences;
			if (!LodMask(a_frame, a_batch.ranges[i], lane.root, mainFamily, mask))
				return;
			lanes[kept] = static_cast<std::uint16_t>(i);
			words[kept] = ObjectWordOf(a_view, lane.object, lane.flags, lane.bound);
			masks[kept] = mask;
			++kept;
		};
		// No view keeps or stamps a lane outside the frustum. Shadow views pass only a few in a hundred.
		ForEachPassed(pass.data(), count, test);
		out.count = kept;
		out.lanes = lanes;
		out.objectWords = words;
		out.drawMasks = masks;
		return out;
	}

	bool LastStamps(const CullView& a_view, const CullFrame& a_frame)
	{
		return MainCamera(a_view.type) && !a_view.focusMark && !a_view.noStamp && a_frame.reportsVisibility &&
		       a_frame.pendingStamps.fetch_sub(1, std::memory_order_acq_rel) == 1;
	}

	CulledBatch& ColourObjectWords(const CulledBatch& a_depth, const CullView& a_colour, const CullFrame& a_frame, CullArena& a_arena)
	{
		auto& out = *new (a_arena.Make<CulledBatch>(1)) CulledBatch(a_depth);
		auto* words = a_arena.Make<std::uint32_t>(std::max(a_depth.count, 1u));
		const auto& batch = *a_depth.batch;
		const Spheres spheres = SpheresOf(batch, static_cast<std::uint32_t>(LiveParity(a_frame.frameValuesSeq)));
		for (std::uint32_t k = 0; k < a_depth.count; ++k) {
			const Lane lane = LaneOf(batch, spheres, a_depth.lanes[k]);
			words[k] = ObjectWordOf(a_colour, lane.object, lane.flags, lane.bound);
		}
		out.objectWords = words;
		out.runs = nullptr;
		return out;
	}

	namespace
	{
		/**
		 * @brief Moves a view's planes out by its margin, as if every radius grew by it. A paraboloid's plane moves only for the back
		 * hemisphere, since moving the front one would reject a zero radius on the plane.
		 */
		void ApplyPlaneMargin(CullView& a_view)
		{
			if (a_view.cullFlags & Draws::kCullParabolic) {
				a_view.planes[0][3] += a_view.planeMargin;
				if (a_view.cullFlags & Draws::kCullParabolicBack)
					a_view.planes[1][3] += a_view.planeMargin;
				return;
			}
			for (std::size_t p = 0; p < 6; ++p) {
				a_view.planes[p][3] -= a_view.planeMargin;
				a_view.clipPlanes[p][3] -= a_view.planeMargin;
			}
		}
	}

	CullView CullViewOfLatch(ViewType a_type, std::uint32_t a_viewIndex, const Draws::BuildDrawsLatch& a_latch)
	{
		CullView view;
		view.type = a_type;
		view.viewIndex = a_viewIndex;
		double folded[16];
		Draws::FoldCullEye(a_latch.viewProj, a_latch.cullEye, folded);
		for (std::size_t i = 0; i < 16; ++i)
			view.viewProj[i] = static_cast<float>(folded[i]);
		for (std::size_t p = 0; p < 6; ++p)
			std::copy(std::begin(a_latch.cullPlanes[p]), std::end(a_latch.cullPlanes[p]), view.planes[p].begin());
		view.planeMask = a_latch.cullPlaneMask;
		view.cullFlags = a_latch.cullFlags;
		view.focusRoot = a_latch.focusRoot;
		// Cull mode 0 means no view-projection this frame.
		view.frustumCull = (a_latch.cullFlags & 0xFu) != 0;
		float clipPlanes[6][4];
		org::cpu::PlanesFromViewProj(folded, clipPlanes);
		for (std::size_t p = 0; p < 6; ++p)
			std::copy(std::begin(clipPlanes[p]), std::end(clipPlanes[p]), view.clipPlanes[p].begin());
		view.planeMargin = a_latch.cullEye[3];
		ApplyPlaneMargin(view);
		view.excludedFeatureBits = a_latch.viewExcludedFeatureBits;
		view.strictContext = a_latch.strictGatesIndex ? a_latch.strictContext : 0u;
		view.sunTest = (a_latch.sunState & Draws::kSunTestOn) != 0;
		return view;
	}

	CullView ColourCullView(ViewType a_type, const Draws::BuildDrawsLatch& a_colourLatch, std::span<const Draws::GpuCascade> a_cascades,
		std::span<const Draws::GpuShadowVolume> a_volumes)
	{
		CullView view = CullViewOfLatch(a_type, 0, a_colourLatch);
		view.cascades = a_cascades.data();
		view.cascadeCount = static_cast<std::uint32_t>(a_cascades.size());
		if (a_colourLatch.localShadowOffset) {
			view.shadowVolumes = a_volumes.data();
			view.shadowVolumeCount = static_cast<std::uint32_t>(a_volumes.size());
		}
		return view;
	}

	CullView ShadowCullView(ViewType a_type, std::uint32_t a_slot, const Draws::BuildDrawsLatch& a_latch, std::span<const Draws::SunEntryProcess> a_sunEntry)
	{
		CullView view = CullViewOfLatch(a_type, a_slot, a_latch);
		if (a_latch.cullFlags & Draws::kCullSunEntry) {
			view.sunEntry = a_sunEntry.data();
			view.sunEntryCount = static_cast<std::uint32_t>(a_sunEntry.size());
		}
		return view;
	}
}
