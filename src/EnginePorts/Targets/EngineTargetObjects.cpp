/** @brief The engine targets' D3D11 objects and tripwire handles, and the handles' retarget when a revision is adopted. */
#include "EnginePorts/Targets/EngineTargetSetInternal.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Snapshot/Holders.h"

namespace RenderGraph::Engine::Targets
{
	namespace
	{
		HRESULT DeviceView(ID3D11Device* a_device, ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc, ID3D11RenderTargetView** a_out)
		{
			return a_device->CreateRenderTargetView(a_resource, &a_desc, a_out);
		}
		HRESULT DeviceView(ID3D11Device* a_device, ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc, ID3D11ShaderResourceView** a_out)
		{
			return a_device->CreateShaderResourceView(a_resource, &a_desc, a_out);
		}
		HRESULT DeviceView(ID3D11Device* a_device, ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, ID3D11UnorderedAccessView** a_out)
		{
			return a_device->CreateUnorderedAccessView(a_resource, &a_desc, a_out);
		}
		HRESULT DeviceView(ID3D11Device* a_device, ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc, ID3D11DepthStencilView** a_out)
		{
			return a_device->CreateDepthStencilView(a_resource, &a_desc, a_out);
		}

		/** @brief A view of a_resource, or none when that is null (an unbacked target). Fatal when it can't be made. */
		template <class T, class D>
		void MakeView(FieldObject<T, D>& a_field, ID3D11Resource* a_resource, const D& a_desc, const std::string& a_name)
		{
			a_field.used = true;
			a_field.desc = a_desc;
			a_field.object = nullptr;
			if (!a_resource)
				return;
			auto* device = globals::d3d::device;
			if (!device)
				RenderGraph::Fatal("engine targets", "there is no D3D11 device to make the targets' views on");
			if (FAILED(DeviceView(device, a_resource, a_desc, a_field.object.put())) || !a_field.object)
				RenderGraph::Fatal("engine targets", fmt::format("{} could not be made", a_name));
			Util::SetResourceName(a_field.object.get(), "%s", a_name.c_str());
		}

		/** @brief A declared twin's own object for the field. */
		template <class T, class D>
		void TakeObject(FieldObject<T, D>& a_field, T* a_object, const std::string& a_name)
		{
			if (!a_object)
				RenderGraph::Fatal("engine targets", fmt::format("{} has no D3D11 export", a_name));
			a_field.used = true;
			a_field.object = nullptr;
			a_field.object.copy_from(a_object);
			a_object->GetDesc(&a_field.desc);
		}

		D3D11_RENDER_TARGET_VIEW_DESC RtvDesc(DXGI_FORMAT a_format, UINT a_mip = 0)
		{
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipSlice = a_mip;
			return desc;
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC SrvDesc(DXGI_FORMAT a_format, UINT a_mip = 0)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MostDetailedMip = a_mip;
			desc.Texture2D.MipLevels = 1;
			return desc;
		}

		D3D11_UNORDERED_ACCESS_VIEW_DESC UavDesc(DXGI_FORMAT a_format, UINT a_mip = 0)
		{
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipSlice = a_mip;
			return desc;
		}

		/** @brief The field gets the tripwire's unbacked handle (MakeHandle). */
		template <class T, class D>
		void MakeUnbacked(FieldObject<T, D>& a_field, const D& a_desc)
		{
			a_field.used = true;
			a_field.desc = a_desc;
			a_field.object = nullptr;
		}

		void BuildColour(std::uint32_t a_index, const Shape& a_shape)
		{
			auto& state = Set();
			auto& record = state.colours[a_index];
			const auto name = ColourName(a_index);
			const bool rtv = (a_shape.bindFlags & D3D11_BIND_RENDER_TARGET) != 0;
			const bool uav = (a_shape.bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
			if (record.mode == Mode::Backed) {
				TakeObject(record.texture, record.main->D3D11(), name);
				TakeObject(record.srv, record.main->SRV(), name + " SRV");
				if (rtv)
					TakeObject(record.rtv, record.main->RTV(), name + " RTV");
				if (uav)
					TakeObject(record.uav, record.main->UAV(), name + " UAV");
				if (record.copy) {
					TakeObject(record.textureCopy, record.copy->D3D11(), name + " Copy");
					TakeObject(record.srvCopy, record.copy->SRV(), name + " Copy SRV");
				}
				return;
			}
			if (record.mode == Mode::Unbacked) {
				MakeUnbacked(record.texture, Desc2D(a_shape));
				MakeView(record.srv, nullptr, SrvDesc(a_shape.format), name + " SRV");
				if (rtv)
					MakeView(record.rtv, nullptr, RtvDesc(a_shape.format), name + " RTV");
				if (uav)
					MakeView(record.uav, nullptr, UavDesc(a_shape.format), name + " UAV");
				if (a_shape.copy) {
					const auto copyShape = CopyShape(a_shape, record.copyFormat);
					MakeUnbacked(record.textureCopy, Desc2D(copyShape));
					MakeView(record.srvCopy, nullptr, SrvDesc(copyShape.format), name + " Copy SRV");
				}
				return;
			}
			if (record.mode == Mode::MipView) {
				// Views of the source's mip, over its current version's object.
				const auto source = record.props.textureTarget;
				const auto& from = state.colours[source];
				const auto format = from.texture.desc.Format;
				const auto mip = static_cast<UINT>(record.props.mipLevel);
				// A level past the source's mips (kNativeCameraZLevels) gets no views.
				auto* texture = mip < from.texture.desc.MipLevels ? from.texture.object.get() : nullptr;
				const auto viewName = [&](const char* a_view) { return fmt::format("{} {} (mip {} of {})", name, a_view, mip, ColourName(source)); };
				MakeView(record.rtv, texture, RtvDesc(format, mip), viewName("RTV"));
				MakeView(record.srv, texture, SrvDesc(format, mip), viewName("SRV"));
				if (record.props.supportUnorderedAccess && (from.texture.desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS))
					MakeView(record.uav, texture, UavDesc(format, mip), viewName("UAV"));
			}
		}

		void BuildDepth(std::uint32_t a_index)
		{
			auto& record = Set().depths[a_index];
			const auto name = DepthName(a_index);
			const auto formats = FormatsOf(record.props);
			TakeObject(record.texture, record.main->D3D11(), name);
			TakeObject(record.depthSrv, record.main->SRV(), name + " SRV");
			auto* texture = record.texture.object.get();
			const UINT slices = record.texture.desc.ArraySize;
			// The views fill fixed arrays.
			CheckDepthSlices(a_index, slices);
			const bool array = slices > 1;
			for (UINT slice = 0; slice < slices; ++slice) {
				D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
				dsv.Format = formats.dsv;
				if (array) {
					dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
					dsv.Texture2DArray.FirstArraySlice = slice;
					dsv.Texture2DArray.ArraySize = 1;
				} else {
					dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
				}
				MakeView(record.views[slice], texture, dsv, fmt::format("{} DSV {}", name, slice));
				dsv.Flags = D3D11_DSV_READ_ONLY_DEPTH | (record.props.stencil ? static_cast<UINT>(D3D11_DSV_READ_ONLY_STENCIL) : 0u);
				MakeView(record.readOnlyViews[slice], texture, dsv, fmt::format("{} read-only DSV {}", name, slice));
			}
			if (record.props.stencil) {
				D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
				if (array) {
					srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
					srv.Texture2DArray.MipLevels = 1;
					srv.Texture2DArray.ArraySize = slices;
				} else {
					srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					srv.Texture2D.MipLevels = 1;
				}
				MakeView(record.stencilSrv, texture, srv, name + " stencil SRV");
			}
		}

		void BuildCube(std::uint32_t a_index)
		{
			auto& record = Set().cubes[a_index];
			const auto name = CubeName(a_index);
			TakeObject(record.texture, record.main->D3D11(), name);
			TakeObject(record.srv, record.main->SRV(), name + " SRV");
			for (UINT face = 0; face < 6; ++face) {
				D3D11_RENDER_TARGET_VIEW_DESC rtv{};
				rtv.Format = record.texture.desc.Format;
				rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
				rtv.Texture2DArray.FirstArraySlice = face;
				rtv.Texture2DArray.ArraySize = 1;
				MakeView(record.faces[face], record.texture.object.get(), rtv, fmt::format("{} RTV {}", name, face));
			}
		}

		/** @brief What a field's handle is made with. */
		struct FieldUse
		{
			std::string target;
			std::string view;         // empty for a texture
			ID3D11Resource* texture;  // what a view's handle answers GetResource with
			std::shared_ptr<org::Resource> graph;
			TargetRef ref{};
		};

		/** @brief Does nothing for a field its target does not have. */
		template <class T, class D>
		void MakeHandle(FieldObject<T, D>& a_object, const FieldUse& a_use)
		{
			if (!a_object.used || a_object.handle)
				return;
			Tripwire::Options options;
			options.name = a_use.view.empty() ? a_use.target : a_use.target + " " + a_use.view;
			options.graph = a_use.graph;
			const auto& desc = a_object.desc;
			auto* const object = a_object.object.get();
			if constexpr (std::is_same_v<T, ID3D11Texture2D>)
				a_object.handle = object ? Tripwire::CreateTexture2D(desc, options, object) : Tripwire::CreateUnbackedTexture2D(desc, options);
			else if constexpr (std::is_same_v<T, ID3D11Texture3D>)
				a_object.handle = object ? Tripwire::CreateTexture3D(desc, options, object) : Tripwire::CreateUnbackedTexture3D(desc, options);
			else if constexpr (std::is_same_v<T, ID3D11RenderTargetView>)
				a_object.handle = Tripwire::CreateRenderTargetView(a_use.texture, desc, options, object);
			else if constexpr (std::is_same_v<T, ID3D11ShaderResourceView>)
				a_object.handle = Tripwire::CreateShaderResourceView(a_use.texture, desc, options, object);
			else if constexpr (std::is_same_v<T, ID3D11UnorderedAccessView>)
				a_object.handle = Tripwire::CreateUnorderedAccessView(a_use.texture, desc, options, object);
			else
				a_object.handle = Tripwire::CreateDepthStencilView(a_use.texture, desc, options, object);
		}

		template <class Twin>
		std::shared_ptr<org::Resource> GraphOf(const Frame::DeclaredTexture<Twin>& a_twin)
		{
			return a_twin ? a_twin->Graph() : nullptr;
		}

		template <class Call>
		void ColourFields(std::uint32_t a_index, Call& a_call)
		{
			auto& state = Set();
			auto& record = state.colours[a_index];
			auto& data = ColourData(a_index);
			const auto name = ColourName(a_index);
			const bool mipView = record.mode == Mode::MipView;
			const auto source = mipView ? record.props.textureTarget : a_index;
			const auto graph = GraphOf(state.colours[source].main);
			const auto ref = [&](View a_view) {
				return TargetRef{ Kind::Colour, static_cast<std::uint16_t>(source), a_view, 0, static_cast<std::uint8_t>(mipView ? record.props.mipLevel : 0) };
			};
			if (!mipView) {
				const auto copyGraph = GraphOf(record.copy);
				a_call(data.texture, record.texture, FieldUse{ name, "", nullptr, graph, ref(View::Texture) });
				a_call(data.textureCopy, record.textureCopy, FieldUse{ name + " Copy", "", nullptr, copyGraph, ColourCopy(a_index) });
				a_call(data.SRVCopy, record.srvCopy, FieldUse{ name, "Copy SRV", record.textureCopy.handle.get(), copyGraph, ColourCopy(a_index, View::Srv) });
			}
			auto* texture = state.colours[source].texture.handle.get();
			a_call(data.RTV, record.rtv, FieldUse{ name, "RTV", texture, graph, ref(View::Rtv) });
			a_call(data.SRV, record.srv, FieldUse{ name, "SRV", texture, graph, ref(View::Srv) });
			a_call(data.UAV, record.uav, FieldUse{ name, "UAV", texture, graph, ref(View::Uav) });
		}

		template <class Call>
		void DepthFields(std::uint32_t a_index, Call& a_call)
		{
			auto& record = Set().depths[a_index];
			auto& data = DepthData(a_index);
			const auto name = DepthName(a_index);
			const auto graph = GraphOf(record.main);
			a_call(data.texture, record.texture, FieldUse{ name, "", nullptr, graph, Depth(a_index) });
			auto* texture = record.texture.handle.get();
			for (std::uint32_t slice = 0; slice < kMaxDepthSlices; ++slice) {
				a_call(data.views[slice], record.views[slice], FieldUse{ name, fmt::format("DSV {}", slice), texture, graph, Depth(a_index, View::Dsv, slice) });
				a_call(data.readOnlyViews[slice], record.readOnlyViews[slice],
					FieldUse{ name, fmt::format("read-only DSV {}", slice), texture, graph, Depth(a_index, View::ReadOnlyDsv, slice) });
			}
			a_call(data.depthSRV, record.depthSrv, FieldUse{ name, "SRV", texture, graph, Depth(a_index, View::Srv) });
			a_call(data.stencilSRV, record.stencilSrv, FieldUse{ name, "stencil SRV", texture, graph, Depth(a_index, View::StencilSrv) });
		}

		template <class Call>
		void CubeFields(std::uint32_t a_index, Call& a_call)
		{
			auto& record = Set().cubes[a_index];
			auto& data = CubeData(a_index);
			const auto name = CubeName(a_index);
			const auto graph = GraphOf(record.main);
			a_call(data.texture, record.texture, FieldUse{ name, "", nullptr, graph, Cubemap(a_index) });
			auto* texture = record.texture.handle.get();
			for (std::uint32_t face = 0; face < 6; ++face)
				a_call(data.cubeSideRTV[face], record.faces[face], FieldUse{ name, fmt::format("RTV {}", face), texture, graph, Cubemap(a_index, View::CubeFace, face) });
			a_call(data.SRV, record.srv, FieldUse{ name, "SRV", texture, graph, Cubemap(a_index, View::Srv) });
		}

		/** @brief Calls a_call with every engine field of the declared targets, its FieldObject and its FieldUse: a texture before its views. */
		template <class Call>
		void ForEachField(Call a_call)
		{
			auto& state = Set();
			ForEachColour([&](std::uint32_t i) { ColourFields(i, a_call); });
			for (std::uint32_t i = 0; i < kDepthSlots; ++i)
				if (state.depths[i].main)
					DepthFields(i, a_call);
			for (std::uint32_t i = 0; i < kCubeSlots; ++i)
				if (state.cubes[i].main)
					CubeFields(i, a_call);
		}

		template <class T>
		void SwapField(T*& a_field, T* a_object)
		{
			if (a_field)
				a_field->Release();
			if (a_object)
				a_object->AddRef();
			a_field = a_object;
		}

		void Note(const void* a_handle, TargetRef a_ref)
		{
			if (a_handle)
				Set().identify.emplace(a_handle, a_ref);
		}

		void VolumeHandles(std::uint32_t a_index)
		{
			auto& record = Set().volumes[a_index];
			const auto name = VolumeName(a_index);
			const auto graph = GraphOf(record.main);
			MakeHandle(record.texture, FieldUse{ name, "", nullptr, graph });
			MakeHandle(record.srv, FieldUse{ name, "SRV", record.texture.handle.get(), graph });
			MakeHandle(record.uav, FieldUse{ name, "UAV", record.texture.handle.get(), graph });
		}

		template <class... Fields>
		void Retarget(const std::shared_ptr<org::Resource>& a_graph, Fields&... a_fields)
		{
			const auto retarget = [&]<class T, class D>(FieldObject<T, D>& a_field) {
				if (!a_field.handle)
					return;
				Tripwire::Retarget(a_field.handle.get(), Tripwire::Target<D>{ a_field.object.get(), a_field.desc, a_graph, nullptr });
				// An import of the view still names the old version's image.
				if constexpr (std::is_same_v<T, ID3D11ShaderResourceView>)
					DCLF::GpuTextures::Get().NoteViewChanged(a_field.handle.get());
			};
			(retarget(a_fields), ...);
		}

		void RetargetColour(std::uint32_t a_index)
		{
			auto& state = Set();
			auto& record = state.colours[a_index];
			Retarget(GraphOf(record.mode == Mode::MipView ? state.colours[record.props.textureTarget].main : record.main), record.texture, record.rtv, record.srv, record.uav);
			Retarget(GraphOf(record.copy), record.textureCopy, record.srvCopy);
		}

		void RetargetDepth(std::uint32_t a_index)
		{
			auto& record = Set().depths[a_index];
			const auto graph = GraphOf(record.main);
			Retarget(graph, record.texture);
			for (std::uint32_t slice = 0; slice < kMaxDepthSlices; ++slice)
				Retarget(graph, record.views[slice], record.readOnlyViews[slice]);
			Retarget(graph, record.depthSrv, record.stencilSrv);
		}

		void RetargetCube(std::uint32_t a_index)
		{
			auto& record = Set().cubes[a_index];
			const auto graph = GraphOf(record.main);
			Retarget(graph, record.texture);
			for (auto& face : record.faces)
				Retarget(graph, face);
			Retarget(graph, record.srv);
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC VolumeSrvDesc(DXGI_FORMAT a_format)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			desc.Texture3D.MipLevels = 1;
			return desc;
		}

		D3D11_UNORDERED_ACCESS_VIEW_DESC VolumeUavDesc(DXGI_FORMAT a_format, UINT a_depth)
		{
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
			desc.Texture3D.WSize = a_depth;
			return desc;
		}

		/** @brief A field the engine released gets its handle back. Anything else in it is fatal. */
		template <class T, class D>
		void RefillField(T*& a_field, const FieldObject<T, D>& a_object, std::string_view a_name)
		{
			if (!a_object.handle || a_field == a_object.handle.get())
				return;
			if (a_field)
				RenderGraph::Fatal("engine targets", fmt::format("{}'s field holds another object than the set's (a feature or another plugin changed it)", a_name));
			SwapField(a_field, a_object.handle.get());
		}
	}

	namespace detail
	{
		void PutObjects(const ShapeTable& a_table)
		{
			auto& state = Set();
			ForEachColour([&](std::uint32_t i) { BuildColour(i, a_table.colours[i]); });
			for (std::uint32_t i = 0; i < kDepthSlots; ++i)
				if (state.depths[i].main)
					BuildDepth(i);
			for (std::uint32_t i = 0; i < kCubeSlots; ++i)
				if (state.cubes[i].main)
					BuildCube(i);
			// The engine's fields are typed as REX::W32 twins of the D3D11 interfaces.
			ForEachField([]<class W, class T, class D>(W*& a_field, FieldObject<T, D>& a_object, const FieldUse& a_use) {
				if constexpr (std::is_same_v<T, ID3D11Texture2D>)
					if (!a_object.object)
						MakeHandle(a_object, a_use);
				SwapField(reinterpret_cast<T*&>(a_field), a_object.object ? a_object.object.get() : a_object.handle.get());
			});
			AliasWindowViews();
		}

		void PutHandles()
		{
			ForEachField([]<class W, class T, class D>(W*& a_field, FieldObject<T, D>& a_object, const FieldUse& a_use) {
				MakeHandle(a_object, a_use);
				auto* const handle = a_object.handle.get();
				auto*& field = reinterpret_cast<T*&>(a_field);
				if (handle && field != handle) {
					if (field && field != a_object.object.get())
						RenderGraph::Fatal("engine targets", fmt::format("{}'s field holds an object the set did not put there", a_use.target));
					SwapField(field, handle);
				}
				Note(handle, a_use.ref);
			});
			if (auto& noise = Set().volumes[kNoiseVolume]; noise.known) {
				VolumeHandles(kNoiseVolume);
				Note(noise.texture.handle.get(), Volume(kNoiseVolume));
				Note(noise.srv.handle.get(), Volume(kNoiseVolume, View::Srv));
				Note(noise.uav.handle.get(), Volume(kNoiseVolume, View::Uav));
			}
		}

		void TakeVolume(std::uint32_t a_index)
		{
			auto& record = Set().volumes[a_index];
			const auto name = VolumeName(a_index);
			TakeObject(record.texture, record.main->D3D11(), name);
			TakeObject(record.srv, record.main->SRV(), name + " SRV");
			TakeObject(record.uav, record.main->UAV(), name + " UAV");
			record.known = true;
		}

		void MakeUnbackedVolume(std::uint32_t a_index, const Shape& a_shape)
		{
			auto& record = Set().volumes[a_index];
			const auto name = VolumeName(a_index);
			record.shape = a_shape;
			MakeUnbacked(record.texture, Desc3D(a_shape));
			MakeView(record.srv, nullptr, VolumeSrvDesc(a_shape.format), name + " SRV");
			MakeView(record.uav, nullptr, VolumeUavDesc(a_shape.format, a_shape.depthOrSlices), name + " UAV");
			VolumeHandles(a_index);
			record.known = true;
		}

		void FillVolume(std::uint32_t a_index)
		{
			auto& record = Set().volumes[a_index];
			auto& data = VolumeFieldsOf(a_index);
			const auto name = VolumeName(a_index);
			RefillField(data.texture, record.texture, name);
			RefillField(data.srv, record.srv, name);
			RefillField(data.uav, record.uav, name);
			data.created = 1;
		}

		/**
		 * @brief After each revision's versions are adopted: points the handles of every target with a new version at it. A frame placement's layout
		 * replaces a texture at the same shape, so the twins' objects are compared too.
		 */
		void OnVersionsAdopted()
		{
			auto& state = Set();
			if (!g_handles.load(std::memory_order_acquire))
				return;
			const auto table = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes());
			const bool shapes = table != state.adopted;
			const auto replaced = [](const auto& a_field, const auto& a_twin) { return a_twin && a_field.object.get() != a_twin->D3D11(); };
			std::uint32_t retargeted = 0;
			std::array<bool, kColourSlots> colours{};
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				colours[i] = table.colours[i] != state.adopted.colours[i] ||
				             (record.mode == Mode::Backed && (replaced(record.texture, record.main) || replaced(record.textureCopy, record.copy)));
				if (colours[i] && (record.mode == Mode::Backed || record.mode == Mode::Unbacked)) {
					BuildColour(i, table.colours[i]);
					++retargeted;
				}
			}
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				const bool view = record.mode == Mode::MipView;
				if (record.mode == Mode::Unknown || !(colours[i] || (view && colours[record.props.textureTarget])))
					continue;
				if (view)
					BuildColour(i, table.colours[i]);
				RetargetColour(i);
			}
			for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
				if (!state.depths[i].main || (table.depths[i] == state.adopted.depths[i] && !replaced(state.depths[i].texture, state.depths[i].main)))
					continue;
				BuildDepth(i);
				RetargetDepth(i);
				++retargeted;
			}
			for (std::uint32_t i = 0; i < kCubeSlots; ++i) {
				if (!state.cubes[i].main || (table.cubes[i] == state.adopted.cubes[i] && !replaced(state.cubes[i].texture, state.cubes[i].main)))
					continue;
				BuildCube(i);
				RetargetCube(i);
				++retargeted;
			}
			if (!shapes) {
				if (retargeted)
					logger::info("[ORG] engine target set: {} targets pointed at new versions of the same shape", retargeted);
				return;
			}
			state.adopted = table;
			// The engine draws at the size of the targets it has from now on.
			const auto display = Frame::Vars::Adopted(Frame::Vars::DisplaySize());
			EngineSize size = state.wanted;
			if (size.width != display.width || size.height != display.height)
				size = { display.width, display.height, { display.width, display.height } };
			// Game code reads the size (Scaleform's movie layout, the menu cursor's bounds). The render side has the adopted variables.
			GameThread::Queue("the engine's screen size after a resize", [size] { WriteGameScreenSize(size); });
			logger::info("[ORG] engine target set: adopted {}x{} ({} targets pointed at new versions)", display.width, display.height, retargeted);
		}
	}

	namespace
	{
		[[maybe_unused]] const bool g_engineTargetHolders = ::Snapshot::Holders::Register({ .name = "EngineTargets.Identify", .bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Render, .count = [] { return ::Snapshot::Holders::Count{ .items = detail::Set().identify.size() }; }, .limit = "fixed in practice: one per engine render target handle", .holds = "an engine target handle's target (keyed by its raw pointer)" });
	}
}
