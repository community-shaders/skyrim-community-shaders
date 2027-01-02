#include "EnginePorts/Scaleform/UiStream.h"

#include "EnginePorts/Scaleform/UiResources.h"
#include "EnginePorts/Tripwire/Tripwire.h"

#include <algorithm>
#include <cstring>

namespace RenderGraph::Engine::Scaleform
{
	namespace
	{
		// The renderer's 255.0 (SE 233746) and 1.0 (SE 228662).
		constexpr float kByteMax = 255.0f;
		constexpr float kAddLimit = 1.0f;

		/** @brief GMatrix3D from a GMatrix2D (SE 80551). */
		void From2D(const float (&a_m)[6], float (&a_out)[16])
		{
			const float matrix[16] = { a_m[0], a_m[3], 0.0f, 0.0f, a_m[1], a_m[4], 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, a_m[2], a_m[5], 0.0f, 1.0f };
			std::memcpy(a_out, matrix, sizeof(matrix));
		}

		/** @brief a_out = a * b (SE 80559), each sum in the renderer's order so results match bit for bit. a_out is neither input. */
		void Multiply(float (&a_out)[16], const float (&a)[16], const float (&b)[16])
		{
			for (int row = 0; row < 16; row += 4)
				for (int column = 0; column < 4; ++column)
					a_out[row + column] = a[row] * b[column] + a[row + 1] * b[4 + column] + a[row + 2] * b[8 + column] + a[row + 3] * b[12 + column];
		}

		/** @brief The fill style's colour transform (SE 82915). */
		void SetStyleCxform(Layout::FillStyle& a_style, const float (&a_cxform)[8])
		{
			std::memcpy(a_style.cxform, a_cxform, sizeof(a_style.cxform));
			a_style.cxformAdds = (a_style.cxform[1] > kAddLimit || a_style.cxform[3] > kAddLimit || a_style.cxform[5] > kAddLimit || a_style.cxform[7] > kAddLimit) ? 1 : 0;
		}

		/** @brief FillStyle::SetBitmap (SE 82914). */
		void SetStyleBitmap(Layout::FillStyle& a_style, const Layout::FillTexture& a_texture, const float (&a_cxform)[8])
		{
			a_style.mode = 2;
			a_style.textures[0] = a_texture;
			a_style.color = 0xFFFFFFFFu;
			SetStyleCxform(a_style, a_cxform);
		}

		std::uint8_t Channel(std::uint8_t a_value, float a_mul, float a_add)
		{
			float v = static_cast<float>(a_value) * a_mul;
			v += a_add;
			if (!(v < kByteMax))
				v = kByteMax;
			else if (v < 0.0f)
				v = 0.0f;
			return static_cast<std::uint8_t>(static_cast<std::int64_t>(v));
		}
	}

	std::uint32_t TransformColor(const float (&a_cxform)[8], std::uint32_t a_color)
	{
		std::uint8_t in[4];
		std::memcpy(in, &a_color, sizeof(in));
		std::uint8_t out[4];
		out[3] = Channel(in[3], a_cxform[6], a_cxform[7]);  // alpha
		out[0] = Channel(in[0], a_cxform[4], a_cxform[5]);  // blue
		out[1] = Channel(in[1], a_cxform[2], a_cxform[3]);  // green
		out[2] = Channel(in[2], a_cxform[0], a_cxform[1]);  // red
		std::uint32_t result;
		std::memcpy(&result, out, sizeof(result));
		return result;
	}

	void RefreshViewPerspective(RendererState& a_state)
	{
		if (!a_state.viewPerspectiveDirty)
			return;
		a_state.viewPerspectiveDirty = false;
		float temp[16];
		From2D(a_state.userMatrix, temp);
		Multiply(a_state.viewPerspective, temp, a_state.view3D);
		std::memcpy(temp, a_state.viewPerspective, sizeof(temp));
		Multiply(a_state.viewPerspective, temp, a_state.perspective3D);
	}

	void BlendStackPush(std::uint32_t& a_mode, std::vector<std::uint32_t>& a_stack, std::uint32_t a_push)
	{
		a_stack.push_back(a_mode);
		if (a_push > 2)
			a_mode = a_push;
	}

	void BlendStackPop(std::uint32_t& a_mode, std::vector<std::uint32_t>& a_stack)
	{
		if (a_stack.empty())
			return;
		const auto top = std::find_if(a_stack.rbegin(), a_stack.rend(), [](std::uint32_t a_held) { return a_held > 2; });
		a_mode = top != a_stack.rend() ? *top : 0;
		a_stack.pop_back();
	}

	void ApplyMatrix3D(RendererState& a_state, const float (&a_matrix)[6], float (&a_mvp)[4][4])
	{
		RefreshViewPerspective(a_state);
		float temp[16];
		float local[16];
		From2D(a_matrix, temp);
		Multiply(local, temp, a_state.worldMatrix);
		std::memcpy(temp, local, sizeof(temp));
		Multiply(local, temp, a_state.viewPerspective);
		// The renderer (SE 80576) transposes it into the vertex constants' rows.
		for (int row = 0; row < 4; ++row)
			for (int column = 0; column < 4; ++column)
				a_mvp[row][column] = local[column * 4 + row];
	}

	void RendererState::SetVertexData(const void* a_data, std::int32_t a_count, std::int32_t a_format)
	{
		vertexData = a_data;
		vertexFormat = a_format;
		vertexCount = a_count;
		vertexStride = a_format == 0 ? 0 : a_format == 3 ? 8 :
		                               a_format == 4     ? 12 :
		                                                   4;
	}

	void RendererState::SetIndexData(const void* a_data, std::int32_t a_count, std::int32_t a_format)
	{
		indexData = a_data;
		indexCount = a_count;
		indexFormat = a_format == 1 ? DXGI_FORMAT_R16_UINT : a_format == 2 ? DXGI_FORMAT_R32_UINT :
		                                                                     0;
	}

	void RendererState::SetPerspective3D(const float (&a_matrix)[16])
	{
		std::memcpy(perspective3D, a_matrix, sizeof(perspective3D));
		viewPerspectiveDirty = true;
	}

	void RendererState::SetView3D(const float (&a_matrix)[16])
	{
		std::memcpy(view3D, a_matrix, sizeof(view3D));
		viewPerspectiveDirty = true;
	}

	void RendererState::LineStyleDisable()
	{
		line.mode = 0;
		line.textures[0].texture = nullptr;
	}

	void RendererState::LineStyleColor(std::uint32_t a_color)
	{
		line.mode = 1;
		line.color = TransformColor(cxform, a_color);
	}

	void RendererState::FillStyleDisable()
	{
		fill.mode = 0;
		fill.textures[0].texture = nullptr;
	}

	void RendererState::FillStyleColor(std::uint32_t a_color)
	{
		fill.mode = 1;
		fill.color = TransformColor(cxform, a_color);
	}

	void RendererState::FillStyleBitmap(const Layout::FillTexture& a_texture)
	{
		SetStyleBitmap(fill, a_texture, cxform);
	}

	void RendererState::FillStyleGouraud(std::int32_t a_type, const Layout::FillTexture* a_texture0, const Layout::FillTexture* a_texture1, bool a_texture2)
	{
		// The style's set (SE 82920). Without any texture only the colour transform changes. Stage 1 keeps its texture unless one is given.
		if (!a_texture0 && !a_texture1 && !a_texture2) {
			SetStyleCxform(fill, cxform);
			fill.textures[0].texture = nullptr;
		} else {
			SetStyleBitmap(fill, a_texture0 ? *a_texture0 : *a_texture1, cxform);
			if (a_texture1)
				fill.textures[1] = *a_texture1;
		}
		fill.gouraudType = a_type;
		fill.mode = 3;
	}

	void RendererState::Apply(const UiCommandList& a_list, const UiCommand& a_command)
	{
		const std::byte* bytes = a_list.At(a_command);
		switch (a_command.op) {
		case UiOp::SetMatrix:
			std::memcpy(matrix, bytes, sizeof(matrix));
			break;
		case UiOp::SetUserMatrix:
			// As the game's renderer (SE 82929): 3D draws see it once the view or the perspective is set again.
			std::memcpy(userMatrix, bytes, sizeof(userMatrix));
			break;
		case UiOp::SetCxform:
			std::memcpy(cxform, bytes, sizeof(cxform));
			break;
		case UiOp::SetPerspective3D:
			SetPerspective3D(*reinterpret_cast<const float (*)[16]>(bytes));
			break;
		case UiOp::SetView3D:
			SetView3D(*reinterpret_cast<const float (*)[16]>(bytes));
			break;
		case UiOp::SetWorld3D:
			world3D = a_command.size != 0;
			if (world3D)
				std::memcpy(worldMatrix, bytes, sizeof(worldMatrix));
			break;
		case UiOp::SetVertexData:
			{
				const auto array = a_command.Get<UiOp::SetVertexData>();
				SetVertexData(array.present ? bytes : nullptr, array.count, array.format);
				break;
			}
		case UiOp::SetIndexData:
			{
				const auto array = a_command.Get<UiOp::SetIndexData>();
				SetIndexData(array.present ? bytes : nullptr, array.count, array.format);
				break;
			}
		case UiOp::LineStyleDisable:
			LineStyleDisable();
			break;
		case UiOp::LineStyleColor:
			LineStyleColor(a_command.Get<UiOp::LineStyleColor>().colour);
			break;
		case UiOp::FillStyleDisable:
			FillStyleDisable();
			break;
		case UiOp::FillStyleColor:
			FillStyleColor(a_command.Get<UiOp::FillStyleColor>().colour);
			break;
		case UiOp::FillStyleBitmap:
			FillStyleBitmap(*reinterpret_cast<const Layout::FillTexture*>(bytes));
			break;
		case UiOp::FillStyleGouraud:
			{
				const auto* fills = reinterpret_cast<const Layout::FillTexture*>(bytes);
				const auto gouraud = a_command.Get<UiOp::FillStyleGouraud>();
				FillStyleGouraud(gouraud.type, gouraud.texture0 ? &fills[0] : nullptr, gouraud.texture1 ? &fills[1] : nullptr, gouraud.texture2);
				break;
			}
		default:
			break;
		}
	}

	TextureInfo ReadTextureInfo(const RE::GTexture* a_texture)
	{
		TextureInfo info;
		if (!UiResources::IsTexture(a_texture))
			return info;
		const auto& texture = *reinterpret_cast<const UiResources::Texture*>(a_texture);
		info.format = texture.desc.Format;
		info.width = texture.desc.Width;
		info.height = texture.desc.Height;
		if (texture.view)
			info.view.copy_from(Tripwire::Unwrap(texture.view));
		return info;
	}

	void UiStream::NoteTexture(const RE::GTexture* a_texture)
	{
		if (!a_texture)
			return;
		TextureInfo info = ReadTextureInfo(a_texture);
		if (const auto found = named.find(a_texture); found != named.end() && textures[found->second] == info)
			return;
		const auto index = static_cast<std::uint32_t>(textures.size());
		textures.push_back(std::move(info));
		named[a_texture] = index;
		Add<UiOp::Texture>({ .info = index }).key = a_texture;
	}

	StreamHeader UiStream::EndState() const
	{
		StreamHeader end = header;
		auto& state = end.state;
		bool inDisplay = false;
		for (const auto& c : commands) {
			switch (c.op) {
			case UiOp::BeginDisplay:
				{
					// TranslateBeginDisplay's state changes for a display it captures.
					const auto display = c.Get<UiOp::BeginDisplay>();
					state.videoModeSet = display.videoModeSet;
					if (state.videoModeSet)
						state.world3D = false;
					inDisplay = state.videoModeSet && (display.targets >= 0 || display.readsEngineTargets);
					if (!inDisplay)
						break;
					end.blendStack.clear();
					const auto& args = *reinterpret_cast<const BeginDisplayArgs*>(At(c));
					if (reinterpret_cast<const std::uint8_t*>(&args.background)[3] != 0)
						std::memcpy(state.matrix, kIdentityMatrix, sizeof(kIdentityMatrix));
					break;
				}
			case UiOp::EndDisplay:
				inDisplay = false;
				break;
			case UiOp::PushBlendMode:
				BlendStackPush(end.blendMode, end.blendStack, static_cast<std::uint32_t>(c.Get<UiOp::PushBlendMode>().mode));
				break;
			case UiOp::PopBlendMode:
				BlendStackPop(end.blendMode, end.blendStack);
				break;
			case UiOp::DrawIndexedTriList:
			case UiOp::DrawLineStrip:
			case UiOp::DrawBitmaps:
			case UiOp::DrawBlurRect:
			case UiOp::DrawColorMatrixRect:
				// As ApplyMatrix3D does.
				if (inDisplay && state.world3D)
					RefreshViewPerspective(state);
				break;
			default:
				state.Apply(*this, c);
				break;
			}
		}
		state.vertexData = nullptr;
		state.indexData = nullptr;
		return end;
	}
}
