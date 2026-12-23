#pragma once

#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/Tripwire.h"

/**
 * @brief Other plugins' draws on the engine's context, in guest mode (DXVK with the render graph) and native mode.
 *
 * The guest context keeps the engine's binds and drops its draws, since the graph draws the frame. Plugins that draw overlays on
 * the engine's context (ImGui menus through imgui_impl_dx11: Open Animation Replacer, PGLite, dMenu, Detection Meter) would draw
 * nothing. A call from code outside CS and the game goes to a DXVK deferred context of the calling thread instead, with handle
 * arguments unwrapped, and stays out of the engine's binds. Each list starts with CS's overlay target bound, and a handle render
 * target (the engine's) is replaced by it, so a plugin that draws on whatever is bound draws on the overlay. The render targets and
 * viewports a plugin asks for are its list's too: the engine may have none bound, or a smaller viewport. In native mode so is all
 * other state it asks for (Reader), so a plugin that saves the state, draws and restores it gets back what it had. Plugins that take the
 * device and context in a hook on device creation get the handles too: guest mode wraps them inside device creation (Hooks.cpp).
 *
 * A thread's list ends at its frame boundary: its present (the render thread, a loading screen's thread) or the game update's end
 * (Snapshot::RegisterUpdateEnd, the main thread). Every present runs each thread's latest list into the cleared overlay, then
 * composites the overlay over the back buffer after the frame copy. A list is run again on each present until its thread's next
 * boundary, so a main-thread menu stays on screen while the render thread renders faster than the game updates. A run list goes
 * at a boundary that recorded no draw, so a closed menu leaves the screen, and any list goes after a second without a boundary.
 *
 * The deferred context also captures a plugin's discard maps of its dynamic buffers, so the data a list draws with is the data the
 * plugin wrote, however late the list runs. In guest mode copies, UpdateSubresource and other maps stay on DXVK's immediate context.
 *
 * Native mode cuts a thread's frame where its draws change between the overlay and the plugin's own textures. A piece that writes the
 * plugin's own resources runs exactly once, also when a newer frame replaced it before a present: first at the next present, oldest
 * first. A replaced piece that only draws on the overlay is dropped, unless it holds maps. The newest frame's pieces run in their own
 * order, and nothing of a frame runs until there is a ring texture to show it in. Copies and updates run at once, or are recorded
 * after such a piece that still waits (OrderedWork). While frames are rendered but not presented, what has to run does so
 * without composing (RunHeldPresent). When no frame is rendered at all, what waits is limited, and a drop is logged.
 *
 * Native mode has no D3D11 device of its own, so other plugins get a side device on native's own device and graphics queue
 * (ForeignDraws/SideDevice.h): DXVK on Vulkan, D3D11On12 on D3D12. Their creates on the engine's device go to it, their context
 * calls go to deferred contexts as in guest mode, and their maps, queries and most copies and updates go to its immediate
 * context. A plugin sees one device all the same: every handle and every object it made answers GetDevice with the engine's
 * device handle (ForeignDraws/SideObjects.h). The two devices share no D3D11 objects: an engine texture a plugin binds as a
 * shader resource or depth, makes a view of or copies from is read through its mirror instead (ForeignDraws/EngineMirrors.h), a
 * copy native makes at the present that runs the list. What a plugin copied from one it reads on the CPU without waiting
 * (ForeignDraws/Readbacks.h). Other engine handles are null there, and a copy or update into one is dropped (PluginGaps.h logs
 * which). At native's present the lists run into the overlay target, which is copied into one of three ring textures with
 * straight alpha. Ring textures stay in the state both devices use them in (GENERAL on Vulkan, common on D3D12), so native reads
 * them as they are. CS's ImGui frame draws the newest finished texture full-screen on its background draw list, so plugins'
 * overlays show a frame or two late. A ring texture is reused only after the GPU finished the frames that read it.
 *
 * A plugin may draw during a menu's display, in a PostDisplay hook (Main Menu Video plays its video there). The engine draws the
 * menus' movies in that order, so those draws belong under the movies displayed after them, not over everything. Inside a UI
 * scope (BeginUiLayers: DrawInterface, native's UI producer) the thread's list is cut where a display starts, and the draws before
 * it become a UI layer. Each layer runs alone into the overlay target at the present and is copied into a texture of its own (a
 * ring like the top overlay's in native mode, one texture in guest mode), which the display draws under its movie
 * (Scaleform's ForeignLayer op). Draws outside a scope and after its last display stay in the top overlay.
 *
 * CS_FOREIGN_DRAWS=0 turns it off (the draws are dropped, as before).
 */
namespace RenderGraph::Engine::Tripwire::ForeignDraws
{
	/**
	 * @brief CS code that calls a context handle's method on another caller's behalf (EngineConstants' detours on the handle's
	 * methods, the device detours of EngineHooks, EngineBuffers and Hooks.cpp) names that caller for the call's duration, so For,
	 * Map and the side device judge the real caller. A detour called by another CS detour keeps the caller that one named. The
	 * calling thread only.
	 */
	struct OuterCaller
	{
		explicit OuterCaller(const void* a_caller) noexcept;
		~OuterCaller();
		OuterCaller(const OuterCaller&) = delete;
		OuterCaller& operator=(const OuterCaller&) = delete;

		const void* previous;
	};

	/** @brief Whether a call from a_caller is another plugin's that ForeignDraws records (guest mode, switch on). Any thread. */
	bool IsForeign(const void* a_caller);

	/**
	 * @brief IsForeign for the caller the innermost OuterCaller names, looked up through other plugins' patches of the method. A detour
	 * that feeds CS's tables from the engine's calls asks it after naming its caller: another plugin's call is its own work, may come
	 * from any thread, and must not reach them. False without an OuterCaller on this thread.
	 */
	bool OuterIsForeign();

	/** @brief The caller to judge a call from a_caller by: the one an OuterCaller names when a_caller is CS's code, else a_caller. */
	const void* JudgedCaller(const void* a_caller);

	/**
	 * @brief The deferred context a context call made from a_caller goes to, or null when the call is the engine's or CS's, outside
	 * guest mode, or with the switch off. a_draws marks a draw or dispatch, which makes the thread's list worth running. Any thread.
	 */
	ID3D11DeviceContext* For(const void* a_caller, bool a_draws, bool a_dispatches = false);

	/**
	 * @brief The deferred context whose binds answer a getter called from a_caller, or null when the engine's binds do. Reading leaves
	 * the thread's list as it is. Guest mode answers only the getters that pass a_inGuest. Any thread.
	 */
	ID3D11DeviceContext* Reader(const void* a_caller, bool a_inGuest = false);

	/**
	* @brief Native mode, the calling thread, before another plugin's call on the side device's immediate context (a copy, update, map
	* or query): the thread's open list runs there first when it holds dispatches and no draws. A plugin's compute (GPU physics, a
	* solver) and the copies that read its results back then run in the order it made them, each list once. A list with draws, or
	* after work of the thread that still waits for a present, runs at the present instead, also once.
	*/
	void RunCompute();

	/**
	 * @brief Native mode: one copy, update, resolve or mip generation of another plugin, for the call's duration. It runs at once on the
	 * side immediate context, after the compute recorded before it (RunCompute). When work the thread recorded into the plugin's own
	 * resources still waits for a present, or the source is an engine texture, whose mirror only a present fills, it is recorded into
	 * the thread's list instead, so the order is the plugin's.
	 *
	 * An update between two draws on the overlay still runs before both: only draws into the plugin's own resources hold it back.
	 */
	class OrderedWork
	{
	public:
		/** @brief Any thread. a_caller is another plugin's code. Without a_source the call only writes a_destination. */
		OrderedWork(const void* a_caller, ID3D11Resource* a_destination, ID3D11Resource* a_source = nullptr);
		~OrderedWork();
		OrderedWork(const OrderedWork&) = delete;
		OrderedWork& operator=(const OrderedWork&) = delete;

		/** @brief The plugin's UpdateSubresource of the destination on context. */
		void Update(UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch, UINT a_depthPitch) const;

		ID3D11DeviceContext* context = nullptr;  // where the call goes; null drops it: it writes an engine resource or copies one that has no mirror
		ID3D11Resource* source;                  // the source to copy from, an engine texture's mirror for its handle

	private:
		ID3D11Resource* destination;
		bool recorded = false;
	};

	/**
	 * @brief A foreign OMSetRenderTargets on a_context: handle render targets become the overlay target. A handle depth view becomes
	 * its mirror's in native mode (EngineMirrors), none in guest mode.
	 */
	void SetRenderTargets(ID3D11DeviceContext* a_context, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth);

	/**
	 * @brief Native mode, a foreign OMSetRenderTargetsAndUnorderedAccessViews on a_context: SetRenderTargets' rules for the targets
	 * and depth, which stay as they are when a_count keeps them. The UAVs are unwrapped already.
	 */
	void SetRenderTargetsAndViews(ID3D11DeviceContext* a_context, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth,
		UINT a_uavStart, UINT a_uavCount, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_initialCounts);

	/**
	 * @brief A foreign OMSetBlendState on a_context. While the overlay is the target, a blend that layers colour but leaves the
	 * target's alpha alone also writes its coverage, since the overlay is laid over the frame by its alpha.
	 */
	void SetBlendState(ID3D11DeviceContext* a_context, ID3D11BlendState* a_state, const FLOAT a_factor[4], UINT a_sampleMask);

	/** @brief A foreign OMGetBlendState: the state the calling thread's plugin bound, not the one SetBlendState put in its place. */
	void GetBlendState(ID3D11BlendState** a_state, FLOAT a_factor[4], UINT* a_sampleMask);

	/** @brief After a foreign ExecuteCommandList that did not restore the state: the thread's list has D3D11's default state bound. */
	void NoteStateReset();

	/** @brief Before a foreign clear of a_view goes into the thread's list: the list is cut where the kind of target changes. */
	void NoteClear(ID3D11RenderTargetView* a_view);
	void NoteClear(ID3D11UnorderedAccessView* a_view);

	/** @brief The thread's open list holds something the plugin may not do again (a depth clear, a list of its own): it runs even when replaced. */
	void NoteKept();

	/** @brief A foreign SOSetTargets: whether draws write buffers of the plugin's from now on. */
	void NoteStreamOutput(bool a_bound);

	/** @brief A foreign ClearState on a_context: cleared, then the overlay target bound again. */
	void ClearState(ID3D11DeviceContext* a_context);

	/**
	 * @brief A Map from a_caller: true with a_result set when it went to the thread's deferred context (a foreign discard or
	 * no-overwrite map of a plugin's own dynamic resource), or read a staging resource a recorded copy writes (Readbacks.h). False
	 * leaves the map to the guest context.
	 */
	bool Map(const void* a_caller, ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out,
		HRESULT& a_result);

	/** @brief An Unmap: true when it closed a map Map took. */
	bool Unmap(ID3D11Resource* a_resource, UINT a_subresource);

	/**
	 * @brief The calling thread's frame boundary: its list ends and, after the pieces cut before UI scopes since the last boundary,
	 * becomes what presents run into the top overlay.
	 */
	void EndThreadFrame();

	/**
	 * @brief The present, on the presenting thread, after the frame copy into a_swapChain's back buffer: the calling thread's
	 * boundary, then every thread's latest list into the overlay and the overlay over the back buffer. Nothing without a list.
	 */
	void Composite(IDXGISwapChain* a_swapChain);

	/** @brief Test runner, any thread: the next present's back buffer after the composite saved as a PNG at a_path. */
	void RequestPresentedShot(std::filesystem::path a_path);

	/**
	 * @brief The present, after Composite: serves a requested presented shot (a GPU wait, test runs only). Native mode has no
	 * back buffer and saves the plugins' draws alone: the newest UI layer textures with the top overlay's over them.
	 */
	void ServePresentedShot(IDXGISwapChain* a_swapChain);

	/**
	 * @brief A shader resource view a plugin binds, as its deferred context takes it: a guest handle's DXVK view; in native mode an
	 * engine view's mirror view (null when it cannot be mirrored), and the mirror goes with the thread's list. Any thread.
	 */
	ID3D11ShaderResourceView* ShaderResource(ID3D11ShaderResourceView* a_view);

	/** @brief Native mode, a plugin's CreateShaderResourceView on the side device: on an engine texture, a view of its mirror. */
	HRESULT CreateSideShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc, ID3D11ShaderResourceView** a_out);

	/** @brief Native mode, a plugin's CreateDepthStencilView on the side device: on an engine texture, a view of its mirror. */
	HRESULT CreateSideDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc, ID3D11DepthStencilView** a_out);

	/** @brief A side-device texture's description and the bytes of each mip level, as ReadSideTexture copies them. */
	struct SideTextureContents
	{
		D3D11_TEXTURE2D_DESC desc{};
		std::vector<std::vector<std::byte>> levels;
		std::vector<UINT> rowPitches;
	};

	/**
	 * @brief Native mode: when a_texture is another plugin's texture on the side device, copies its levels to the CPU (a staging
	 * copy and a wait on the side device) and returns true. Native cannot read a side texture, so a CS object handed one (a GFx
	 * texture a plugin inits from its own D3D11 texture) keeps a native copy made from these bytes. False for anything else: a
	 * handle, guest mode, a texture array or a multisampled texture. Any thread.
	 */
	bool ReadSideTexture(ID3D11Texture2D* a_texture, SideTextureContents& a_out);

	/** @brief Called with a watched side texture's new contents, on the render thread at native's present. */
	using SideContentsCallback = std::function<void(const SideTextureContents&)>;

	/**
	 * @brief Native mode: watches a side texture another plugin may keep writing (rendering into it, UpdateSubresource, Map, copies,
	 * clears), so a native copy of it can follow. A write on the side immediate context marks it at once; a write recorded in a
	 * plugin's list marks it when native's present runs the list. At each present a marked texture is copied into a staging
	 * texture on the side device, and the copy is read without waiting once the GPU finished it, at a later present, and handed
	 * to a_onContents. A texture nothing writes costs nothing. Writes through the side device's own context, which a plugin can
	 * only reach past the engine's handles, are not seen. A caller that also reads the texture (ReadSideTexture) starts the watch
	 * first, or it misses a write between the two. Returns a token for UnwatchSideTexture, 0 for a texture ReadSideTexture does not
	 * read. Any thread.
	 */
	std::uint64_t WatchSideTexture(ID3D11Texture2D* a_texture, SideContentsCallback a_onContents);

	/** @brief Ends a watch. Its callback is not called after this returns. Any thread. */
	void UnwatchSideTexture(std::uint64_t a_token);

	/** @brief A plugin's write to a_resource on the side immediate context (a copy, update or unmap into it). Cheap when nothing is watched. */
	void NoteSideWrite(ID3D11Resource* a_resource);

	/** @brief Notes a plugin's unmap of a_resource on the side immediate context when it leaves scope, after the call made it. */
	struct SideWrite
	{
		explicit SideWrite(ID3D11Resource* a_resource) noexcept :
			resource(a_resource) {}
		~SideWrite() { NoteSideWrite(resource); }
		SideWrite(const SideWrite&) = delete;
		SideWrite& operator=(const SideWrite&) = delete;

		ID3D11Resource* resource;
	};

	/** @brief A plugin's write through a_view recorded in its thread's open list (a render target or UAV bind, a clear, mips). */
	void NoteListWrite(ID3D11View* a_view);

	/** @brief Native mode: the side device a device call from a_caller goes to, or null when the call is not another plugin's. */
	ID3D11Device* NativeDevice(const void* a_caller);

	/** @brief Native mode: the side immediate context a copy, update, map or query from a_caller goes to, or null. */
	ID3D11DeviceContext* NativeImmediate(const void* a_caller);

	/**
	 * @brief Native mode: the swap chain's back buffer as another plugin sees it, the overlay target on the side device. A
	 * plugin that draws in a Present hook makes its render target view from it. E_NOINTERFACE when the call is not another
	 * plugin's.
	 */
	HRESULT NativeBackBuffer(const void* a_caller, REFIID a_riid, void** a_out);

	/**
	 * @brief Native mode: holds the lock that keeps other plugins' render hooks on one thread at a time, when a_target (the code
	 * about to be called) is another plugin's. Native runs menus' PostDisplay on the main thread. With CS_NATIVE_PRESENT_HOOKS=0 it
	 * runs the swap chain's Present chain on the render thread; the engine runs both on one thread, and a plugin that draws ImGui
	 * from both (FLICK, whichever comes first each frame) breaks when they overlap. Empty off native mode or for CS's and the game's code.
	 */
	std::unique_lock<std::recursive_mutex> SerializeForeignHook(const void* a_target);

	/**
	 * @brief Native mode: an object the side device made for a plugin, or that a plugin's getter may return, answers GetDevice with
	 * the engine's device from then on (SideObjects.h). Any thread.
	 */
	void AdoptSideObject(ID3D11DeviceChild* a_object);

	/** @brief AdoptSideObject for what a plugin's create returned. */
	template <class T>
	HRESULT Adopted(HRESULT a_result, T** a_out)
	{
		if (SUCCEEDED(a_result) && a_out && *a_out)
			AdoptSideObject(*a_out);
		return a_result;
	}

	/**
	 * @brief The ID3D10Multithread (also ID3D11Multithread) of the engine's context or device a_handle, for a plugin in native mode.
	 * It locks the side device's immediate context, where the plugin's work ends up. The present uses that context too, so a plugin
	 * that turns the protection off changes only what it reads back.
	 */
	HRESULT QueryMultithread(IUnknown* a_handle, void** a_out);

	/** @brief Whether any of a_objects is one of the engine's handles, which the side device cannot use. */
	bool AnyHandle(std::initializer_list<const void*> a_objects);

	/** @brief Native mode's present, render thread: the boundary, then the lists into a ring texture when they changed. */
	void ComposeNative();

	/**
	 * @brief Native mode, render thread, for a frame that is rendered and not presented (a load that holds the last picture): the
	 * boundary, then what has to run whatever is shown. Nothing is composed.
	 */
	void RunHeldPresent();

	/** @brief Whether native mode has an overlay texture to show, so CS's ImGui frame is drawn for it. */
	bool HasNativeOverlay();

	/**
	 * @brief A plugin's GetDesc of a_texture, an engine texture handle: a target whose memory is made on demand has its full shape in
	 * a_desc, as plugins read a description once and keep it. Does nothing for other callers, other textures and guest mode. Any thread.
	 */
	void DescribeForPlugin(const void* a_caller, const ID3D11Texture2D* a_texture, D3D11_TEXTURE2D_DESC& a_desc);

	/** @brief Inside CS's ImGui frame, render thread: the newest overlay texture full-screen on the background draw list. */
	void DrawNativeOverlay();

	/** @brief CS's ImGui resolver: the descriptor of a ring texture DrawNativeOverlay drew. False for any other texture. */
	bool ResolveNativeOverlay(std::uint64_t a_texture, std::uint32_t& a_index, std::shared_ptr<const void>& a_owner);

	/** @brief The most UI layers one UI stream places (CutUiLayer). */
	inline constexpr int kMaxUiLayers = 4;

	/**
	 * @brief The calling thread starts recording a UI stream (DrawInterface or native's UI producer). A plugin that draws in a
	 * menu's PostDisplay hook draws under the movies the engine displays after it, so its draws in the scope become UI layers placed
	 * in the stream (CutUiLayer). Draws the thread recorded before the scope stay in the top overlay. Scopes nest; the outer one counts.
	 */
	void BeginUiLayers();

	/**
	 * @brief At the start of a display on the screen, inside BeginUiLayers' scope: the calling thread's draws since the last cut
	 * become the next UI layer, which the display draws under its movie. Returns the layer's index, or -1 when the thread drew
	 * nothing since, a map is open on its list, or the scope has kMaxUiLayers layers already. Later draws then stay in the top
	 * overlay.
	 */
	int CutUiLayer();

	/**
	 * @brief Ends BeginUiLayers' scope: the layers cut in it replace the ones shown, and a layer the scope did not cut goes. Draws
	 * after the last cut stay in the open list, which the thread's boundary ends into the top overlay, over every movie.
	 */
	void EndUiLayers();

	/** @brief BeginUiLayers and EndUiLayers for a scope. */
	struct UiLayerScope
	{
		UiLayerScope() { BeginUiLayers(); }
		~UiLayerScope() { EndUiLayers(); }
		UiLayerScope(const UiLayerScope&) = delete;
		UiLayerScope& operator=(const UiLayerScope&) = delete;
	};

	/**
	 * @brief Render owner, where a display starts: a view of UI layer a_index's newest finished texture, or null when it has none.
	 * The texture holds premultiplied colour at the swap chain's size. Like the top overlay it shows a frame or two late. Native mode:
	 * a view on the side device that ResolveNativeUiLayer turns into native's descriptor; the texture stays until the GPU finished
	 * the frame that reads it. Guest mode: a DXVK view, written at the present (Composite).
	 */
	winrt::com_ptr<ID3D11ShaderResourceView> UiLayerView(int a_index);

	/** @brief Native mode: the descriptor of a view UiLayerView returned. False for any other view. Render thread. */
	bool ResolveNativeUiLayer(const ID3D11ShaderResourceView* a_view, std::uint32_t& a_index, std::shared_ptr<const void>& a_owner);

	/** @brief Registers the main thread's boundary at the game update's end. At load (PostPostLoad). */
	void Install();

	/** @brief Whether a context method asks for bound state. In native mode a plugin gets its own list's (Reader). */
	constexpr bool Reads(std::string_view a_name)
	{
		return a_name == "GetPredication" || (a_name.size() > 2 && a_name.substr(2).starts_with("Get"));
	}

	/** @brief Whether a context method forwards to the deferred context. Getters do not: Reads tells those of bound state. */
	constexpr bool Forwards(std::string_view a_name)
	{
		return !a_name.starts_with("Get") && !Reads(a_name) && a_name.find("PrivateData") == std::string_view::npos && a_name != "FinishCommandList";
	}

	/** @brief Whether a context method draws: a list with one is run at the present, into the overlay. */
	constexpr bool Draws(std::string_view a_name)
	{
		return a_name.starts_with("Draw") || a_name == "ExecuteCommandList";
	}

	/** @brief Whether a context method dispatches compute: a list with one and no draw runs in call order (RunCompute). */
	constexpr bool Dispatches(std::string_view a_name)
	{
		return a_name.starts_with("Dispatch");
	}

	/**
	 * @brief An object as a foreign context or the side device takes it: a guest handle's DXVK object, and null for a native handle,
	 * which has no D3D11 object below it.
	 */
	template <class T>
	T* Plain(T* a_object)
	{
		if (!a_object || !IsHandle(a_object))
			return a_object;
		return static_cast<T*>(WrappedObject(const_cast<IUnknown*>(static_cast<const IUnknown*>(a_object))));
	}

	/** @brief Marks the calling thread's open list as unsafe to run: a shader, input layout or geometry buffer it binds is null. */
	void PoisonList();

	/**
	 * @brief Plain for a shader, input layout or vertex or index buffer. One that becomes null (a native handle: an object the plugin
	 * made on the engine's device before the side device took its creates) poisons the list, since its draws could hang the GPU.
	 */
	template <class T>
	T* Essential(T* a_object)
	{
		T* const plain = Plain(a_object);
		if (a_object && !plain)
			PoisonList();
		return plain;
	}

	/**
	 * @brief One foreign bind's arguments, unwrapped: an array goes into local storage. An engine object that becomes null is noted
	 * for the plugin (PluginGaps).
	 */
	struct Unwrapper
	{
		const void* caller = nullptr;
		const char* method = "";
		std::array<void*, 128> items{};

		template <class T>
		T* Noted(T* a_given, T* a_taken) const
		{
			if (a_given && !a_taken)
				PluginGaps::Note(caller, "ID3D11DeviceContext", method, "an engine object that the plugin's device cannot use, so it is bound as null");
			return a_taken;
		}

		template <class T>
		T* Plain(T* a_object) const
		{
			return Noted(a_object, ForeignDraws::Plain(a_object));
		}

		/** @brief Shader resource views go through ShaderResource: native mode reads an engine texture through its mirror. */
		ID3D11ShaderResourceView* Plain(ID3D11ShaderResourceView* a_view) const { return Noted(a_view, ShaderResource(a_view)); }

		template <class T>
		T* Essential(T* a_object) const
		{
			return Noted(a_object, ForeignDraws::Essential(a_object));
		}

		template <class T>
		T* const* Array(T* const* a_items, UINT a_count)
		{
			return Fill(a_items, a_count, [this](T* a_item) { return Plain(a_item); });
		}

		/** @brief Array with Essential's check, for vertex buffers. */
		template <class T>
		T* const* Essentials(T* const* a_items, UINT a_count)
		{
			return Fill(a_items, a_count, [this](T* a_item) { return Essential(a_item); });
		}

	private:
		template <class T, class F>
		T* const* Fill(T* const* a_items, UINT a_count, F&& a_take)
		{
			if (!a_items)
				return nullptr;
			const UINT count = (std::min)(a_count, static_cast<UINT>(items.size()));
			for (UINT i = 0; i < count; ++i)
				items[i] = a_take(a_items[i]);
			return reinterpret_cast<T* const*>(items.data());
		}
	};
}
