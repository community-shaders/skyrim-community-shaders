// Each interface's own methods in the vtable order of the Windows SDK's d3d11.h and dxgi.h:
// X(Ret, Name, (params), (forward args), (failure statements)). TripwireHandles.h expands these into the tripwire handle classes.
// Every entry is an override, so the compiler finds a wrong or missing method. It does not find a failure statement that is missing: zero
// what the SDK's header marks _Out_, _COM_Outptr_ or _Inout_, and each element of an _Out_writes_ array.
// Forward args unwrap the interface pointers a method takes, so that a wrapped object gets the object behind a handle.

// clang-format off
#pragma once

// ID3D11DeviceChild : IUnknown, 4 own slots
#define TW_OWN_ID3D11DeviceChild(X) \
	X(void, GetDevice, (ID3D11Device** ppDevice), (ppDevice), (TW_ZERO(ppDevice))) \
	X(HRESULT, GetPrivateData, (REFGUID guid, UINT* pDataSize, void* pData), (guid, pDataSize, pData), (TW_ZERO(pDataSize))) \
	X(HRESULT, SetPrivateData, (REFGUID guid, UINT DataSize, const void* pData), (guid, DataSize, pData), ()) \
	X(HRESULT, SetPrivateDataInterface, (REFGUID guid, const IUnknown* pData), (guid, pData), ()) \

// ID3D11DepthStencilState : ID3D11DeviceChild, 1 own slots
#define TW_OWN_ID3D11DepthStencilState(X) \
	X(void, GetDesc, (D3D11_DEPTH_STENCIL_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11BlendState : ID3D11DeviceChild, 1 own slots
#define TW_OWN_ID3D11BlendState(X) \
	X(void, GetDesc, (D3D11_BLEND_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11RasterizerState : ID3D11DeviceChild, 1 own slots
#define TW_OWN_ID3D11RasterizerState(X) \
	X(void, GetDesc, (D3D11_RASTERIZER_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11Resource : ID3D11DeviceChild, 3 own slots
#define TW_OWN_ID3D11Resource(X) \
	X(void, GetType, (D3D11_RESOURCE_DIMENSION* pResourceDimension), (pResourceDimension), (TW_ZERO(pResourceDimension))) \
	X(void, SetEvictionPriority, (UINT EvictionPriority), (EvictionPriority), ()) \
	X(UINT, GetEvictionPriority, (), (), ()) \

// ID3D11Buffer : ID3D11Resource, 1 own slots
#define TW_OWN_ID3D11Buffer(X) \
	X(void, GetDesc, (D3D11_BUFFER_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11Texture1D : ID3D11Resource, 1 own slots
#define TW_OWN_ID3D11Texture1D(X) \
	X(void, GetDesc, (D3D11_TEXTURE1D_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11Texture2D : ID3D11Resource, 1 own slots
#define TW_OWN_ID3D11Texture2D(X) \
	X(void, GetDesc, (D3D11_TEXTURE2D_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11Texture3D : ID3D11Resource, 1 own slots
#define TW_OWN_ID3D11Texture3D(X) \
	X(void, GetDesc, (D3D11_TEXTURE3D_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11View : ID3D11DeviceChild, 1 own slots
#define TW_OWN_ID3D11View(X) \
	X(void, GetResource, (ID3D11Resource** ppResource), (ppResource), (TW_ZERO(ppResource))) \

// ID3D11ShaderResourceView : ID3D11View, 1 own slots
#define TW_OWN_ID3D11ShaderResourceView(X) \
	X(void, GetDesc, (D3D11_SHADER_RESOURCE_VIEW_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11RenderTargetView : ID3D11View, 1 own slots
#define TW_OWN_ID3D11RenderTargetView(X) \
	X(void, GetDesc, (D3D11_RENDER_TARGET_VIEW_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11DepthStencilView : ID3D11View, 1 own slots
#define TW_OWN_ID3D11DepthStencilView(X) \
	X(void, GetDesc, (D3D11_DEPTH_STENCIL_VIEW_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11UnorderedAccessView : ID3D11View, 1 own slots
#define TW_OWN_ID3D11UnorderedAccessView(X) \
	X(void, GetDesc, (D3D11_UNORDERED_ACCESS_VIEW_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11VertexShader : ID3D11DeviceChild, 0 own slots
#define TW_OWN_ID3D11VertexShader(X) \

// ID3D11PixelShader : ID3D11DeviceChild, 0 own slots
#define TW_OWN_ID3D11PixelShader(X) \

// ID3D11ComputeShader : ID3D11DeviceChild, 0 own slots
#define TW_OWN_ID3D11ComputeShader(X) \

// ID3D11InputLayout : ID3D11DeviceChild, 0 own slots
#define TW_OWN_ID3D11InputLayout(X) \

// ID3D11SamplerState : ID3D11DeviceChild, 1 own slots
#define TW_OWN_ID3D11SamplerState(X) \
	X(void, GetDesc, (D3D11_SAMPLER_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11Asynchronous : ID3D11DeviceChild, 1 own slots
#define TW_OWN_ID3D11Asynchronous(X) \
	X(UINT, GetDataSize, (), (), ()) \

// ID3D11Query : ID3D11Asynchronous, 1 own slots
#define TW_OWN_ID3D11Query(X) \
	X(void, GetDesc, (D3D11_QUERY_DESC* pDesc), (pDesc), (TW_ZERO(pDesc))) \

// ID3D11DeviceContext : ID3D11DeviceChild, 108 own slots
#define TW_OWN_ID3D11DeviceContext(X) \
	X(void, VSSetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers), (StartSlot, NumBuffers, TW_UNWRAP_N(ppConstantBuffers, NumBuffers)), ()) \
	X(void, PSSetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView* const* ppShaderResourceViews), (StartSlot, NumViews, TW_UNWRAP_N(ppShaderResourceViews, NumViews)), ()) \
	X(void, PSSetShader, (ID3D11PixelShader* pPixelShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances), (TW_UNWRAP(pPixelShader), ppClassInstances, NumClassInstances), ()) \
	X(void, PSSetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState* const* ppSamplers), (StartSlot, NumSamplers, TW_UNWRAP_N(ppSamplers, NumSamplers)), ()) \
	X(void, VSSetShader, (ID3D11VertexShader* pVertexShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances), (TW_UNWRAP(pVertexShader), ppClassInstances, NumClassInstances), ()) \
	X(void, DrawIndexed, (UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation), (IndexCount, StartIndexLocation, BaseVertexLocation), ()) \
	X(void, Draw, (UINT VertexCount, UINT StartVertexLocation), (VertexCount, StartVertexLocation), ()) \
	X(HRESULT, Map, (ID3D11Resource* pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource), (TW_UNWRAP(pResource), Subresource, MapType, MapFlags, pMappedResource), (TW_ZERO(pMappedResource))) \
	X(void, Unmap, (ID3D11Resource* pResource, UINT Subresource), (TW_UNWRAP(pResource), Subresource), ()) \
	X(void, PSSetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers), (StartSlot, NumBuffers, TW_UNWRAP_N(ppConstantBuffers, NumBuffers)), ()) \
	X(void, IASetInputLayout, (ID3D11InputLayout* pInputLayout), (TW_UNWRAP(pInputLayout)), ()) \
	X(void, IASetVertexBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppVertexBuffers, const UINT* pStrides, const UINT* pOffsets), (StartSlot, NumBuffers, TW_UNWRAP_N(ppVertexBuffers, NumBuffers), pStrides, pOffsets), ()) \
	X(void, IASetIndexBuffer, (ID3D11Buffer* pIndexBuffer, DXGI_FORMAT Format, UINT Offset), (TW_UNWRAP(pIndexBuffer), Format, Offset), ()) \
	X(void, DrawIndexedInstanced, (UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation), (IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation), ()) \
	X(void, DrawInstanced, (UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation), (VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation), ()) \
	X(void, GSSetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers), (StartSlot, NumBuffers, TW_UNWRAP_N(ppConstantBuffers, NumBuffers)), ()) \
	X(void, GSSetShader, (ID3D11GeometryShader* pShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances), (TW_UNWRAP(pShader), ppClassInstances, NumClassInstances), ()) \
	X(void, IASetPrimitiveTopology, (D3D11_PRIMITIVE_TOPOLOGY Topology), (Topology), ()) \
	X(void, VSSetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView* const* ppShaderResourceViews), (StartSlot, NumViews, TW_UNWRAP_N(ppShaderResourceViews, NumViews)), ()) \
	X(void, VSSetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState* const* ppSamplers), (StartSlot, NumSamplers, TW_UNWRAP_N(ppSamplers, NumSamplers)), ()) \
	X(void, Begin, (ID3D11Asynchronous* pAsync), (TW_UNWRAP(pAsync)), ()) \
	X(void, End, (ID3D11Asynchronous* pAsync), (TW_UNWRAP(pAsync)), ()) \
	X(HRESULT, GetData, (ID3D11Asynchronous* pAsync, void* pData, UINT DataSize, UINT GetDataFlags), (TW_UNWRAP(pAsync), pData, DataSize, GetDataFlags), (TW_ZERO_BYTES(pData, DataSize))) \
	X(void, SetPredication, (ID3D11Predicate* pPredicate, BOOL PredicateValue), (TW_UNWRAP(pPredicate), PredicateValue), ()) \
	X(void, GSSetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView* const* ppShaderResourceViews), (StartSlot, NumViews, TW_UNWRAP_N(ppShaderResourceViews, NumViews)), ()) \
	X(void, GSSetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState* const* ppSamplers), (StartSlot, NumSamplers, TW_UNWRAP_N(ppSamplers, NumSamplers)), ()) \
	X(void, OMSetRenderTargets, (UINT NumViews, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView), (NumViews, TW_UNWRAP_N(ppRenderTargetViews, NumViews), TW_UNWRAP(pDepthStencilView)), ()) \
	X(void, OMSetRenderTargetsAndUnorderedAccessViews, (UINT NumRTVs, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView, UINT UAVStartSlot, UINT NumUAVs, ID3D11UnorderedAccessView* const* ppUnorderedAccessViews, const UINT* pUAVInitialCounts), (NumRTVs, ppRenderTargetViews, TW_UNWRAP(pDepthStencilView), UAVStartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts), ()) \
	X(void, OMSetBlendState, (ID3D11BlendState* pBlendState, const FLOAT BlendFactor[4], UINT SampleMask), (TW_UNWRAP(pBlendState), BlendFactor, SampleMask), ()) \
	X(void, OMSetDepthStencilState, (ID3D11DepthStencilState* pDepthStencilState, UINT StencilRef), (TW_UNWRAP(pDepthStencilState), StencilRef), ()) \
	X(void, SOSetTargets, (UINT NumBuffers, ID3D11Buffer* const* ppSOTargets, const UINT* pOffsets), (NumBuffers, TW_UNWRAP_N(ppSOTargets, NumBuffers), pOffsets), ()) \
	X(void, DrawAuto, (), (), ()) \
	X(void, DrawIndexedInstancedIndirect, (ID3D11Buffer* pBufferForArgs, UINT AlignedByteOffsetForArgs), (TW_UNWRAP(pBufferForArgs), AlignedByteOffsetForArgs), ()) \
	X(void, DrawInstancedIndirect, (ID3D11Buffer* pBufferForArgs, UINT AlignedByteOffsetForArgs), (TW_UNWRAP(pBufferForArgs), AlignedByteOffsetForArgs), ()) \
	X(void, Dispatch, (UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ), (ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ), ()) \
	X(void, DispatchIndirect, (ID3D11Buffer* pBufferForArgs, UINT AlignedByteOffsetForArgs), (TW_UNWRAP(pBufferForArgs), AlignedByteOffsetForArgs), ()) \
	X(void, RSSetState, (ID3D11RasterizerState* pRasterizerState), (TW_UNWRAP(pRasterizerState)), ()) \
	X(void, RSSetViewports, (UINT NumViewports, const D3D11_VIEWPORT* pViewports), (NumViewports, pViewports), ()) \
	X(void, RSSetScissorRects, (UINT NumRects, const D3D11_RECT* pRects), (NumRects, pRects), ()) \
	X(void, CopySubresourceRegion, (ID3D11Resource* pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, ID3D11Resource* pSrcResource, UINT SrcSubresource, const D3D11_BOX* pSrcBox), (TW_UNWRAP(pDstResource), DstSubresource, DstX, DstY, DstZ, TW_UNWRAP(pSrcResource), SrcSubresource, pSrcBox), ()) \
	X(void, CopyResource, (ID3D11Resource* pDstResource, ID3D11Resource* pSrcResource), (TW_UNWRAP(pDstResource), TW_UNWRAP(pSrcResource)), ()) \
	X(void, UpdateSubresource, (ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox, const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch), (TW_UNWRAP(pDstResource), DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch), ()) \
	X(void, CopyStructureCount, (ID3D11Buffer* pDstBuffer, UINT DstAlignedByteOffset, ID3D11UnorderedAccessView* pSrcView), (TW_UNWRAP(pDstBuffer), DstAlignedByteOffset, TW_UNWRAP(pSrcView)), ()) \
	X(void, ClearRenderTargetView, (ID3D11RenderTargetView* pRenderTargetView, const FLOAT ColorRGBA[4]), (TW_UNWRAP(pRenderTargetView), ColorRGBA), ()) \
	X(void, ClearUnorderedAccessViewUint, (ID3D11UnorderedAccessView* pUnorderedAccessView, const UINT Values[4]), (TW_UNWRAP(pUnorderedAccessView), Values), ()) \
	X(void, ClearUnorderedAccessViewFloat, (ID3D11UnorderedAccessView* pUnorderedAccessView, const FLOAT Values[4]), (TW_UNWRAP(pUnorderedAccessView), Values), ()) \
	X(void, ClearDepthStencilView, (ID3D11DepthStencilView* pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil), (TW_UNWRAP(pDepthStencilView), ClearFlags, Depth, Stencil), ()) \
	X(void, GenerateMips, (ID3D11ShaderResourceView* pShaderResourceView), (TW_UNWRAP(pShaderResourceView)), ()) \
	X(void, SetResourceMinLOD, (ID3D11Resource* pResource, FLOAT MinLOD), (TW_UNWRAP(pResource), MinLOD), ()) \
	X(FLOAT, GetResourceMinLOD, (ID3D11Resource* pResource), (TW_UNWRAP(pResource)), ()) \
	X(void, ResolveSubresource, (ID3D11Resource* pDstResource, UINT DstSubresource, ID3D11Resource* pSrcResource, UINT SrcSubresource, DXGI_FORMAT Format), (TW_UNWRAP(pDstResource), DstSubresource, TW_UNWRAP(pSrcResource), SrcSubresource, Format), ()) \
	X(void, ExecuteCommandList, (ID3D11CommandList* pCommandList, BOOL RestoreContextState), (TW_UNWRAP(pCommandList), RestoreContextState), ()) \
	X(void, HSSetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView* const* ppShaderResourceViews), (StartSlot, NumViews, TW_UNWRAP_N(ppShaderResourceViews, NumViews)), ()) \
	X(void, HSSetShader, (ID3D11HullShader* pHullShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances), (TW_UNWRAP(pHullShader), ppClassInstances, NumClassInstances), ()) \
	X(void, HSSetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState* const* ppSamplers), (StartSlot, NumSamplers, TW_UNWRAP_N(ppSamplers, NumSamplers)), ()) \
	X(void, HSSetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers), (StartSlot, NumBuffers, TW_UNWRAP_N(ppConstantBuffers, NumBuffers)), ()) \
	X(void, DSSetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView* const* ppShaderResourceViews), (StartSlot, NumViews, TW_UNWRAP_N(ppShaderResourceViews, NumViews)), ()) \
	X(void, DSSetShader, (ID3D11DomainShader* pDomainShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances), (TW_UNWRAP(pDomainShader), ppClassInstances, NumClassInstances), ()) \
	X(void, DSSetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState* const* ppSamplers), (StartSlot, NumSamplers, TW_UNWRAP_N(ppSamplers, NumSamplers)), ()) \
	X(void, DSSetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers), (StartSlot, NumBuffers, TW_UNWRAP_N(ppConstantBuffers, NumBuffers)), ()) \
	X(void, CSSetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView* const* ppShaderResourceViews), (StartSlot, NumViews, TW_UNWRAP_N(ppShaderResourceViews, NumViews)), ()) \
	X(void, CSSetUnorderedAccessViews, (UINT StartSlot, UINT NumUAVs, ID3D11UnorderedAccessView* const* ppUnorderedAccessViews, const UINT* pUAVInitialCounts), (StartSlot, NumUAVs, TW_UNWRAP_N(ppUnorderedAccessViews, NumUAVs), pUAVInitialCounts), ()) \
	X(void, CSSetShader, (ID3D11ComputeShader* pComputeShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances), (TW_UNWRAP(pComputeShader), ppClassInstances, NumClassInstances), ()) \
	X(void, CSSetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState* const* ppSamplers), (StartSlot, NumSamplers, TW_UNWRAP_N(ppSamplers, NumSamplers)), ()) \
	X(void, CSSetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers), (StartSlot, NumBuffers, TW_UNWRAP_N(ppConstantBuffers, NumBuffers)), ()) \
	X(void, VSGetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers), (StartSlot, NumBuffers, ppConstantBuffers), (TW_ZERO_N(ppConstantBuffers, NumBuffers))) \
	X(void, PSGetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView** ppShaderResourceViews), (StartSlot, NumViews, ppShaderResourceViews), (TW_ZERO_N(ppShaderResourceViews, NumViews))) \
	X(void, PSGetShader, (ID3D11PixelShader** ppPixelShader, ID3D11ClassInstance** ppClassInstances, UINT* pNumClassInstances), (ppPixelShader, ppClassInstances, pNumClassInstances), (TW_ZERO_N_AT(ppClassInstances, pNumClassInstances) TW_ZERO(ppPixelShader) TW_ZERO(pNumClassInstances))) \
	X(void, PSGetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState** ppSamplers), (StartSlot, NumSamplers, ppSamplers), (TW_ZERO_N(ppSamplers, NumSamplers))) \
	X(void, VSGetShader, (ID3D11VertexShader** ppVertexShader, ID3D11ClassInstance** ppClassInstances, UINT* pNumClassInstances), (ppVertexShader, ppClassInstances, pNumClassInstances), (TW_ZERO_N_AT(ppClassInstances, pNumClassInstances) TW_ZERO(ppVertexShader) TW_ZERO(pNumClassInstances))) \
	X(void, PSGetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers), (StartSlot, NumBuffers, ppConstantBuffers), (TW_ZERO_N(ppConstantBuffers, NumBuffers))) \
	X(void, IAGetInputLayout, (ID3D11InputLayout** ppInputLayout), (ppInputLayout), (TW_ZERO(ppInputLayout))) \
	X(void, IAGetVertexBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppVertexBuffers, UINT* pStrides, UINT* pOffsets), (StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets), (TW_ZERO_N(ppVertexBuffers, NumBuffers) TW_ZERO_N(pStrides, NumBuffers) TW_ZERO_N(pOffsets, NumBuffers))) \
	X(void, IAGetIndexBuffer, (ID3D11Buffer** pIndexBuffer, DXGI_FORMAT* Format, UINT* Offset), (pIndexBuffer, Format, Offset), (TW_ZERO(pIndexBuffer) TW_ZERO(Format) TW_ZERO(Offset))) \
	X(void, GSGetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers), (StartSlot, NumBuffers, ppConstantBuffers), (TW_ZERO_N(ppConstantBuffers, NumBuffers))) \
	X(void, GSGetShader, (ID3D11GeometryShader** ppGeometryShader, ID3D11ClassInstance** ppClassInstances, UINT* pNumClassInstances), (ppGeometryShader, ppClassInstances, pNumClassInstances), (TW_ZERO_N_AT(ppClassInstances, pNumClassInstances) TW_ZERO(ppGeometryShader) TW_ZERO(pNumClassInstances))) \
	X(void, IAGetPrimitiveTopology, (D3D11_PRIMITIVE_TOPOLOGY* pTopology), (pTopology), (TW_ZERO(pTopology))) \
	X(void, VSGetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView** ppShaderResourceViews), (StartSlot, NumViews, ppShaderResourceViews), (TW_ZERO_N(ppShaderResourceViews, NumViews))) \
	X(void, VSGetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState** ppSamplers), (StartSlot, NumSamplers, ppSamplers), (TW_ZERO_N(ppSamplers, NumSamplers))) \
	X(void, GetPredication, (ID3D11Predicate** ppPredicate, BOOL* pPredicateValue), (ppPredicate, pPredicateValue), (TW_ZERO(ppPredicate) TW_ZERO(pPredicateValue))) \
	X(void, GSGetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView** ppShaderResourceViews), (StartSlot, NumViews, ppShaderResourceViews), (TW_ZERO_N(ppShaderResourceViews, NumViews))) \
	X(void, GSGetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState** ppSamplers), (StartSlot, NumSamplers, ppSamplers), (TW_ZERO_N(ppSamplers, NumSamplers))) \
	X(void, OMGetRenderTargets, (UINT NumViews, ID3D11RenderTargetView** ppRenderTargetViews, ID3D11DepthStencilView** ppDepthStencilView), (NumViews, ppRenderTargetViews, ppDepthStencilView), (TW_ZERO_N(ppRenderTargetViews, NumViews) TW_ZERO(ppDepthStencilView))) \
	X(void, OMGetRenderTargetsAndUnorderedAccessViews, (UINT NumRTVs, ID3D11RenderTargetView** ppRenderTargetViews, ID3D11DepthStencilView** ppDepthStencilView, UINT UAVStartSlot, UINT NumUAVs, ID3D11UnorderedAccessView** ppUnorderedAccessViews), (NumRTVs, ppRenderTargetViews, ppDepthStencilView, UAVStartSlot, NumUAVs, ppUnorderedAccessViews), (TW_ZERO_N(ppRenderTargetViews, NumRTVs) TW_ZERO_N(ppUnorderedAccessViews, NumUAVs) TW_ZERO(ppDepthStencilView))) \
	X(void, OMGetBlendState, (ID3D11BlendState** ppBlendState, FLOAT BlendFactor[4], UINT* pSampleMask), (ppBlendState, BlendFactor, pSampleMask), (TW_ZERO_N(BlendFactor, 4) TW_ZERO(ppBlendState) TW_ZERO(pSampleMask))) \
	X(void, OMGetDepthStencilState, (ID3D11DepthStencilState** ppDepthStencilState, UINT* pStencilRef), (ppDepthStencilState, pStencilRef), (TW_ZERO(ppDepthStencilState) TW_ZERO(pStencilRef))) \
	X(void, SOGetTargets, (UINT NumBuffers, ID3D11Buffer** ppSOTargets), (NumBuffers, ppSOTargets), (TW_ZERO_N(ppSOTargets, NumBuffers))) \
	X(void, RSGetState, (ID3D11RasterizerState** ppRasterizerState), (ppRasterizerState), (TW_ZERO(ppRasterizerState))) \
	X(void, RSGetViewports, (UINT* pNumViewports, D3D11_VIEWPORT* pViewports), (pNumViewports, pViewports), (TW_ZERO_N_AT(pViewports, pNumViewports) TW_ZERO(pNumViewports))) \
	X(void, RSGetScissorRects, (UINT* pNumRects, D3D11_RECT* pRects), (pNumRects, pRects), (TW_ZERO_N_AT(pRects, pNumRects) TW_ZERO(pNumRects))) \
	X(void, HSGetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView** ppShaderResourceViews), (StartSlot, NumViews, ppShaderResourceViews), (TW_ZERO_N(ppShaderResourceViews, NumViews))) \
	X(void, HSGetShader, (ID3D11HullShader** ppHullShader, ID3D11ClassInstance** ppClassInstances, UINT* pNumClassInstances), (ppHullShader, ppClassInstances, pNumClassInstances), (TW_ZERO_N_AT(ppClassInstances, pNumClassInstances) TW_ZERO(ppHullShader) TW_ZERO(pNumClassInstances))) \
	X(void, HSGetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState** ppSamplers), (StartSlot, NumSamplers, ppSamplers), (TW_ZERO_N(ppSamplers, NumSamplers))) \
	X(void, HSGetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers), (StartSlot, NumBuffers, ppConstantBuffers), (TW_ZERO_N(ppConstantBuffers, NumBuffers))) \
	X(void, DSGetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView** ppShaderResourceViews), (StartSlot, NumViews, ppShaderResourceViews), (TW_ZERO_N(ppShaderResourceViews, NumViews))) \
	X(void, DSGetShader, (ID3D11DomainShader** ppDomainShader, ID3D11ClassInstance** ppClassInstances, UINT* pNumClassInstances), (ppDomainShader, ppClassInstances, pNumClassInstances), (TW_ZERO_N_AT(ppClassInstances, pNumClassInstances) TW_ZERO(ppDomainShader) TW_ZERO(pNumClassInstances))) \
	X(void, DSGetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState** ppSamplers), (StartSlot, NumSamplers, ppSamplers), (TW_ZERO_N(ppSamplers, NumSamplers))) \
	X(void, DSGetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers), (StartSlot, NumBuffers, ppConstantBuffers), (TW_ZERO_N(ppConstantBuffers, NumBuffers))) \
	X(void, CSGetShaderResources, (UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView** ppShaderResourceViews), (StartSlot, NumViews, ppShaderResourceViews), (TW_ZERO_N(ppShaderResourceViews, NumViews))) \
	X(void, CSGetUnorderedAccessViews, (UINT StartSlot, UINT NumUAVs, ID3D11UnorderedAccessView** ppUnorderedAccessViews), (StartSlot, NumUAVs, ppUnorderedAccessViews), (TW_ZERO_N(ppUnorderedAccessViews, NumUAVs))) \
	X(void, CSGetShader, (ID3D11ComputeShader** ppComputeShader, ID3D11ClassInstance** ppClassInstances, UINT* pNumClassInstances), (ppComputeShader, ppClassInstances, pNumClassInstances), (TW_ZERO_N_AT(ppClassInstances, pNumClassInstances) TW_ZERO(ppComputeShader) TW_ZERO(pNumClassInstances))) \
	X(void, CSGetSamplers, (UINT StartSlot, UINT NumSamplers, ID3D11SamplerState** ppSamplers), (StartSlot, NumSamplers, ppSamplers), (TW_ZERO_N(ppSamplers, NumSamplers))) \
	X(void, CSGetConstantBuffers, (UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers), (StartSlot, NumBuffers, ppConstantBuffers), (TW_ZERO_N(ppConstantBuffers, NumBuffers))) \
	X(void, ClearState, (), (), ()) \
	X(void, Flush, (), (), ()) \
	X(D3D11_DEVICE_CONTEXT_TYPE, GetType, (), (), ()) \
	X(UINT, GetContextFlags, (), (), ()) \
	X(HRESULT, FinishCommandList, (BOOL RestoreDeferredContextState, ID3D11CommandList** ppCommandList), (RestoreDeferredContextState, ppCommandList), (TW_ZERO(ppCommandList))) \

// ID3D11Device : IUnknown, 40 own slots
#define TW_OWN_ID3D11Device(X) \
	X(HRESULT, CreateBuffer, (const D3D11_BUFFER_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Buffer** ppBuffer), (), (TW_ZERO(ppBuffer))) \
	X(HRESULT, CreateTexture1D, (const D3D11_TEXTURE1D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture1D** ppTexture1D), (), (TW_ZERO(ppTexture1D))) \
	X(HRESULT, CreateTexture2D, (const D3D11_TEXTURE2D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture2D** ppTexture2D), (), (TW_ZERO(ppTexture2D))) \
	X(HRESULT, CreateTexture3D, (const D3D11_TEXTURE3D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture3D** ppTexture3D), (), (TW_ZERO(ppTexture3D))) \
	X(HRESULT, CreateShaderResourceView, (ID3D11Resource* pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC* pDesc, ID3D11ShaderResourceView** ppSRView), (), (TW_ZERO(ppSRView))) \
	X(HRESULT, CreateUnorderedAccessView, (ID3D11Resource* pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC* pDesc, ID3D11UnorderedAccessView** ppUAView), (), (TW_ZERO(ppUAView))) \
	X(HRESULT, CreateRenderTargetView, (ID3D11Resource* pResource, const D3D11_RENDER_TARGET_VIEW_DESC* pDesc, ID3D11RenderTargetView** ppRTView), (), (TW_ZERO(ppRTView))) \
	X(HRESULT, CreateDepthStencilView, (ID3D11Resource* pResource, const D3D11_DEPTH_STENCIL_VIEW_DESC* pDesc, ID3D11DepthStencilView** ppDepthStencilView), (), (TW_ZERO(ppDepthStencilView))) \
	X(HRESULT, CreateInputLayout, (const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs, UINT NumElements, const void* pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout** ppInputLayout), (), (TW_ZERO(ppInputLayout))) \
	X(HRESULT, CreateVertexShader, (const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader), (), (TW_ZERO(ppVertexShader))) \
	X(HRESULT, CreateGeometryShader, (const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11GeometryShader** ppGeometryShader), (), (TW_ZERO(ppGeometryShader))) \
	X(HRESULT, CreateGeometryShaderWithStreamOutput, (const void* pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY* pSODeclaration, UINT NumEntries, const UINT* pBufferStrides, UINT NumStrides, UINT RasterizedStream, ID3D11ClassLinkage* pClassLinkage, ID3D11GeometryShader** ppGeometryShader), (), (TW_ZERO(ppGeometryShader))) \
	X(HRESULT, CreatePixelShader, (const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader), (), (TW_ZERO(ppPixelShader))) \
	X(HRESULT, CreateHullShader, (const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11HullShader** ppHullShader), (), (TW_ZERO(ppHullShader))) \
	X(HRESULT, CreateDomainShader, (const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11DomainShader** ppDomainShader), (), (TW_ZERO(ppDomainShader))) \
	X(HRESULT, CreateComputeShader, (const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11ComputeShader** ppComputeShader), (), (TW_ZERO(ppComputeShader))) \
	X(HRESULT, CreateClassLinkage, (ID3D11ClassLinkage** ppLinkage), (), (TW_ZERO(ppLinkage))) \
	X(HRESULT, CreateBlendState, (const D3D11_BLEND_DESC* pBlendStateDesc, ID3D11BlendState** ppBlendState), (), (TW_ZERO(ppBlendState))) \
	X(HRESULT, CreateDepthStencilState, (const D3D11_DEPTH_STENCIL_DESC* pDepthStencilDesc, ID3D11DepthStencilState** ppDepthStencilState), (), (TW_ZERO(ppDepthStencilState))) \
	X(HRESULT, CreateRasterizerState, (const D3D11_RASTERIZER_DESC* pRasterizerDesc, ID3D11RasterizerState** ppRasterizerState), (), (TW_ZERO(ppRasterizerState))) \
	X(HRESULT, CreateSamplerState, (const D3D11_SAMPLER_DESC* pSamplerDesc, ID3D11SamplerState** ppSamplerState), (), (TW_ZERO(ppSamplerState))) \
	X(HRESULT, CreateQuery, (const D3D11_QUERY_DESC* pQueryDesc, ID3D11Query** ppQuery), (), (TW_ZERO(ppQuery))) \
	X(HRESULT, CreatePredicate, (const D3D11_QUERY_DESC* pPredicateDesc, ID3D11Predicate** ppPredicate), (), (TW_ZERO(ppPredicate))) \
	X(HRESULT, CreateCounter, (const D3D11_COUNTER_DESC* pCounterDesc, ID3D11Counter** ppCounter), (), (TW_ZERO(ppCounter))) \
	X(HRESULT, CreateDeferredContext, (UINT ContextFlags, ID3D11DeviceContext** ppDeferredContext), (), (TW_ZERO(ppDeferredContext))) \
	X(HRESULT, OpenSharedResource, (HANDLE hResource, REFIID ReturnedInterface, void** ppResource), (), (TW_ZERO(ppResource))) \
	X(HRESULT, CheckFormatSupport, (DXGI_FORMAT Format, UINT* pFormatSupport), (), (TW_ZERO(pFormatSupport))) \
	X(HRESULT, CheckMultisampleQualityLevels, (DXGI_FORMAT Format, UINT SampleCount, UINT* pNumQualityLevels), (), (TW_ZERO(pNumQualityLevels))) \
	X(void, CheckCounterInfo, (D3D11_COUNTER_INFO* pCounterInfo), (), (TW_ZERO(pCounterInfo))) \
	X(HRESULT, CheckCounter, (const D3D11_COUNTER_DESC* pDesc, D3D11_COUNTER_TYPE* pType, UINT* pActiveCounters, LPSTR szName, UINT* pNameLength, LPSTR szUnits, UINT* pUnitsLength, LPSTR szDescription, UINT* pDescriptionLength), (), (TW_ZERO_N_AT(szName, pNameLength) TW_ZERO_N_AT(szUnits, pUnitsLength) TW_ZERO_N_AT(szDescription, pDescriptionLength) TW_ZERO(pType) TW_ZERO(pActiveCounters) TW_ZERO(pNameLength) TW_ZERO(pUnitsLength) TW_ZERO(pDescriptionLength))) \
	X(HRESULT, CheckFeatureSupport, (D3D11_FEATURE Feature, void* pFeatureSupportData, UINT FeatureSupportDataSize), (), (TW_ZERO_BYTES(pFeatureSupportData, FeatureSupportDataSize))) \
	X(HRESULT, GetPrivateData, (REFGUID guid, UINT* pDataSize, void* pData), (), (TW_ZERO(pDataSize))) \
	X(HRESULT, SetPrivateData, (REFGUID guid, UINT DataSize, const void* pData), (), ()) \
	X(HRESULT, SetPrivateDataInterface, (REFGUID guid, const IUnknown* pData), (), ()) \
	X(D3D_FEATURE_LEVEL, GetFeatureLevel, (), (), ()) \
	X(UINT, GetCreationFlags, (), (), ()) \
	X(HRESULT, GetDeviceRemovedReason, (), (), ()) \
	X(void, GetImmediateContext, (ID3D11DeviceContext** ppImmediateContext), (), (TW_ZERO(ppImmediateContext))) \
	X(HRESULT, SetExceptionMode, (UINT RaiseFlags), (), ()) \
	X(UINT, GetExceptionMode, (), (), ()) \

// IDXGIObject : IUnknown, 4 own slots
#define TW_OWN_IDXGIObject(X) \
	X(HRESULT, SetPrivateData, (REFGUID Name, UINT DataSize, const void* pData), (), ()) \
	X(HRESULT, SetPrivateDataInterface, (REFGUID Name, const IUnknown* pUnknown), (), ()) \
	X(HRESULT, GetPrivateData, (REFGUID Name, UINT* pDataSize, void* pData), (), (TW_ZERO(pDataSize))) \
	X(HRESULT, GetParent, (REFIID riid, void** ppParent), (), (TW_ZERO(ppParent))) \

// IDXGIDeviceSubObject : IDXGIObject, 1 own slots
#define TW_OWN_IDXGIDeviceSubObject(X) \
	X(HRESULT, GetDevice, (REFIID riid, void** ppDevice), (), (TW_ZERO(ppDevice))) \

// IDXGISwapChain : IDXGIDeviceSubObject, 10 own slots
#define TW_OWN_IDXGISwapChain(X) \
	X(HRESULT, Present, (UINT SyncInterval, UINT Flags), (), ()) \
	X(HRESULT, GetBuffer, (UINT Buffer, REFIID riid, void** ppSurface), (), (TW_ZERO(ppSurface))) \
	X(HRESULT, SetFullscreenState, (BOOL Fullscreen, IDXGIOutput* pTarget), (), ()) \
	X(HRESULT, GetFullscreenState, (BOOL* pFullscreen, IDXGIOutput** ppTarget), (), (TW_ZERO(pFullscreen) TW_ZERO(ppTarget))) \
	X(HRESULT, GetDesc, (DXGI_SWAP_CHAIN_DESC* pDesc), (), (TW_ZERO(pDesc))) \
	X(HRESULT, ResizeBuffers, (UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags), (), ()) \
	X(HRESULT, ResizeTarget, (const DXGI_MODE_DESC* pNewTargetParameters), (), ()) \
	X(HRESULT, GetContainingOutput, (IDXGIOutput** ppOutput), (), (TW_ZERO(ppOutput))) \
	X(HRESULT, GetFrameStatistics, (DXGI_FRAME_STATISTICS* pStats), (), (TW_ZERO(pStats))) \
	X(HRESULT, GetLastPresentCount, (UINT* pLastPresentCount), (), (TW_ZERO(pLastPresentCount))) \

// ID3D11Texture1D: 11 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11Resource > ID3D11Texture1D)
#define TW_SLOTS_ID3D11Texture1D(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11Resource(X) TW_OWN_ID3D11Texture1D(X)
#define TW_IIDS_ID3D11Texture1D __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11Resource), __uuidof(ID3D11Texture1D)
#define TW_SLOT_COUNT_ID3D11Texture1D 11

// ID3D11Texture2D: 11 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11Resource > ID3D11Texture2D)
#define TW_SLOTS_ID3D11Texture2D(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11Resource(X) TW_OWN_ID3D11Texture2D(X)
#define TW_IIDS_ID3D11Texture2D __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11Resource), __uuidof(ID3D11Texture2D)
#define TW_SLOT_COUNT_ID3D11Texture2D 11

// ID3D11Texture3D: 11 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11Resource > ID3D11Texture3D)
#define TW_SLOTS_ID3D11Texture3D(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11Resource(X) TW_OWN_ID3D11Texture3D(X)
#define TW_IIDS_ID3D11Texture3D __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11Resource), __uuidof(ID3D11Texture3D)
#define TW_SLOT_COUNT_ID3D11Texture3D 11

// ID3D11Buffer: 11 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11Resource > ID3D11Buffer)
#define TW_SLOTS_ID3D11Buffer(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11Resource(X) TW_OWN_ID3D11Buffer(X)
#define TW_IIDS_ID3D11Buffer __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11Resource), __uuidof(ID3D11Buffer)
#define TW_SLOT_COUNT_ID3D11Buffer 11

// ID3D11ShaderResourceView: 9 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11View > ID3D11ShaderResourceView)
#define TW_SLOTS_ID3D11ShaderResourceView(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11View(X) TW_OWN_ID3D11ShaderResourceView(X)
#define TW_IIDS_ID3D11ShaderResourceView __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11View), __uuidof(ID3D11ShaderResourceView)
#define TW_SLOT_COUNT_ID3D11ShaderResourceView 9

// ID3D11RenderTargetView: 9 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11View > ID3D11RenderTargetView)
#define TW_SLOTS_ID3D11RenderTargetView(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11View(X) TW_OWN_ID3D11RenderTargetView(X)
#define TW_IIDS_ID3D11RenderTargetView __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11View), __uuidof(ID3D11RenderTargetView)
#define TW_SLOT_COUNT_ID3D11RenderTargetView 9

// ID3D11DepthStencilView: 9 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11View > ID3D11DepthStencilView)
#define TW_SLOTS_ID3D11DepthStencilView(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11View(X) TW_OWN_ID3D11DepthStencilView(X)
#define TW_IIDS_ID3D11DepthStencilView __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11View), __uuidof(ID3D11DepthStencilView)
#define TW_SLOT_COUNT_ID3D11DepthStencilView 9

// ID3D11UnorderedAccessView: 9 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11View > ID3D11UnorderedAccessView)
#define TW_SLOTS_ID3D11UnorderedAccessView(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11View(X) TW_OWN_ID3D11UnorderedAccessView(X)
#define TW_IIDS_ID3D11UnorderedAccessView __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11View), __uuidof(ID3D11UnorderedAccessView)
#define TW_SLOT_COUNT_ID3D11UnorderedAccessView 9

// ID3D11VertexShader: 7 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11VertexShader)
#define TW_SLOTS_ID3D11VertexShader(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11VertexShader(X)
#define TW_IIDS_ID3D11VertexShader __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11VertexShader)
#define TW_SLOT_COUNT_ID3D11VertexShader 7

// ID3D11PixelShader: 7 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11PixelShader)
#define TW_SLOTS_ID3D11PixelShader(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11PixelShader(X)
#define TW_IIDS_ID3D11PixelShader __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11PixelShader)
#define TW_SLOT_COUNT_ID3D11PixelShader 7

// ID3D11ComputeShader: 7 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11ComputeShader)
#define TW_SLOTS_ID3D11ComputeShader(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11ComputeShader(X)
#define TW_IIDS_ID3D11ComputeShader __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11ComputeShader)
#define TW_SLOT_COUNT_ID3D11ComputeShader 7

// ID3D11InputLayout: 7 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11InputLayout)
#define TW_SLOTS_ID3D11InputLayout(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11InputLayout(X)
#define TW_IIDS_ID3D11InputLayout __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11InputLayout)
#define TW_SLOT_COUNT_ID3D11InputLayout 7

// ID3D11BlendState: 8 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11BlendState)
#define TW_SLOTS_ID3D11BlendState(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11BlendState(X)
#define TW_IIDS_ID3D11BlendState __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11BlendState)
#define TW_SLOT_COUNT_ID3D11BlendState 8

// ID3D11DepthStencilState: 8 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11DepthStencilState)
#define TW_SLOTS_ID3D11DepthStencilState(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11DepthStencilState(X)
#define TW_IIDS_ID3D11DepthStencilState __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11DepthStencilState)
#define TW_SLOT_COUNT_ID3D11DepthStencilState 8

// ID3D11RasterizerState: 8 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11RasterizerState)
#define TW_SLOTS_ID3D11RasterizerState(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11RasterizerState(X)
#define TW_IIDS_ID3D11RasterizerState __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11RasterizerState)
#define TW_SLOT_COUNT_ID3D11RasterizerState 8

// ID3D11SamplerState: 8 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11SamplerState)
#define TW_SLOTS_ID3D11SamplerState(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11SamplerState(X)
#define TW_IIDS_ID3D11SamplerState __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11SamplerState)
#define TW_SLOT_COUNT_ID3D11SamplerState 8

// ID3D11Query: 9 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11Asynchronous > ID3D11Query)
#define TW_SLOTS_ID3D11Query(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11Asynchronous(X) TW_OWN_ID3D11Query(X)
#define TW_IIDS_ID3D11Query __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11Asynchronous), __uuidof(ID3D11Query)
#define TW_SLOT_COUNT_ID3D11Query 9

// ID3D11DeviceContext: 115 vtable slots (IUnknown > ID3D11DeviceChild > ID3D11DeviceContext)
#define TW_SLOTS_ID3D11DeviceContext(X) TW_OWN_ID3D11DeviceChild(X) TW_OWN_ID3D11DeviceContext(X)
#define TW_IIDS_ID3D11DeviceContext __uuidof(IUnknown), __uuidof(ID3D11DeviceChild), __uuidof(ID3D11DeviceContext)
#define TW_SLOT_COUNT_ID3D11DeviceContext 115

// ID3D11Device: 43 vtable slots (IUnknown > ID3D11Device)
#define TW_SLOTS_ID3D11Device(X) TW_OWN_ID3D11Device(X)
#define TW_IIDS_ID3D11Device __uuidof(IUnknown), __uuidof(ID3D11Device)
#define TW_SLOT_COUNT_ID3D11Device 43

// IDXGISwapChain: 18 vtable slots (IUnknown > IDXGIObject > IDXGIDeviceSubObject > IDXGISwapChain)
#define TW_SLOTS_IDXGISwapChain(X) TW_OWN_IDXGIObject(X) TW_OWN_IDXGIDeviceSubObject(X) TW_OWN_IDXGISwapChain(X)
#define TW_IIDS_IDXGISwapChain __uuidof(IUnknown), __uuidof(IDXGIObject), __uuidof(IDXGIDeviceSubObject), __uuidof(IDXGISwapChain)
#define TW_SLOT_COUNT_IDXGISwapChain 18

// clang-format on
