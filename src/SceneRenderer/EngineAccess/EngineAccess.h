#pragma once

// Raw access to engine state that CommonLib does not declare. Every address is an Offset of Address Library ids.

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <memory>

#include "Snapshot/EngineReads.h"
#include "Utils/Clocks.h"
#include "Utils/Runtime.h"

namespace SceneRenderer::Engine
{
	/** @brief The game versions DCLF's addresses are checked against (Util::Runtime). Any other gets no address at all. */
	using Runtime = Util::Runtime::Game;

	inline Runtime Running() { return Util::Runtime::Running(); }

	/** @brief `at` is bytes into the function. It rejects ids from 2^20 and places from 0x4000 on, which catches a module offset pair in an id's place. */
	struct Id
	{
		std::uint64_t id = 0;
		std::uint32_t at = 0;

		constexpr Id() = default;
		consteval Id(std::uint64_t a_id, std::uint32_t a_at = 0) :
			id(a_id), at(a_at)
		{
			if (a_id >= (1u << 20) || a_at >= 0x4000)
				throw "Engine::Id: not an Address Library id and a place inside its function";
		}
	};

	namespace detail
	{
		/** @brief Looked up once, because CommonLib's lookup is a binary search and some offsets are read per object. */
		inline std::uintptr_t Resolve(std::uint64_t a_id)
		{
			constexpr std::uint64_t kCached = 1u << 20;  // above every id SE (847307) and AE 1.7.104 (565758) have
			static const auto cache = std::make_unique<std::atomic<std::uint32_t>[]>(kCached);
			if (a_id >= kCached)
				return REL::ID(a_id).offset();
			auto& slot = cache[a_id];
			std::uint32_t offset = slot.load(std::memory_order_relaxed);
			if (!offset) {
				offset = static_cast<std::uint32_t>(REL::ID(a_id).offset());
				slot.store(offset, std::memory_order_relaxed);
			}
			return offset;
		}

		/** @brief Stops the game: code uses an address that this runtime lacks. Out of line, so the conversion stays small. */
		[[noreturn]] void UnknownOffset(std::uint64_t a_ae, std::uint64_t a_se);
	}

	/**
	 * @brief An engine address on each supported runtime. An empty id means not found there, and whatever uses it must not install: ask
	 * Known() or Get() first. The conversion ends the game, since a read at offset 0 would take the module's header for data.
	 */
	struct Offset
	{
		Id ae{};    // AE 1.6.1170 and the GOG build 1.6.1179 (same code), and 1.7.104 unless ae17 is given
		Id se{};    // SE 1.5.97
		Id ae17{};  // AE 1.7.104, where it differs from ae

		[[nodiscard]] std::uintptr_t Get() const
		{
			const Id* id = nullptr;
			switch (Running()) {
			case Runtime::Se1597:
				id = &se;
				break;
			case Runtime::Ae1170:
			case Runtime::AeGog1179:
				id = &ae;
				break;
			case Runtime::Ae17104:
				id = ae17.id ? &ae17 : &ae;
				break;
			default:
				return 0;
			}
			return id->id ? detail::Resolve(id->id) + id->at : 0;
		}
		[[nodiscard]] bool Known() const { return Get() != 0; }
		operator std::uintptr_t() const
		{
			const auto offset = Get();
			if (!offset) [[unlikely]]
				detail::UnknownOffset(ae.id, se.id);
			return offset;
		}
	};

	template <class T>
	T& Global(std::uintptr_t a_offset)
	{
		return *reinterpret_cast<T*>(REL::Module::get().base() + a_offset);
	}

	template <class T>
	T& At(const void* a_base, std::size_t a_offset)
	{
		return *reinterpret_cast<T*>(const_cast<std::byte*>(static_cast<const std::byte*>(a_base)) + a_offset);
	}

	inline std::int64_t Now()
	{
		return Util::ClockTicks();
	}

	/**
	 * @brief The engine's "no fade node", a parentless BSFadeNode (AE 414561) alive for the whole process, which readers treat as null. Every
	 * shader property's fadeNode starts at it. Terrain, object LOD and non-fade-root references keep it.
	 */
	inline constexpr Offset kEmptyFadeNode{ { 414561 }, { 527632 } };  // NiPointer<BSFadeNode>
	inline const void* EmptyFadeNode()
	{
		return Global<const void*>(kEmptyFadeNode);
	}

	// AE numbers in the comments are Address Library ids too.
	namespace Address
	{
		inline constexpr Offset kMainAccumulator{ { 415009 }, { 528064 } };         // BSShaderAccumulator*: the main camera's (render mode 0)
		inline constexpr Offset kSceneListCount{ { 415016 }, { 528071 } };          // std::uint32_t: the scene lists
		inline constexpr Offset kListProcesses{ { 415022 }, { 528077 } };           // BSGeometryListCullingProcess**: one per scene list
		inline constexpr Offset kWorldSceneGraph{ { 415032 }, { 528087 } };         // the world scene graph; its camera at +0x128
		inline constexpr Offset kSunOff{ { 415040 }, { 528095 } };                  // bool: the sun does not draw (no full-frustum cull, no cascades)
		inline constexpr Offset kFadeTypeDivisors{ { 390867 }, { 513143 } };        // float per LOD type (+0x153 & 0xF): the LOD factor's divisor
		inline constexpr Offset kFadeLodUpdates{ { 390865 }, { 513141 } };          // byte: the fade LOD updates are on
		inline constexpr Offset kFadesOn{ { 390866 }, { 513142 } };                 // byte: BSFadeNode::OnVisible updates fades
		inline constexpr Offset kFadeOutThreshold{ { 390880 }, { 513156 } };        // float: a faded-in node fades out below this fade value
		inline constexpr Offset kFadeDistanceMult{ { 390884 }, { 513160 } };        // float: multiplies the node's near and far distances
		inline constexpr Offset kFadeSpecialA{ { 414551 }, { 527623 } };            // float: with kFadeSpecialB, OnVisible's LOD-type-6 branch (the metric override)
		inline constexpr Offset kFadeSpecialB{ { 186426 }, { 228611 } };            // float: -1.0, a constant (also the float tree LOD refills pack)
		inline constexpr Offset kFadeDefaultScale{ { 470010 }, { 232846 } };        // float: the fade scale when the type's divisor is not positive
		inline constexpr Offset kMetricScale{ { 252903 }, { 302862 } };             // float: the fade metric scale
		inline constexpr Offset kScreenDoorFades{ { 391102 }, { 513330 } };         // byte: screen-door fades are on
		inline constexpr Offset kNoSunShadowDir{ { 390962 }, { 513222 } };          // byte: GetRenderPasses gives no pass ShadowDir
		inline constexpr Offset kTreeRtti{ { 414565 }, { 527636 } };                // NiRTTI of BSTreeNode
		inline constexpr Offset kTreeOnVisible{ { 105604 }, { 98953 } };            // BSTreeNode::OnVisible (the height test, BSLeafAnimNode's, the LOD fix-up)
		inline constexpr Offset kFadeUpdate{ { 105486 }, { 98849 } };               // (node, fadeAmount, camera): BSFadeNode's fade state machine
		inline constexpr Offset kLodLevelUpdate{ { 105487 }, { 98850 } };           // (node, float distance): the leaf and tree LOD transition (+0x152)
		inline constexpr Offset kShadowSceneNode{ { 390951 }, { 513211 } };         // ShadowSceneNode*: the main one (BSShaderManager::State's first; its +0x304 the wind magnitude)
		inline constexpr Offset kFocusTargetCount{ { 414625 }, { 527703 } };        // the focus targets' count
		inline constexpr Offset kFocusTargets{ { 414623 }, { 527701 } };            // the focus targets, 16 bytes each ({float distance; NiAVObject* node})
		inline constexpr Offset kFocusShadows{ { 390932 }, { 513201 } };            // byte: the focus shadows setting
		inline constexpr Offset kShadowLightCount{ { 415036 }, { 528091 } };        // std::uint32_t: gLastFrameEnabledShadowCasterLightsCount2
		inline constexpr Offset kShadowInsideMask{ { 415038 }, { 528093 } };        // std::uint32_t: the shadow lights whose sphere holds the camera
		inline constexpr Offset kLightingShader{ { 415094 }, { 528150 } };          // BSLightingShader*: the instance its constructor writes
		inline constexpr Offset kImageSpaceManager{ { 414660 }, { 527731 } };       // ImageSpaceManager*; the HDR multiplier at +0xe0
		inline constexpr Offset kHighDetailRange{ { 390958 }, { 513218 } };         // float[4]: the loaded grid's centre and half extents (AE 105650)
		inline constexpr Offset kHighDetailMargin{ { 470029 }, { 249190 } };        // float: taken off the high detail range's z and w (15)
		inline constexpr Offset kProjectedTiling{ { 391644 }, { 513700 } };         // float: ProjectedUV's first tiling (AE 107327)
		inline constexpr Offset kProjectedTiling2{ { 391647 }, { 513702 } };        // float: its second tiling
		inline constexpr Offset kProjectedNormals{ { 391635 }, { 513694 } };        // byte: the projected-normals switch
		inline constexpr Offset kMaterialRelease{ { 107720 }, { 100935 } };         // (manager, material): a material reference dropped
		inline constexpr Offset kMaterialManager{ { 403555 }, { 517047 } };         // the material database
		inline constexpr Offset kMaterialDatabaseLock{ { 415284 }, { 528338 } };    // BSSpinLock: held by the database's take and release
		inline constexpr Offset kFloatControllerTargets{ { 415317 }, { 528371 } };  // std::uint32_t per type: the float controller's material float index
		inline constexpr Offset kColorControllerTargets{ { 415344 }, { 528398 } };  // std::uint32_t per type: the colour controller's material byte offset
		inline constexpr Offset kStagesReset{ { 69510 }, { 68163 } };               // Main::Update's first call's function (its only caller)
		inline constexpr Offset kUpdateSkinInstance{ { 77461 }, { 75655 } };        // (skin, world): a skin instance's palette update
		inline constexpr Offset kFrameCounter{ { 411489 }, { 525008 } };            // std::uint32_t gFrameCounter: Renderer::End (AE 77246 + 0xbb) increments it
		inline constexpr Offset kParabolaSide{ { 391880 }, { 513819 } };            // float: ParabolaParam.y
		inline constexpr Offset kDepthBiasEnabled{ { 390939 }, { 513197 } };        // byte: ToggleDepthBias (read by AE 106586)
	}

	/** @brief The particle shader's ScaleAdjust.xy (SetupTechnique, AE 108346): the screen's shape over a BSShaderManager::State scale. Game side. */
	inline std::array<float, 2> ParticleScaleAdjust()
	{
		CS_ENGINE_READ_MARK(ShaderManagerState);
		constexpr Offset kScreenWidth{ { 411453 }, { 524972 } }, kScreenHeight{ { 411454 }, { 524973 } };  // the render target manager's
		constexpr Offset kParticleScale{ { 391777 }, { 513786 } };
		const auto width = Global<std::uint32_t>(kScreenWidth), height = Global<std::uint32_t>(kScreenHeight);
		const auto scale = Global<float>(kParticleScale);
		return { 1.0f / scale, height ? (static_cast<float>(width) / static_cast<float>(height)) / scale : 0.0f };
	}

	/** @brief The thread's allocation context id, set as the engine does so its memory accounting takes these as its own. */
	class ScopedMemoryContext
	{
	public:
		explicit ScopedMemoryContext(std::uint32_t a_context) :
			saved(std::exchange(RE::GetStaticTLSData()->taskFlag, a_context))
		{}
		~ScopedMemoryContext() { RE::GetStaticTLSData()->taskFlag = saved; }
		ScopedMemoryContext(const ScopedMemoryContext&) = delete;
		ScopedMemoryContext& operator=(const ScopedMemoryContext&) = delete;

	private:
		std::uint32_t saved;
	};

	constexpr std::size_t kObjectFlags = 0xF4;
	constexpr std::uint32_t kFlagHidden = 1u << 0;        // kHidden (app-culled)
	constexpr std::uint32_t kFlagFadedIn = 1u << 14;      // a fade node's: its fade's target is in
	constexpr std::uint32_t kFlagFadeSettled = 1u << 15;  // a fade node's: its fade no longer changes
	constexpr std::uint32_t kFlagAccumulated = 1u << 26;  // kAccumulated: passed the last cull that reached it

	/** @brief Any thread. Atomic, because engine threads store other bits of the same dword. a_node must be alive. */
	inline std::uint32_t FlagsOf(const void* a_node)
	{
		return std::atomic_ref<std::uint32_t>(At<std::uint32_t>(a_node, kObjectFlags)).load(std::memory_order_relaxed);
	}
	inline bool IsHidden(const void* a_node) { return (FlagsOf(a_node) & kFlagHidden) != 0; }

	// BSStripPSysData's members by offset: CommonLib's class leaves out its base's members in a build that also targets VR.
	constexpr std::size_t kStripDataStrips = 0xA8;     // StripData*: one per particle
	constexpr std::size_t kStripDataMaxPoints = 0xBC;  // std::uint16_t: the most points a strip holds

	/** @brief By class, because a plugin may replace a class's vtable slots. */
	inline bool IsTreeNode(const RE::NiAVObject& a_node)
	{
		return a_node.GetRTTI() == reinterpret_cast<const RE::NiRTTI*>(REL::Module::get().base() + Address::kTreeRtti);
	}

	/** @brief +0x180, or null for a node of another class. */
	inline const RE::NiAVObject* TreeLodSwitch(const RE::NiAVObject& a_node)
	{
		if (!IsTreeNode(a_node))
			return nullptr;
		return At<const RE::NiAVObject*>(&a_node, 0x180);
	}

	/** @brief Its child 3 and the cells' parent, or null. The tree must be held. */
	inline RE::NiAVObject* ObjectRoot(const RE::NiNode& a_sceneNode)
	{
		const auto& children = a_sceneNode.GetChildren();
		return children.free_idx() > 3 ? children[3].get() : nullptr;
	}

	/** @brief The interior cell, else every grid cell, empty slots passed as null. */
	template <class Visit>
	void ForEachLoadedCell(const RE::TES& a_tes, Visit&& a_visit)
	{
		if (a_tes.interiorCell) {
			a_visit(a_tes.interiorCell);
		} else if (const auto* grid = a_tes.gridCells) {
			const std::uint32_t count = grid->length * grid->length;
			for (std::uint32_t i = 0; i < count; ++i)
				a_visit(grid->cells[i]);
		}
	}

	/** @brief The exact class. */
	inline bool RttiIs(const void* a_object, const char* a_name)
	{
		const auto* rtti = static_cast<const RE::NiObject*>(a_object)->GetRTTI();
		return rtti && rtti->name && std::strcmp(rtti->name, a_name) == 0;
	}

	/** @brief The exact class. */
	inline bool VtableIs(const void* a_object, std::uintptr_t a_vtable)
	{
		return a_object && *static_cast<const std::uintptr_t*>(a_object) == a_vtable;
	}

	/** @brief BSLightingShaderMaterial and its 13 subclasses, in a fixed order. */
	inline const std::array<REL::VariantID, 14>& LightingMaterialVtables()
	{
		static const std::array<REL::VariantID, 14> vtables{ RE::VTABLE_BSLightingShaderMaterial[0], RE::VTABLE_BSLightingShaderMaterialBase[0],
			RE::VTABLE_BSLightingShaderMaterialEnvmap[0], RE::VTABLE_BSLightingShaderMaterialEye[0], RE::VTABLE_BSLightingShaderMaterialGlowmap[0],
			RE::VTABLE_BSLightingShaderMaterialParallax[0], RE::VTABLE_BSLightingShaderMaterialParallaxOcc[0], RE::VTABLE_BSLightingShaderMaterialFacegen[0],
			RE::VTABLE_BSLightingShaderMaterialFacegenTint[0], RE::VTABLE_BSLightingShaderMaterialHairTint[0], RE::VTABLE_BSLightingShaderMaterialLandscape[0],
			RE::VTABLE_BSLightingShaderMaterialLODLandscape[0], RE::VTABLE_BSLightingShaderMaterialSnow[0], RE::VTABLE_BSLightingShaderMaterialMultiLayerParallax[0] };
		return vtables;
	}

	/** @brief By AE offsets, since CommonLib declares them after NiNode, whose size in a multi-runtime build is VR's. */
	struct SwitchState
	{
		std::uint16_t flags = 0;  // bit 0: the update pass updates only the selected child
		std::int32_t index = -1;
		std::uint32_t revID = 0;
		const std::uint32_t* childRevID = nullptr;
		std::uint16_t childRevCapacity = 0;
	};
	/**
	 * @brief Bounded by capacity, since Gamebryo arrays are indexed by slot. The child is current when childRevID[index] == revID. Otherwise
	 * NiSwitchNode::OnVisible updates it before culling.
	 */
	struct SwitchSelection
	{
		RE::NiAVObject* child = nullptr;
		std::uint16_t index = 0;
		bool current = false;
	};

	inline SwitchState ReadSwitch(const RE::NiSwitchNode& a_switch)
	{
		const auto* base = reinterpret_cast<const std::byte*>(&a_switch);
		SwitchState state;
		state.flags = *reinterpret_cast<const std::uint16_t*>(base + 0x128);
		state.index = *reinterpret_cast<const std::int32_t*>(base + 0x12C);
		state.revID = *reinterpret_cast<const std::uint32_t*>(base + 0x134);
		// childRevID is an NiTPrimitiveArray at +0x138, data at +0x8 and capacity at +0x10.
		state.childRevID = *reinterpret_cast<const std::uint32_t* const*>(base + 0x140);
		state.childRevCapacity = *reinterpret_cast<const std::uint16_t*>(base + 0x148);
		return state;
	}

	inline SwitchSelection SelectionOf(const RE::NiSwitchNode& a_switch, const SwitchState& a_state)
	{
		const auto& children = a_switch.GetChildren();
		if (a_state.index < 0 || static_cast<std::uint32_t>(a_state.index) >= children.capacity() || !a_state.childRevID ||
			static_cast<std::uint32_t>(a_state.index) >= a_state.childRevCapacity)
			return {};
		const auto index = static_cast<std::uint16_t>(a_state.index);
		return { children[index].get(), index, a_state.childRevID[index] == a_state.revID };
	}
}
